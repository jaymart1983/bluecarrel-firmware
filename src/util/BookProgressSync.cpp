#include "BookProgressSync.h"

#include <Epub.h>
#include <FsHelpers.h>
#include <HalClock.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Txt.h>
#include <Xtc.h>

#include <atomic>
#include <cctype>

#include "BceContainer.h"
#include "activities/reader/ProgressFile.h"

namespace {

constexpr const char* TAG = "BSYN";
constexpr const char* CACHE_ROOT = "/.crosspoint";
std::atomic<uint32_t> g_syncJumpGen{0};

int hexValue(const char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

}  // namespace

namespace BookProgressSync {

const char* applyResultName(const ApplyResult result) {
  switch (result) {
    case ApplyResult::APPLIED:
      return "applied";
    case ApplyResult::SKIPPED_OLDER:
      return "skipped_older";
    case ApplyResult::NOT_FOUND:
      return "not_found";
    case ApplyResult::UNSUPPORTED:
      return "unsupported";
    case ApplyResult::INVALID:
      return "invalid";
    case ApplyResult::WRITE_FAILED:
      return "write_failed";
  }
  return "invalid";
}

bool isSupportedBookName(const std::string& fileName) {
  return FsHelpers::hasEpubExtension(fileName) || FsHelpers::hasXtcExtension(fileName) ||
         FsHelpers::hasBceExtension(fileName) || FsHelpers::hasTxtExtension(fileName) ||
         FsHelpers::hasMarkdownExtension(fileName);
}

std::string cachePathForBook(const std::string& fullPath) {
  // Each constructor only hashes the path -- no file is opened -- so this is
  // cheap enough to run per book while walking a whole shelf.
  if (FsHelpers::hasEpubExtension(fullPath)) return Epub(fullPath, CACHE_ROOT).getCachePath();
  if (FsHelpers::hasXtcExtension(fullPath)) return Xtc(fullPath, CACHE_ROOT).getCachePath();
  if (FsHelpers::hasBceExtension(fullPath)) return BceContainer::cachePathFor(fullPath, CACHE_ROOT);
  if (FsHelpers::hasTxtExtension(fullPath) || FsHelpers::hasMarkdownExtension(fullPath)) {
    return Txt(fullPath, CACHE_ROOT).getCachePath();
  }
  return {};
}

bool readProgressBlob(const std::string& cachePath, uint8_t* out, size_t& len) {
  len = 0;
  if (cachePath.empty()) return false;
  HalFile f;
  if (!Storage.openFileForRead(TAG, cachePath + "/progress.bin", f)) return false;
  // One byte past the largest known format, so a longer file is detected rather
  // than silently truncated into a valid-looking position.
  uint8_t buffer[MAX_PROGRESS_BYTES + 1] = {};
  const int read = f.read(buffer, sizeof(buffer));
  f.close();
  if (read <= 0 || read > static_cast<int>(MAX_PROGRESS_BYTES)) return false;
  len = static_cast<size_t>(read);
  for (size_t i = 0; i < len; i++) out[i] = buffer[i];
  return true;
}

std::string encodeLocation(const uint8_t* data, const size_t len) {
  static constexpr char hex[] = "0123456789abcdef";
  std::string out;
  out.resize(len * 2);
  for (size_t i = 0; i < len; i++) {
    out[i * 2] = hex[data[i] >> 4];
    out[i * 2 + 1] = hex[data[i] & 0x0F];
  }
  return out;
}

bool decodeLocation(const std::string& hex, uint8_t* out, size_t& len) {
  len = 0;
  if (hex.empty() || (hex.size() % 2) != 0 || hex.size() > MAX_PROGRESS_BYTES * 2) return false;
  for (size_t i = 0; i < hex.size(); i += 2) {
    const int hi = hexValue(hex[i]);
    const int lo = hexValue(hex[i + 1]);
    if (hi < 0 || lo < 0) return false;
    out[i / 2] = static_cast<uint8_t>((hi << 4) | lo);
  }
  len = hex.size() / 2;
  return true;
}

bool isValidLocationLength(const std::string& fileName, const size_t len) {
  if (FsHelpers::hasEpubExtension(fileName)) {
    // EpubReaderActivity::loadProgress dispatches on exactly these three: 4 is
    // the original spine+page form, 6 adds the chapter page count, 10 adds the
    // visible-text offset.
    return len == 4 || len == 6 || len == 10;
  }
  if (FsHelpers::hasBceExtension(fileName)) return len == 4 || len == 6 || len == 10;
  if (FsHelpers::hasXtcExtension(fileName)) return len == 4;
  if (FsHelpers::hasTxtExtension(fileName) || FsHelpers::hasMarkdownExtension(fileName)) return len == 4;
  return false;
}

ApplyResult applyProgress(const char* booksRoot, const std::string& relativePath, const std::string& locationHex,
                          const uint32_t timestamp, const SpineJump& jump, const uint16_t percentBp) {
  if (!booksRoot || relativePath.empty()) return ApplyResult::INVALID;
  // Checked before anything else so a file the reader cannot open is reported as
  // exactly that, rather than as a malformed position.
  if (!isSupportedBookName(relativePath)) return ApplyResult::UNSUPPORTED;
  // A timestamp the device would not accept from its own clock is not a basis
  // for overwriting a position; there is no "just apply it anyway" path.
  if (!HalClock::isPlausibleEpoch(timestamp)) return ApplyResult::INVALID;

  // Remote progress without a native progress.bin location arrives as a spine
  // jump and/or book percentage. Stage it in syncjump.bin so the reader can
  // verify it is strictly forward and prompt the user on open without
  // overwriting local progress.bin or progress.time.
  const bool jumpOnly = locationHex.empty() && (jump.present || percentBp > 0);

  uint8_t location[MAX_PROGRESS_BYTES] = {};
  size_t locationLen = 0;
  if (!jumpOnly) {
    if (!decodeLocation(locationHex, location, locationLen)) return ApplyResult::INVALID;
    if (!isValidLocationLength(relativePath, locationLen)) return ApplyResult::INVALID;
  }

  const std::string fullPath = std::string(booksRoot) + "/" + relativePath;
  if (!Storage.exists(fullPath.c_str())) return ApplyResult::NOT_FOUND;

  const std::string cachePath = cachePathForBook(fullPath);

  uint32_t deviceEpoch = 0;
  uint16_t devicePercentBp = 0;
  bool hasDevicePercent = false;
  if (ProgressFile::readSidecar(cachePath, deviceEpoch, devicePercentBp, hasDevicePercent)) {
    if (timestamp <= deviceEpoch) {
      LOG_DBG(TAG, "Skipping %s: incoming %lu is not newer than %lu", relativePath.c_str(),
              static_cast<unsigned long>(timestamp), static_cast<unsigned long>(deviceEpoch));
      return ApplyResult::SKIPPED_OLDER;
    }
    // Strictly forward-only: never move a book backwards even when a remote row
    // carries a newer timestamp.
    if (hasDevicePercent && percentBp > 0 && percentBp <= devicePercentBp) {
      LOG_DBG(TAG, "Skipping %s: incoming %u bp is not ahead of local %u bp", relativePath.c_str(),
              static_cast<unsigned>(percentBp), static_cast<unsigned>(devicePercentBp));
      return ApplyResult::SKIPPED_OLDER;
    }
  } else {
    LOG_DBG(TAG, "%s has no saved timestamp (legacy or clockless save); incoming %lu evaluated", relativePath.c_str(),
            static_cast<unsigned long>(timestamp));
  }

  // Additional forward guard for EPUB spine jumps when local progress.bin exists
  // without a v2 percent sidecar.
  if (jump.present && FsHelpers::hasEpubExtension(relativePath)) {
    uint8_t localBlob[MAX_PROGRESS_BYTES] = {};
    size_t localLen = 0;
    if (readProgressBlob(cachePath, localBlob, localLen) && localLen >= 2) {
      const uint16_t localSpine = static_cast<uint16_t>(localBlob[0] | (localBlob[1] << 8));
      if (jump.spineIndex < localSpine) {
        LOG_DBG(TAG, "Skipping %s: incoming spine %u is behind local spine %u", relativePath.c_str(),
                static_cast<unsigned>(jump.spineIndex), static_cast<unsigned>(localSpine));
        return ApplyResult::SKIPPED_OLDER;
      }
    }
  }

  if (!Storage.ensureDirectoryExists(cachePath.c_str())) {
    LOG_ERR(TAG, "Could not create cache dir for %s", relativePath.c_str());
    return ApplyResult::WRITE_FAILED;
  }

  if (jumpOnly) {
    // Keep the furthest-forward pending jump if one is already waiting.
    ProgressFile::SyncJumpRecord existing;
    if (ProgressFile::readSyncJump(cachePath, existing)) {
      const bool behindPercent = existing.percentBp > 0 && percentBp > 0 && percentBp <= existing.percentBp;
      const bool notNewerSamePct = existing.timestamp > 0 && timestamp <= existing.timestamp &&
                                   (percentBp == 0 || percentBp <= existing.percentBp);
      if (behindPercent || notNewerSamePct) {
        LOG_DBG(TAG, "Skipping %s: existing pending jump (%u bp @ %lu) is at least as far ahead",
                relativePath.c_str(), static_cast<unsigned>(existing.percentBp),
                static_cast<unsigned long>(existing.timestamp));
        return ApplyResult::SKIPPED_OLDER;
      }
    }
    const uint16_t sIdx = jump.present ? jump.spineIndex : 0;
    const float sFrac = jump.present ? jump.fraction : 0.0f;
    const uint16_t sCnt = jump.present ? jump.spineCount : 0;
    if (!ProgressFile::writeSyncJump(cachePath, sIdx, sFrac, sCnt, percentBp, timestamp)) {
      LOG_ERR(TAG, "Could not write sync jump for %s", relativePath.c_str());
      return ApplyResult::WRITE_FAILED;
    }
    g_syncJumpGen.fetch_add(1, std::memory_order_release);
    LOG_INF(TAG, "Staged forward sync prompt for %s: %u bp (spine %u/%u @ %lu)", relativePath.c_str(),
            static_cast<unsigned>(percentBp), static_cast<unsigned>(sIdx), static_cast<unsigned>(sCnt),
            static_cast<unsigned long>(timestamp));
    return ApplyResult::APPLIED;
  }

  if (jump.present) {
    if (!ProgressFile::writeSyncJump(cachePath, jump.spineIndex, jump.fraction, jump.spineCount, percentBp,
                                     timestamp)) {
      LOG_ERR(TAG, "Could not write sync jump for %s", relativePath.c_str());
    } else {
      g_syncJumpGen.fetch_add(1, std::memory_order_release);
    }
  }

  if (!ProgressFile::writeAtomicAt(cachePath, location, locationLen, timestamp, percentBp)) {
    return ApplyResult::WRITE_FAILED;
  }
  LOG_INF(TAG, "Applied progress for %s (%u bytes @ %lu)", relativePath.c_str(), static_cast<unsigned>(locationLen),
          static_cast<unsigned long>(timestamp));
  return ApplyResult::APPLIED;
}

uint32_t syncJumpGeneration() { return g_syncJumpGen.load(std::memory_order_acquire); }

}  // namespace BookProgressSync
