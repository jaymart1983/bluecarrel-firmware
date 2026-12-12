#include "BceContainer.h"

#include <Logging.h>
#include <Memory.h>
#include <MinizConfig.h>
#include <mbedtls/gcm.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/sha256.h>

#include <algorithm>
#include <cstring>
#include <functional>

#include "BceKeyStore.h"
#include "util/TaskWatchdog.h"

namespace {

constexpr const char* TAG = "BCE";
constexpr const char* TEMP_EPUB_DIR = "/.crosspoint/bce_tmp";
constexpr uint8_t BCE_MAGIC[4] = {'B', 'C', 'E', '1'};
constexpr char WRAP_KDF_PREFIX[10] = {'B', 'C', 'E', '1', '|', 'W', 'R', 'A', 'P', '|'};
constexpr char KEY_AAD[8] = {'B', 'C', 'E', '1', '|', 'K', 'E', 'Y'};
constexpr char CHUNK_AAD_PREFIX[11] = {'B', 'C', 'E', '1', '|', 'C', 'H', 'U', 'N', 'K', '|'};

uint16_t readLe16(const uint8_t* p) {
  uint16_t v = 0;
  memcpy(&v, p, sizeof(v));
  return v;
}

uint32_t readLe32(const uint8_t* p) {
  uint32_t v = 0;
  memcpy(&v, p, sizeof(v));
  return v;
}

uint64_t readLe64(const uint8_t* p) {
  uint64_t v = 0;
  memcpy(&v, p, sizeof(v));
  return v;
}

void writeLe32(uint8_t* p, const uint32_t v) { memcpy(p, &v, sizeof(v)); }

bool readExact(HalFile& file, uint8_t* buf, const size_t len) {
  size_t done = 0;
  while (done < len) {
    const int n = file.read(buf + done, len - done);
    if (n <= 0) return false;
    done += static_cast<size_t>(n);
  }
  return true;
}

struct ParsedHeaderRaw {
  BceHeaderMeta meta;
  std::array<uint8_t, BceKeyStore::PUB_KEY_BYTES> ephemeralPubKey{};
  std::array<uint8_t, 8> bookNoncePrefix{};
  std::array<uint8_t, 48> wrappedBookKey{};
  uint64_t fileSize = 0;
};

bool parseHeaderFromOpenFile(HalFile& file, ParsedHeaderRaw& out) {
  out = ParsedHeaderRaw{};
  out.fileSize = file.fileSize64();
  if (out.fileSize < BceContainer::HEADER_BASE_LEN) {
    LOG_ERR(TAG, "File too small for BCE1 header (%llu bytes)", static_cast<unsigned long long>(out.fileSize));
    return false;
  }

  if (!file.seek64(0)) return false;

  uint8_t fixed[BceContainer::FIXED_HEADER_PREFIX_BYTES];
  if (!readExact(file, fixed, sizeof(fixed))) {
    LOG_ERR(TAG, "Short read on BCE1 fixed header");
    return false;
  }

  if (memcmp(fixed, BCE_MAGIC, sizeof(BCE_MAGIC)) != 0) {
    LOG_ERR(TAG, "Invalid BCE1 magic");
    return false;
  }

  const uint16_t headerLen = readLe16(fixed + 4);
  const uint8_t payloadTypeRaw = fixed[6];
  if (payloadTypeRaw != static_cast<uint8_t>(BcePayloadType::PageBook) &&
      payloadTypeRaw != static_cast<uint8_t>(BcePayloadType::Epub)) {
    LOG_ERR(TAG, "Unsupported BCE1 payload type: %u", static_cast<unsigned>(payloadTypeRaw));
    return false;
  }

  const uint8_t flags = fixed[7];
  memcpy(out.ephemeralPubKey.data(), fixed + 8, out.ephemeralPubKey.size());
  if (out.ephemeralPubKey[0] != 0x04) {
    LOG_ERR(TAG, "Invalid BCE1 ephemeral public key prefix: 0x%02X", static_cast<unsigned>(out.ephemeralPubKey[0]));
    return false;
  }

  memcpy(out.bookNoncePrefix.data(), fixed + 73, out.bookNoncePrefix.size());
  memcpy(out.wrappedBookKey.data(), fixed + 81, out.wrappedBookKey.size());

  const uint16_t width = readLe16(fixed + 129);
  const uint16_t height = readLe16(fixed + 131);
  const uint32_t chunkCount = readLe32(fixed + 133);
  const uint64_t originalSize = readLe64(fixed + 137);
  const uint16_t titleLen = readLe16(fixed + 145);

  if (titleLen > BceContainer::MAX_TEXT_FIELD_BYTES) {
    LOG_ERR(TAG, "BCE1 title length out of range: %u", static_cast<unsigned>(titleLen));
    return false;
  }

  std::string title;
  if (titleLen > 0) {
    title.resize(titleLen);
    if (!readExact(file, reinterpret_cast<uint8_t*>(&title[0]), titleLen)) {
      LOG_ERR(TAG, "Short read on BCE1 title");
      return false;
    }
  }

  uint8_t authorLenBuf[2];
  if (!readExact(file, authorLenBuf, sizeof(authorLenBuf))) {
    LOG_ERR(TAG, "Short read on BCE1 authorLen");
    return false;
  }
  const uint16_t authorLen = readLe16(authorLenBuf);
  if (authorLen > BceContainer::MAX_TEXT_FIELD_BYTES) {
    LOG_ERR(TAG, "BCE1 author length out of range: %u", static_cast<unsigned>(authorLen));
    return false;
  }

  const uint32_t expectedHeaderLen =
      static_cast<uint32_t>(BceContainer::HEADER_BASE_LEN) + static_cast<uint32_t>(titleLen) + authorLen;
  if (headerLen != expectedHeaderLen) {
    LOG_ERR(TAG, "BCE1 headerLen mismatch: got %u expected %lu", static_cast<unsigned>(headerLen),
            static_cast<unsigned long>(expectedHeaderLen));
    return false;
  }

  std::string author;
  if (authorLen > 0) {
    author.resize(authorLen);
    if (!readExact(file, reinterpret_cast<uint8_t*>(&author[0]), authorLen)) {
      LOG_ERR(TAG, "Short read on BCE1 author");
      return false;
    }
  }

  const uint64_t dirBytes = static_cast<uint64_t>(chunkCount) * BceContainer::CHUNK_DIR_ENTRY_BYTES;
  if (static_cast<uint64_t>(headerLen) + dirBytes > out.fileSize) {
    LOG_ERR(TAG, "BCE1 file truncated before end of chunk directory");
    return false;
  }

  out.meta.headerLen = headerLen;
  out.meta.payloadType = static_cast<BcePayloadType>(payloadTypeRaw);
  out.meta.flags = flags;
  out.meta.width = width;
  out.meta.height = height;
  out.meta.chunkCount = chunkCount;
  out.meta.originalSize = originalSize;
  out.meta.title = std::move(title);
  out.meta.author = std::move(author);
  return true;
}

bool unwrapBookKey(const uint8_t ephemeralPubKey[BceKeyStore::PUB_KEY_BYTES], const uint8_t wrappedBookKey[48],
                   uint8_t outBookKey[32]) {
  if (!BCE_KEYS.isReady() && !BCE_KEYS.load()) {
    LOG_ERR(TAG, "Device BCE1 key store unavailable");
    return false;
  }

  uint8_t sharedX[BceKeyStore::SHARED_SECRET_BYTES] = {};
  if (!BCE_KEYS.computeSharedSecret(ephemeralPubKey, sharedX)) {
    return false;
  }

  uint8_t wrapKey[32] = {};
  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  const int shaOk =
      mbedtls_sha256_starts(&sha, 0) == 0 &&
      mbedtls_sha256_update(&sha, reinterpret_cast<const unsigned char*>(WRAP_KDF_PREFIX), sizeof(WRAP_KDF_PREFIX)) ==
          0 &&
      mbedtls_sha256_update(&sha, sharedX, sizeof(sharedX)) == 0 &&
      mbedtls_sha256_update(&sha, ephemeralPubKey, BceKeyStore::PUB_KEY_BYTES) == 0 &&
      mbedtls_sha256_update(&sha, BCE_KEYS.publicKeyBytes(), BceKeyStore::PUB_KEY_BYTES) == 0 &&
      mbedtls_sha256_finish(&sha, wrapKey) == 0;
  mbedtls_sha256_free(&sha);
  mbedtls_platform_zeroize(sharedX, sizeof(sharedX));

  if (!shaOk) {
    mbedtls_platform_zeroize(wrapKey, sizeof(wrapKey));
    LOG_ERR(TAG, "SHA-256 wrap key derivation failed");
    return false;
  }

  auto gcm = makeUniqueNoThrow<mbedtls_gcm_context>();
  if (!gcm) {
    mbedtls_platform_zeroize(wrapKey, sizeof(wrapKey));
    LOG_ERR(TAG, "OOM: mbedtls_gcm_context");
    return false;
  }
  mbedtls_gcm_init(gcm.get());

  uint8_t zeroNonce[12] = {};
  int ret = mbedtls_gcm_setkey(gcm.get(), MBEDTLS_CIPHER_ID_AES, wrapKey, 256);
  if (ret == 0) {
    ret = mbedtls_gcm_auth_decrypt(gcm.get(), 32, zeroNonce, sizeof(zeroNonce),
                                   reinterpret_cast<const unsigned char*>(KEY_AAD), sizeof(KEY_AAD),
                                   wrappedBookKey + 32, BceContainer::GCM_TAG_BYTES, wrappedBookKey, outBookKey);
  }
  mbedtls_gcm_free(gcm.get());
  mbedtls_platform_zeroize(wrapKey, sizeof(wrapKey));

  if (ret != 0) {
    mbedtls_platform_zeroize(outBookKey, 32);
    LOG_ERR(TAG, "Book key unwrap failed (wrong device key or corrupt header): -0x%04X", static_cast<unsigned>(-ret));
    return false;
  }

  return true;
}

}  // namespace

