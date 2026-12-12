#include "LcpSupport.h"

#include <FsHelpers.h>
#include <HalClock.h>
#include <InflateStream.h>
#include <Logging.h>
#include <Memory.h>
#include <Preferences.h>
#include <ZipFile.h>
#include <expat.h>
#include <mbedtls/aes.h>
#include <mbedtls/sha256.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace {

constexpr const char* LCP_NVS_NAMESPACE = "lcpkeys";
constexpr const char* XMLENC_AES256_CBC = "http://www.w3.org/2001/04/xmlenc#aes256-cbc";
constexpr size_t MAX_ENCRYPTION_XML_BYTES = 256 * 1024;
constexpr uint32_t MIN_PLAUSIBLE_EPOCH = 1700000000UL;

bool xmlLocalNameIs(const char* name, const char* target) {
  if (!name || !target) return false;
  const char* colon = strrchr(name, ':');
  const char* local = colon ? colon + 1 : name;
  return strcmp(local, target) == 0;
}

void makeNvsKey(const std::string& basename, char outKey[14]) {
  uint8_t digest[32] = {};
  mbedtls_sha256_context ctx;
  mbedtls_sha256_init(&ctx);
  mbedtls_sha256_starts(&ctx, 0);
  mbedtls_sha256_update(&ctx, reinterpret_cast<const uint8_t*>(basename.data()), basename.size());
  mbedtls_sha256_finish(&ctx, digest);
  mbedtls_sha256_free(&ctx);

  static constexpr char HEX_DIGITS[] = "0123456789abcdef";
  outKey[0] = 'k';
  for (int i = 0; i < 6; ++i) {
    outKey[1 + i * 2] = HEX_DIGITS[(digest[i] >> 4) & 0x0F];
    outKey[2 + i * 2] = HEX_DIGITS[digest[i] & 0x0F];
  }
  outKey[13] = '\0';
}

struct EncryptionXmlState {
  std::unordered_map<std::string, LcpEntryInfo>* entries = nullptr;
  bool inEncryptedData = false;
  bool isAes256Cbc = false;
  std::string currentUri;
  bool currentDeflate = false;
  uint32_t currentOrigLen = 0;
};

void XMLCALL encStartElement(void* userData, const XML_Char* name, const XML_Char** atts) {
  auto* st = static_cast<EncryptionXmlState*>(userData);
  if (xmlLocalNameIs(name, "EncryptedData")) {
    st->inEncryptedData = true;
    st->isAes256Cbc = false;
    st->currentUri.clear();
    st->currentDeflate = false;
    st->currentOrigLen = 0;
    return;
  }
  if (!st->inEncryptedData) return;

  if (xmlLocalNameIs(name, "EncryptionMethod")) {
    for (int i = 0; atts[i]; i += 2) {
      if (strcmp(atts[i], "Algorithm") == 0 && strcmp(atts[i + 1], XMLENC_AES256_CBC) == 0) {
        st->isAes256Cbc = true;
      }
    }
  } else if (xmlLocalNameIs(name, "CipherReference")) {
    for (int i = 0; atts[i]; i += 2) {
      if (strcmp(atts[i], "URI") == 0) {
        st->currentUri = FsHelpers::normalisePath(FsHelpers::decodeUriEscapes(atts[i + 1]));
      }
    }
  } else if (xmlLocalNameIs(name, "Compression")) {
    for (int i = 0; atts[i]; i += 2) {
      if (strcmp(atts[i], "Method") == 0 && strcmp(atts[i + 1], "8") == 0) {
        st->currentDeflate = true;
      } else if (strcmp(atts[i], "OriginalLength") == 0) {
        st->currentOrigLen = static_cast<uint32_t>(strtoul(atts[i + 1], nullptr, 10));
      }
    }
  }
}

