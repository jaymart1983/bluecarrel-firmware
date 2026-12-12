#pragma once

#include <HalStorage.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

enum class BcePayloadType : uint8_t {
  Unknown = 0,
  PageBook = 1,
  Epub = 2,
};

struct BceHeaderMeta {
  uint16_t headerLen = 0;
  BcePayloadType payloadType = BcePayloadType::Unknown;
  uint8_t flags = 0;
  uint16_t width = 0;
  uint16_t height = 0;
  uint32_t chunkCount = 0;
  uint64_t originalSize = 0;
  std::string title;
  std::string author;

  static constexpr uint8_t FLAG_ZLIB = 0x01;
  static constexpr uint8_t FLAG_COMPLETE = 0x02;

  bool isCompressed() const { return (flags & FLAG_ZLIB) != 0; }
  bool isComplete() const { return (flags & FLAG_COMPLETE) != 0; }
};

/**
 * Reader for BCE1 (Bluecarrel Encrypted Book) containers.
 *
 * Supports lightweight header-only inspection for library/shelf indexing
 * (parseHeader), authenticated per-chunk decryption + optional RFC 1950 zlib
 * inflation for pagebook reading (open / readChunk), and session-scoped EPUB
 * extraction with automatic cleanup (decryptEpubToCache / cleanupTempEpubs).
 */
class BceContainer {
 public:
  static constexpr size_t FIXED_HEADER_PREFIX_BYTES = 147;
  static constexpr size_t HEADER_BASE_LEN = 149;
  static constexpr size_t MAX_TEXT_FIELD_BYTES = 256;
  static constexpr size_t CHUNK_DIR_ENTRY_BYTES = 16;
  static constexpr size_t GCM_TAG_BYTES = 16;
  static constexpr size_t MAX_CHUNK_BYTES = 1024UL * 1024UL;

  BceContainer();
  ~BceContainer();

  BceContainer(const BceContainer&) = delete;
  BceContainer& operator=(const BceContainer&) = delete;

  static std::string cachePathFor(const std::string& bcePath, const char* cacheRoot = "/.crosspoint");
  static bool clearCache(const std::string& bcePath, const char* cacheRoot = "/.crosspoint");

  // Lightweight metadata read from the BCE1 header only (no ECDH or chunk reads).
  static bool parseHeader(const std::string& path, BceHeaderMeta& outMeta);

  // Decrypts a payloadType == Epub BCE1 container to a session-scoped temp file
  // under /.crosspoint/bce_tmp. Callers must remove the temp file on exit and
  // call cleanupTempEpubs() on boot/sleep.
  static bool decryptEpubToCache(const std::string& bcePath, std::string& outTempEpubPath);

  // Removes any temporary decrypted EPUB files from /.crosspoint/bce_tmp.
  static void cleanupTempEpubs();

  // Opens the container, validates the header, unwraps the AES-256 book key
  // using BCE_KEYS, and keeps the file handle open for chunk reads.
  bool open(const std::string& path);
  void close();

  bool isOpen() const { return open_; }
  const BceHeaderMeta& meta() const { return meta_; }

  bool readChunkInfo(uint32_t index, uint64_t& fileOffset, uint32_t& cipherLen, uint32_t& plainLen);
  bool readChunk(uint32_t index, uint8_t* outBuf, size_t outCap, size_t& outLen);

 private:
  struct CryptoState;

  bool open_ = false;
  HalFile file_;
  uint64_t fileSize_ = 0;
  BceHeaderMeta meta_{};
  std::array<uint8_t, 8> bookNoncePrefix_{};
  std::array<uint8_t, 32> bookKey_{};
  std::unique_ptr<CryptoState> crypto_;
  std::unique_ptr<uint8_t[]> cipherBuf_;
  size_t cipherBufCap_ = 0;
  std::unique_ptr<uint8_t[]> plainBuf_;
  size_t plainBufCap_ = 0;
};