struct BceContainer::CryptoState {
  mbedtls_gcm_context gcm;
  std::unique_ptr<tinfl_decompressor> inflator;

  CryptoState() { mbedtls_gcm_init(&gcm); }
  ~CryptoState() { mbedtls_gcm_free(&gcm); }
  CryptoState(const CryptoState&) = delete;
  CryptoState& operator=(const CryptoState&) = delete;
};

BceContainer::BceContainer() = default;

BceContainer::~BceContainer() { close(); }

std::string BceContainer::cachePathFor(const std::string& bcePath, const char* cacheRoot) {
  return std::string(cacheRoot) + "/bce_" + std::to_string(std::hash<std::string>{}(bcePath));
}

bool BceContainer::clearCache(const std::string& bcePath, const char* cacheRoot) {
  const std::string path = cachePathFor(bcePath, cacheRoot);
  if (!Storage.exists(path.c_str())) return true;
  if (!Storage.removeDir(path.c_str())) {
    LOG_ERR(TAG, "Failed to clear BCE cache: %s", path.c_str());
    return false;
  }
  return true;
}

bool BceContainer::parseHeader(const std::string& path, BceHeaderMeta& outMeta) {
  HalFile file;
  if (!Storage.openFileForRead(TAG, path, file)) {
    return false;
  }
  auto parsed = makeUniqueNoThrow<ParsedHeaderRaw>();
  if (!parsed) {
    LOG_ERR(TAG, "OOM: ParsedHeaderRaw");
    return false;
  }
  if (!parseHeaderFromOpenFile(file, *parsed)) {
    return false;
  }
  outMeta = std::move(parsed->meta);
  return true;
}

