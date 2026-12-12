#pragma once

#include <Print.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>

class ZipFile;

// Per-book Readium LCP (ISO/IEC 23078-2) content key & rights window stored in
// NVS namespace "lcpkeys" (never persisted as plaintext on the SD card).
struct LcpLicenseRecord {
  uint8_t magic[4] = {'L', 'C', 'P', '1'};
  uint8_t contentKey[32] = {};
  uint64_t rightsStart = 0;  // Unix epoch seconds; 0 = unbounded
  uint64_t rightsEnd = 0;    // Unix epoch seconds; 0 = perpetual
  char licenseId[48] = {};
};

struct LcpEntryInfo {
  bool deflateCompressed = false;
  uint32_t originalLength = 0;
};

// Parsed subset of META-INF/encryption.xml for a single opened EPUB.
class LcpManifest {
 public:
  // Scans META-INF/encryption.xml if present. Returns true if at least one
  // Readium LCP AES-256-CBC encrypted entry was found.
  bool loadFromZip(ZipFile& zip);

  bool isEncrypted(const std::string& normalizedPath, LcpEntryInfo* out = nullptr) const;
  bool empty() const { return entries_.empty(); }

 private:
  std::unordered_map<std::string, LcpEntryInfo> entries_;
};

namespace LcpKeyStore {

// Extracts the book filename basename from a full SD path (e.g. "/Books/a.epub" -> "a.epub").
std::string bookBasename(const std::string& pathOrName);

// Saves or replaces the LCP license record for `bookName` in NVS.
bool saveLicense(const std::string& bookName, const LcpLicenseRecord& record);

// Loads the LCP license record for `bookName` from NVS.
bool loadLicense(const std::string& bookName, LcpLicenseRecord& out);

// Removes any stored LCP license for `bookName` from NVS.
bool removeLicense(const std::string& bookName);

// Checks whether the license time window is currently valid against HalClock.
bool isLicenseActiveNow(const LcpLicenseRecord& record);

// Parses a 64-character hex string into a 32-byte AES-256 key.
bool parseHexKey(const char* hex, uint8_t out[32]);

// Decrypts a Readium LCP AES-256-CBC resource (and inflates if deflateCompressed)
// strictly in RAM. Returns a malloc-allocated buffer matching ZipFile::readFileToMemory.
uint8_t* decryptToMemory(const uint8_t contentKey[32], const uint8_t* cipherData, size_t cipherSize,
                         bool deflateCompressed, size_t* outSize, bool trailingNullByte);

// Decrypts (and inflates if needed) a Readium LCP resource and streams plaintext into `out`.
bool decryptToStream(const uint8_t contentKey[32], const uint8_t* cipherData, size_t cipherSize, bool deflateCompressed,
                     Print& out, size_t chunkSize, bool allowEarlyStop);

}  // namespace LcpKeyStore