void XMLCALL encEndElement(void* userData, const XML_Char* name) {
  auto* st = static_cast<EncryptionXmlState*>(userData);
  if (xmlLocalNameIs(name, "EncryptedData") && st->inEncryptedData) {
    if (st->isAes256Cbc && !st->currentUri.empty()) {
      (*st->entries)[st->currentUri] = LcpEntryInfo{st->currentDeflate, st->currentOrigLen};
    }
    st->inEncryptedData = false;
  }
}

// Decrypts AES-256-CBC ciphertext (with 16-byte IV prefix + W3C XML-Enc padding)
// in-place into a freshly allocated buffer. Caller frees via delete[] (unique_ptr).
std::unique_ptr<uint8_t[]> decryptAes256Cbc(const uint8_t contentKey[32], const uint8_t* cipherData, size_t cipherSize,
                                            size_t* outPlainLen) {
  if (!cipherData || cipherSize < 32 || ((cipherSize - 16) % 16) != 0) {
    LOG_ERR("LCP", "Invalid ciphertext size: %zu", cipherSize);
    return nullptr;
  }

  const size_t bodyLen = cipherSize - 16;
  auto plain = makeUniqueNoThrow<uint8_t[]>(bodyLen);
  if (!plain) {
    LOG_ERR("LCP", "OOM decrypting %zu bytes", bodyLen);
    return nullptr;
  }

  uint8_t iv[16];
  memcpy(iv, cipherData, 16);

  mbedtls_aes_context aes;
  mbedtls_aes_init(&aes);
  if (mbedtls_aes_setkey_dec(&aes, contentKey, 256) != 0) {
    mbedtls_aes_free(&aes);
    LOG_ERR("LCP", "mbedtls_aes_setkey_dec failed");
    return nullptr;
  }
  const int rc = mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_DECRYPT, bodyLen, iv, cipherData + 16, plain.get());
  mbedtls_aes_free(&aes);
  if (rc != 0) {
    LOG_ERR("LCP", "mbedtls_aes_crypt_cbc failed: %d", rc);
    return nullptr;
  }

  // W3C XML Encryption padding: last byte is pad length (1..16).
  const uint8_t pad = plain[bodyLen - 1];
  if (pad == 0 || pad > 16 || pad > bodyLen) {
    LOG_ERR("LCP", "Invalid XML-Enc padding byte: %u (wrong content key?)", static_cast<unsigned>(pad));
    return nullptr;
  }

  *outPlainLen = bodyLen - pad;
  return plain;
}

}  // namespace

bool LcpManifest::loadFromZip(ZipFile& zip) {
  entries_.clear();
  size_t xmlSize = 0;
  if (!zip.getInflatedFileSize("META-INF/encryption.xml", &xmlSize) || xmlSize == 0 ||
      xmlSize > MAX_ENCRYPTION_XML_BYTES) {
    return false;
  }

  uint8_t* xmlBuf = zip.readFileToMemory("META-INF/encryption.xml", &xmlSize, false);
  if (!xmlBuf) return false;

  XML_Parser parser = XML_ParserCreate(nullptr);
  if (!parser) {
    free(xmlBuf);
    return false;
  }

  EncryptionXmlState st;
  st.entries = &entries_;
  XML_SetUserData(parser, &st);
  XML_SetElementHandler(parser, encStartElement, encEndElement);

  const XML_Status status = XML_Parse(parser, reinterpret_cast<const char*>(xmlBuf), static_cast<int>(xmlSize), 1);
  XML_ParserFree(parser);
  free(xmlBuf);

  if (status == XML_STATUS_ERROR) {
    LOG_ERR("LCP", "Failed to parse META-INF/encryption.xml");
    entries_.clear();
    return false;
  }
  if (!entries_.empty()) {
    LOG_INF("LCP", "Detected %zu LCP-encrypted entries", entries_.size());
  }
  return !entries_.empty();
}

bool LcpManifest::isEncrypted(const std::string& normalizedPath, LcpEntryInfo* out) const {
  auto it = entries_.find(normalizedPath);
  if (it == entries_.end()) return false;
  if (out) *out = it->second;
  return true;
}