void BceContainer::cleanupTempEpubs() {
  if (Storage.exists(TEMP_EPUB_DIR)) {
    if (!Storage.removeDir(TEMP_EPUB_DIR)) {
      LOG_ERR(TAG, "Failed to remove temp BCE EPUB dir");
    }
  }
}

bool BceContainer::open(const std::string& path) {
  close();

  if (!Storage.openFileForRead(TAG, path, file_)) {
    LOG_ERR(TAG, "Could not open BCE file: %s", path.c_str());
    return false;
  }

  auto parsed = makeUniqueNoThrow<ParsedHeaderRaw>();
  if (!parsed) {
    LOG_ERR(TAG, "OOM: ParsedHeaderRaw");
    close();
    return false;
  }

  if (!parseHeaderFromOpenFile(file_, *parsed)) {
    close();
    return false;
  }

  if (!unwrapBookKey(parsed->ephemeralPubKey.data(), parsed->wrappedBookKey.data(), bookKey_.data())) {
    close();
    return false;
  }

  auto crypto = makeUniqueNoThrow<CryptoState>();
  if (!crypto) {
    LOG_ERR(TAG, "OOM: CryptoState");
    close();
    return false;
  }
  const int ret = mbedtls_gcm_setkey(&crypto->gcm, MBEDTLS_CIPHER_ID_AES, bookKey_.data(), 256);
  if (ret != 0) {
    LOG_ERR(TAG, "gcm_setkey failed: -0x%04X", static_cast<unsigned>(-ret));
    close();
    return false;
  }

  if (parsed->meta.isCompressed()) {
    crypto->inflator = makeUniqueNoThrow<tinfl_decompressor>();
    if (!crypto->inflator) {
      LOG_ERR(TAG, "OOM: tinfl_decompressor");
      close();
      return false;
    }
  }

  fileSize_ = parsed->fileSize;
  meta_ = std::move(parsed->meta);
  bookNoncePrefix_ = parsed->bookNoncePrefix;
  crypto_ = std::move(crypto);
  open_ = true;
  return true;
}

void BceContainer::close() {
  open_ = false;
  if (file_.isOpen()) {
    file_.close();
  }
  crypto_.reset();
  cipherBuf_.reset();
  cipherBufCap_ = 0;
  plainBuf_.reset();
  plainBufCap_ = 0;
  mbedtls_platform_zeroize(bookKey_.data(), bookKey_.size());
  bookNoncePrefix_.fill(0);
  fileSize_ = 0;
  meta_ = BceHeaderMeta{};
}

bool BceContainer::readChunkInfo(const uint32_t index, uint64_t& fileOffset, uint32_t& cipherLen, uint32_t& plainLen) {
  if (!open_ || index >= meta_.chunkCount) return false;

  const uint64_t entryOffset =
      static_cast<uint64_t>(meta_.headerLen) + static_cast<uint64_t>(index) * CHUNK_DIR_ENTRY_BYTES;
  if (!file_.seek64(entryOffset)) return false;

  uint8_t entry[CHUNK_DIR_ENTRY_BYTES];
  if (!readExact(file_, entry, sizeof(entry))) return false;

  fileOffset = readLe64(entry);
  cipherLen = readLe32(entry + 8);
  plainLen = readLe32(entry + 12);
  return true;
}

bool BceContainer::readChunk(const uint32_t index, uint8_t* outBuf, const size_t outCap, size_t& outLen) {
  outLen = 0;
  if (!open_ || !crypto_ || !outBuf || index >= meta_.chunkCount) return false;

  uint64_t fileOffset = 0;
  uint32_t cipherLen = 0;
  uint32_t plainLen = 0;
  if (!readChunkInfo(index, fileOffset, cipherLen, plainLen)) {
    LOG_ERR(TAG, "Failed to read chunk directory entry %lu", static_cast<unsigned long>(index));
    return false;
  }

  if (cipherLen > MAX_CHUNK_BYTES || plainLen > MAX_CHUNK_BYTES || plainLen > outCap) {
    LOG_ERR(TAG, "Chunk %lu size invalid (cipher=%lu plain=%lu cap=%u)", static_cast<unsigned long>(index),
            static_cast<unsigned long>(cipherLen), static_cast<unsigned long>(plainLen),
            static_cast<unsigned>(outCap));
    return false;
  }

  const uint64_t totalRecordBytes = static_cast<uint64_t>(cipherLen) + GCM_TAG_BYTES;
  const uint64_t dirEnd =
      static_cast<uint64_t>(meta_.headerLen) + static_cast<uint64_t>(meta_.chunkCount) * CHUNK_DIR_ENTRY_BYTES;
  if (fileOffset < dirEnd || fileOffset > fileSize_ || totalRecordBytes > fileSize_ - fileOffset) {
    LOG_ERR(TAG, "Chunk %lu offset out of bounds", static_cast<unsigned long>(index));
    return false;
  }

  const size_t needCipher = static_cast<size_t>(totalRecordBytes);
  if (cipherBufCap_ < needCipher) {
    auto nextBuf = makeUniqueNoThrow<uint8_t[]>(needCipher);
    if (!nextBuf) {
      LOG_ERR(TAG, "OOM: chunk cipher buffer (%u bytes)", static_cast<unsigned>(needCipher));
      return false;
    }
    cipherBuf_ = std::move(nextBuf);
    cipherBufCap_ = needCipher;
  }

  if (!file_.seek64(fileOffset) || !readExact(file_, cipherBuf_.get(), needCipher)) {
    LOG_ERR(TAG, "Short read on chunk %lu payload", static_cast<unsigned long>(index));
    return false;
  }

  uint8_t nonce[12];
  memcpy(nonce, bookNoncePrefix_.data(), 8);
  writeLe32(nonce + 8, index);

  uint8_t aad[15];
  memcpy(aad, CHUNK_AAD_PREFIX, sizeof(CHUNK_AAD_PREFIX));
  writeLe32(aad + sizeof(CHUNK_AAD_PREFIX), index);

  const uint8_t* tag = cipherBuf_.get() + cipherLen;

  if (!meta_.isCompressed()) {
    if (cipherLen != plainLen) {
      LOG_ERR(TAG, "Uncompressed chunk %lu length mismatch (%lu != %lu)", static_cast<unsigned long>(index),
              static_cast<unsigned long>(cipherLen), static_cast<unsigned long>(plainLen));
      return false;
    }
    const int ret = mbedtls_gcm_auth_decrypt(&crypto_->gcm, cipherLen, nonce, sizeof(nonce), aad, sizeof(aad), tag,
                                             GCM_TAG_BYTES, cipherBuf_.get(), outBuf);
    if (ret != 0) {
      LOG_ERR(TAG, "GCM auth failed on chunk %lu: -0x%04X", static_cast<unsigned long>(index),
              static_cast<unsigned>(-ret));
      return false;
    }
    outLen = plainLen;
    return true;
  }

  if (!crypto_->inflator) return false;

  if (plainBufCap_ < cipherLen) {
    const size_t allocSize = std::max<size_t>(cipherLen, 1);
    auto nextBuf = makeUniqueNoThrow<uint8_t[]>(allocSize);
    if (!nextBuf) {
      LOG_ERR(TAG, "OOM: chunk decrypt buffer (%u bytes)", static_cast<unsigned>(allocSize));
      return false;
    }
    plainBuf_ = std::move(nextBuf);
    plainBufCap_ = allocSize;
  }

  const int ret = mbedtls_gcm_auth_decrypt(&crypto_->gcm, cipherLen, nonce, sizeof(nonce), aad, sizeof(aad), tag,
                                           GCM_TAG_BYTES, cipherBuf_.get(), plainBuf_.get());
  if (ret != 0) {
    LOG_ERR(TAG, "GCM auth failed on compressed chunk %lu: -0x%04X", static_cast<unsigned long>(index),
            static_cast<unsigned>(-ret));
    return false;
  }

  tinfl_init(crypto_->inflator.get());
  size_t inBytes = cipherLen;
  size_t outBytes = outCap;
  const tinfl_status st = tinfl_decompress(
      crypto_->inflator.get(), plainBuf_.get(), &inBytes, outBuf, outBuf, &outBytes,
      TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
  if (st != TINFL_STATUS_DONE || outBytes != plainLen) {
    LOG_ERR(TAG, "Zlib inflate failed on chunk %lu (status=%d, got=%u expected=%lu)",
            static_cast<unsigned long>(index), static_cast<int>(st), static_cast<unsigned>(outBytes),
            static_cast<unsigned long>(plainLen));
    return false;
  }

  outLen = outBytes;
  return true;
}

bool BceContainer::decryptEpubToCache(const std::string& bcePath, std::string& outTempEpubPath) {
  outTempEpubPath.clear();

  auto container = makeUniqueNoThrow<BceContainer>();
  if (!container) {
    LOG_ERR(TAG, "OOM: BceContainer");
    return false;
  }
  if (!container->open(bcePath)) {
    return false;
  }
  if (container->meta().payloadType != BcePayloadType::Epub) {
    LOG_ERR(TAG, "BCE container is not an EPUB payload");
    return false;
  }

  if (!Storage.ensureDirectoryExists(TEMP_EPUB_DIR)) {
    LOG_ERR(TAG, "Could not create temp BCE EPUB dir");
    return false;
  }

  const std::string tempPath =
      std::string(TEMP_EPUB_DIR) + "/epub_" + std::to_string(std::hash<std::string>{}(bcePath)) + ".epub";
  if (Storage.exists(tempPath.c_str())) {
    Storage.remove(tempPath.c_str());
  }

  std::unique_ptr<uint8_t[]> chunkBuf;
  size_t chunkBufCap = 0;
  uint64_t totalWritten = 0;
  bool ok = true;

  {
    HalFile out;
    if (!Storage.openFileForWrite(TAG, tempPath, out)) {
      LOG_ERR(TAG, "Could not open temp EPUB for write: %s", tempPath.c_str());
      return false;
    }

    const uint32_t count = container->meta().chunkCount;
    for (uint32_t i = 0; i < count; i++) {
      resetTaskWatchdogIfSubscribed();

      uint64_t fileOffset = 0;
      uint32_t cipherLen = 0;
      uint32_t plainLen = 0;
      if (!container->readChunkInfo(i, fileOffset, cipherLen, plainLen) || plainLen > MAX_CHUNK_BYTES) {
        LOG_ERR(TAG, "Invalid EPUB chunk %lu metadata", static_cast<unsigned long>(i));
        ok = false;
        break;
      }

      if (plainLen == 0) continue;

      if (chunkBufCap < plainLen) {
        auto nextBuf = makeUniqueNoThrow<uint8_t[]>(plainLen);
        if (!nextBuf) {
          LOG_ERR(TAG, "OOM: EPUB chunk buffer (%lu bytes)", static_cast<unsigned long>(plainLen));
          ok = false;
          break;
        }
        chunkBuf = std::move(nextBuf);
        chunkBufCap = plainLen;
      }

      size_t outLen = 0;
      if (!container->readChunk(i, chunkBuf.get(), chunkBufCap, outLen)) {
        ok = false;
        break;
      }

      size_t written = 0;
      while (written < outLen) {
        const size_t n = out.write(chunkBuf.get() + written, outLen - written);
        if (n == 0) {
          LOG_ERR(TAG, "Short write extracting BCE EPUB chunk %lu", static_cast<unsigned long>(i));
          ok = false;
          break;
        }
        written += n;
      }
      if (!ok) break;
      totalWritten += outLen;
    }

    if (ok) {
      out.flush();
    }
  }

  if (ok && container->meta().originalSize > 0 && totalWritten != container->meta().originalSize) {
    LOG_ERR(TAG, "BCE EPUB size mismatch: wrote %llu expected %llu", static_cast<unsigned long long>(totalWritten),
            static_cast<unsigned long long>(container->meta().originalSize));
    ok = false;
  }

  if (!ok) {
    Storage.remove(tempPath.c_str());
    return false;
  }

  outTempEpubPath = tempPath;
  LOG_INF(TAG, "Decrypted BCE EPUB (%llu bytes) to session temp cache",
          static_cast<unsigned long long>(totalWritten));
  return true;
}