namespace LcpKeyStore {

std::string bookBasename(const std::string& pathOrName) {
  const size_t slash = pathOrName.rfind('/');
  return (slash == std::string::npos) ? pathOrName : pathOrName.substr(slash + 1);
}

bool saveLicense(const std::string& bookName, const LcpLicenseRecord& record) {
  const std::string base = bookBasename(bookName);
  if (base.empty()) return false;
  char key[14];
  makeNvsKey(base, key);

  Preferences prefs;
  if (!prefs.begin(LCP_NVS_NAMESPACE, false)) {
    LOG_ERR("LCP", "Could not open NVS namespace %s", LCP_NVS_NAMESPACE);
    return false;
  }
  const size_t written = prefs.putBytes(key, &record, sizeof(record));
  prefs.end();
  if (written != sizeof(record)) {
    LOG_ERR("LCP", "Could not store LCP license for %s", base.c_str());
    return false;
  }
  LOG_INF("LCP", "Stored LCP license for %s", base.c_str());
  return true;
}

bool loadLicense(const std::string& bookName, LcpLicenseRecord& out) {
  const std::string base = bookBasename(bookName);
  if (base.empty()) return false;
  char key[14];
  makeNvsKey(base, key);

  Preferences prefs;
  if (!prefs.begin(LCP_NVS_NAMESPACE, true)) return false;
  if (!prefs.isKey(key) || prefs.getBytesLength(key) != sizeof(LcpLicenseRecord)) {
    prefs.end();
    return false;
  }
  const size_t got = prefs.getBytes(key, &out, sizeof(LcpLicenseRecord));
  prefs.end();
  if (got != sizeof(LcpLicenseRecord)) return false;
  return out.magic[0] == 'L' && out.magic[1] == 'C' && out.magic[2] == 'P' && out.magic[3] == '1';
}

bool removeLicense(const std::string& bookName) {
  const std::string base = bookBasename(bookName);
  if (base.empty()) return false;
  char key[14];
  makeNvsKey(base, key);

  Preferences prefs;
  if (!prefs.begin(LCP_NVS_NAMESPACE, false)) return false;
  const bool removed = prefs.isKey(key) ? prefs.remove(key) : true;
  prefs.end();
  return removed;
}

bool isLicenseActiveNow(const LcpLicenseRecord& record) {
  if (record.rightsStart == 0 && record.rightsEnd == 0) return true;
  uint32_t now = 0;
  if (!halClock.getEpoch(now) || now < MIN_PLAUSIBLE_EPOCH) {
    // Allow perpetual or already-verified licenses when RTC has not synced yet,
    // unless an end bound is strictly set (time-limited loans require a valid clock).
    return record.rightsEnd == 0;
  }
  if (record.rightsStart > 0 && static_cast<uint64_t>(now) < record.rightsStart) {
    LOG_ERR("LCP", "License not yet active");
    return false;
  }
  if (record.rightsEnd > 0 && static_cast<uint64_t>(now) > record.rightsEnd) {
    LOG_ERR("LCP", "License expired");
    return false;
  }
  return true;
}

bool parseHexKey(const char* hex, uint8_t out[32]) {
  if (!hex || strlen(hex) != 64) return false;
  auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (int i = 0; i < 32; ++i) {
    const int hi = nibble(hex[i * 2]);
    const int lo = nibble(hex[i * 2 + 1]);
    if (hi < 0 || lo < 0) return false;
    out[i] = static_cast<uint8_t>((hi << 4) | lo);
  }
  return true;
}

uint8_t* decryptToMemory(const uint8_t contentKey[32], const uint8_t* cipherData, size_t cipherSize,
                         bool deflateCompressed, size_t* outSize, bool trailingNullByte) {
  size_t plainLen = 0;
  auto plain = decryptAes256Cbc(contentKey, cipherData, cipherSize, &plainLen);
  if (!plain) return nullptr;

  if (!deflateCompressed) {
    // Allocate with malloc to match ZipFile::readFileToMemory ownership contract.
    auto* result = static_cast<uint8_t*>(malloc(plainLen + (trailingNullByte ? 1 : 0)));
    if (!result) {
      LOG_ERR("LCP", "OOM allocating %zu plaintext bytes", plainLen);
      return nullptr;
    }
    memcpy(result, plain.get(), plainLen);
    if (trailingNullByte) result[plainLen] = '\0';
    if (outSize) *outSize = plainLen;
    return result;
  }

  // Inflate raw DEFLATE stream in RAM using streaming mode.
  InflateStream inflate;
  if (!inflate.init(true)) {
    LOG_ERR("LCP", "OOM initializing InflateStream");
    return nullptr;
  }
  inflate.setSource(plain.get(), plainLen);

  size_t cap = std::max<size_t>(plainLen * 2, 4096);
  size_t used = 0;
  // malloc/realloc matches ZipFile::readFileToMemory's caller free() contract.
  auto* result = static_cast<uint8_t*>(malloc(cap + 1));
  if (!result) {
    LOG_ERR("LCP", "OOM allocating inflate buffer");
    return nullptr;
  }

  auto chunk = makeUniqueNoThrow<uint8_t[]>(4096);
  if (!chunk) {
    free(result);
    return nullptr;
  }

  while (true) {
    size_t produced = 0;
    const auto st = inflate.readAtMost(chunk.get(), 4096, &produced);
    if (st == InflateStream::Status::Error) {
      LOG_ERR("LCP", "Inflate failed on decrypted LCP stream");
      free(result);
      return nullptr;
    }
    if (produced > 0) {
      if (used + produced > cap) {
        size_t nextCap = std::max(cap * 2, used + produced);
        auto* grown = static_cast<uint8_t*>(realloc(result, nextCap + 1));
        if (!grown) {
          LOG_ERR("LCP", "OOM growing inflate buffer to %zu", nextCap);
          free(result);
          return nullptr;
        }
        result = grown;
        cap = nextCap;
      }
      memcpy(result + used, chunk.get(), produced);
      used += produced;
    }
    if (st == InflateStream::Status::Done) break;
  }

  if (trailingNullByte) result[used] = '\0';
  if (outSize) *outSize = used;
  return result;
}

bool decryptToStream(const uint8_t contentKey[32], const uint8_t* cipherData, size_t cipherSize, bool deflateCompressed,
                     Print& out, size_t chunkSize, bool allowEarlyStop) {
  size_t plainLen = 0;
  auto plain = decryptAes256Cbc(contentKey, cipherData, cipherSize, &plainLen);
  if (!plain) return false;

  const size_t step = std::max<size_t>(chunkSize, 512);
  if (!deflateCompressed) {
    size_t offset = 0;
    while (offset < plainLen) {
      const size_t n = std::min(step, plainLen - offset);
      const size_t written = out.write(plain.get() + offset, n);
      if (written != n) return allowEarlyStop;
      offset += n;
    }
    return true;
  }

  InflateStream inflate;
  if (!inflate.init(true)) {
    LOG_ERR("LCP", "OOM initializing streaming InflateStream");
    return false;
  }
  inflate.setSource(plain.get(), plainLen);

  auto chunk = makeUniqueNoThrow<uint8_t[]>(step);
  if (!chunk) {
    LOG_ERR("LCP", "OOM allocating %zu stream chunk", step);
    return false;
  }

  while (true) {
    size_t produced = 0;
    const auto st = inflate.readAtMost(chunk.get(), step, &produced);
    if (st == InflateStream::Status::Error) {
      LOG_ERR("LCP", "Inflate stream error on decrypted LCP entry");
      return false;
    }
    if (produced > 0) {
      const size_t written = out.write(chunk.get(), produced);
      if (written != produced) return allowEarlyStop;
    }
    if (st == InflateStream::Status::Done) break;
  }
  return true;
}

}  // namespace LcpKeyStore
