#if FREEINK_CAP_BLE_TRANSFER
#include "network/BleLink.h"
#endif
#include "BcePageBookReaderActivity.h"

#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>

#include <algorithm>
#include <cstring>

#include "CrossPointSettings.h"
#include "ProgressFile.h"
#include "ReaderUtils.h"
#include "activities/util/FrontlightPanelActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace {

constexpr const char* TAG = "BCER";
constexpr const char* BOOK_META_DIR = "/.crosspoint/bookmeta";
constexpr size_t MAX_PAGE_BITMAP_BYTES = 256UL * 1024UL;

}  // namespace

bool BcePageBookReaderActivity::loadBook() {
  auto loaded = makeUniqueNoThrow<BceContainer>();
  if (!loaded) {
    LOG_ERR(TAG, "OOM: BceContainer");
    return false;
  }

  if (!loaded->open(bookPath)) {
    LOG_ERR(TAG, "Failed to open BCE pagebook: %s", bookPath.c_str());
    return false;
  }

  const auto& meta = loaded->meta();
  if (meta.payloadType != BcePayloadType::PageBook || meta.width == 0 || meta.height == 0) {
    LOG_ERR(TAG, "Invalid BCE pagebook geometry (%ux%u, type=%u)", static_cast<unsigned>(meta.width),
            static_cast<unsigned>(meta.height), static_cast<unsigned>(meta.payloadType));
    return false;
  }

  const size_t rowBytes = (static_cast<size_t>(meta.width) + 7) / 8;
  const size_t bitmapBytes = rowBytes * static_cast<size_t>(meta.height);
  if (bitmapBytes == 0 || bitmapBytes > MAX_PAGE_BITMAP_BYTES) {
    LOG_ERR(TAG, "Unsupported BCE page bitmap size (%u bytes)", static_cast<unsigned>(bitmapBytes));
    return false;
  }

  auto buf = makeUniqueNoThrow<uint8_t[]>(bitmapBytes);
  if (!buf) {
    LOG_ERR(TAG, "OOM: page buffer (%u bytes)", static_cast<unsigned>(bitmapBytes));
    return false;
  }

  container = std::move(loaded);
  pageBuffer = std::move(buf);
  pageBufferSize = bitmapBytes;
  cachePath = BceContainer::cachePathFor(bookPath);
  Storage.ensureDirectoryExists(cachePath.c_str());
  loadProgress();
  return true;
}

void BcePageBookReaderActivity::onExit() {
  ReaderActivity::onExit();
  if (container) {
    container->close();
    container.reset();
  }
  pageBuffer.reset();
  pageBufferSize = 0;
}

std::string BcePageBookReaderActivity::getBookTitle() const {
  if (container && !container->meta().title.empty()) {
    return container->meta().title;
  }
  size_t lastSlash = bookPath.find_last_of('/');
  lastSlash = (lastSlash == std::string::npos) ? 0 : lastSlash + 1;
  const size_t lastDot = bookPath.find_last_of('.');
  if (lastDot == std::string::npos || lastDot <= lastSlash) {
    return bookPath.substr(lastSlash);
  }
  return bookPath.substr(lastSlash, lastDot - lastSlash);
}

std::string BcePageBookReaderActivity::getBookThumbBmpPath() const {
  const size_t slash = bookPath.find_last_of('/');
  const std::string fileName = (slash == std::string::npos) ? bookPath : bookPath.substr(slash + 1);
  const std::string coverPath = std::string(BOOK_META_DIR) + "/" + fileName + ".bmp";
  return Storage.exists(coverPath.c_str()) ? coverPath : "";
}

void BcePageBookReaderActivity::applyInitialOrientation() { ReaderUtils::applyUiOrientation(renderer); }

bool BcePageBookReaderActivity::handleFormatInput() {
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) ||
      ReaderUtils::isTouchMenuGesture(renderer, mappedInput)) {
    auto panel = makeUniqueNoThrow<FrontlightPanelActivity>(renderer, mappedInput);
    if (!panel) {
      LOG_ERR(TAG, "OOM: FrontlightPanelActivity");
      return true;
    }
    activityManager.pushActivity(std::move(panel));
    return true;
  }

  if (SETTINGS.touchReaderControls != CrossPointSettings::TOUCH_READER_SWIPE && mappedInput.wasBackGesture()) {
    onGoHome();
    return true;
  }
  return false;
}

void BcePageBookReaderActivity::renderBook() {
  if (!container || !pageBuffer) {
    return;
  }

  renderPage();
  saveProgress();
}

void BcePageBookReaderActivity::renderStatusBarOverlay(GfxRenderer& renderer,
                                                       const StatusBarOverlayPosition position) const {
  const auto sb = SETTINGS.statusBarSpec();
  const bool drawBottom = sb.xtcMode == CrossPointSettings::XTC_STATUS_BAR_MODE::XTC_STATUS_BAR_BOTTOM &&
                          position == StatusBarOverlayPosition::Bottom;
  const bool drawTop = sb.xtcMode == CrossPointSettings::XTC_STATUS_BAR_MODE::XTC_STATUS_BAR_TOP &&
                       position == StatusBarOverlayPosition::Top;
  if (!drawBottom && !drawTop) {
    return;
  }

  const int statusBarHeight = UITheme::getInstance().getStatusBarHeight();
  if (statusBarHeight <= 0) {
    return;
  }

  int orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft;
  renderer.getOrientedViewableTRBL(&orientedMarginTop, &orientedMarginRight, &orientedMarginBottom,
                                   &orientedMarginLeft);

  int clearY;
  int paddingBottom = 0;
  if (position == StatusBarOverlayPosition::Bottom) {
    clearY = renderer.getScreenHeight() - orientedMarginBottom - statusBarHeight - 4;
    if (clearY < 0) {
      clearY = 0;
    }
  } else {
    clearY = orientedMarginTop;
    paddingBottom = renderer.getScreenHeight() - statusBarHeight - orientedMarginBottom - orientedMarginTop - 4;
  }
  const int clearHeight = position == StatusBarOverlayPosition::Bottom
                              ? renderer.getScreenHeight() - orientedMarginBottom - clearY
                              : statusBarHeight + 4;
  if (clearHeight > 0) {
    renderer.fillRect(0, clearY, renderer.getScreenWidth(), clearHeight, false);
  }

  const int pageCount = static_cast<int>(container->meta().chunkCount);
  const int displayPage = static_cast<int>(currentPage) + 1;
  const float progress = pageCount > 0 ? (static_cast<float>(displayPage) * 100.0f) / pageCount : 0.0f;
  const std::string title =
      sb.titleMode == CrossPointSettings::STATUS_BAR_TITLE::HIDE_TITLE ? "" : getBookTitle();
  GUI.drawStatusBar(renderer, progress, displayPage, pageCount, title, paddingBottom);
}

void BcePageBookReaderActivity::renderPage() {
  const uint16_t pageWidth = container->meta().width;
  const uint16_t pageHeight = container->meta().height;
  const uint32_t pageCount = container->meta().chunkCount;

  size_t bytesRead = 0;
  if (!container->readChunk(currentPage, pageBuffer.get(), pageBufferSize, bytesRead) || bytesRead < pageBufferSize) {
    LOG_ERR(TAG, "Failed to decrypt page %lu/%lu (got %u/%u bytes)", static_cast<unsigned long>(currentPage + 1),
            static_cast<unsigned long>(pageCount), static_cast<unsigned>(bytesRead),
            static_cast<unsigned>(pageBufferSize));
    renderer.clearScreen();
    renderer.drawCenteredText(UI_12_FONT_ID, renderer.getScreenHeight() / 2, tr(STR_PAGE_LOAD_ERROR), true,
                              EpdFontFamily::BOLD);
    renderer.displayBuffer();
    return;
  }

  const bool manualRefreshPending = forcedRefreshPending;
  forcedRefreshPending = false;

  // ActivityManager::renderTaskLoop sets display.setInverted(SETTINGS.screenInverted != 0),
  // so drawing logical light-mode pixels (white background, black ink) gives instant
  // offline Day/Night inversion across both the page bitmap and the status bar overlay.
  renderer.clearScreen();

  const uint16_t screenW = static_cast<uint16_t>(renderer.getScreenWidth());
  const uint16_t screenH = static_cast<uint16_t>(renderer.getScreenHeight());
  const uint16_t maxSrcX = std::min<uint16_t>(pageWidth, screenW);
  const uint16_t maxSrcY = std::min<uint16_t>(pageHeight, screenH);
  const int16_t offsetX = (screenW > maxSrcX) ? static_cast<int16_t>((screenW - maxSrcX) / 2) : 0;
  const int16_t offsetY = (screenH > maxSrcY) ? static_cast<int16_t>((screenH - maxSrcY) / 2) : 0;
  const size_t srcRowBytes = (static_cast<size_t>(pageWidth) + 7) / 8;
  const size_t visibleRowBytes = (static_cast<size_t>(maxSrcX) + 7) / 8;

  for (uint16_t srcY = 0; srcY < maxSrcY; srcY++) {
    const uint8_t* row = pageBuffer.get() + static_cast<size_t>(srcY) * srcRowBytes;
    const int16_t dstY = static_cast<int16_t>(offsetY + srcY);
    for (size_t byteIdx = 0; byteIdx < visibleRowBytes; byteIdx++) {
      const uint8_t b = row[byteIdx];
      if (b == 0xFF) continue;
      const uint16_t baseX = static_cast<uint16_t>(byteIdx * 8);
      for (uint8_t bit = 0; bit < 8; bit++) {
        const uint16_t srcX = static_cast<uint16_t>(baseX + bit);
        if (srcX >= maxSrcX) break;
        if (((b >> (7 - bit)) & 1U) == 0) {
          renderer.drawPixel(static_cast<int16_t>(offsetX + srcX), dstY, true);
        }
      }
    }
  }

  if (SETTINGS.statusBarSpec().xtcMode == CrossPointSettings::XTC_STATUS_BAR_MODE::XTC_STATUS_BAR_TOP) {
    renderStatusBarOverlay(renderer, StatusBarOverlayPosition::Top);
  } else {
    renderStatusBarOverlay(renderer, StatusBarOverlayPosition::Bottom);
  }

  if (manualRefreshPending) {
    renderer.displayBuffer(HalDisplay::HALF_REFRESH);
  } else {
    ReaderUtils::displayReaderPage(renderer);
  }

  LOG_DBG(TAG, "Rendered BCE page %lu/%lu", static_cast<unsigned long>(currentPage + 1),
          static_cast<unsigned long>(pageCount));
}

bool BcePageBookReaderActivity::pageTurn(const bool isForward) {
  if (!container) return false;
  const uint32_t pageCount = container->meta().chunkCount;
  if (isForward) {
    if (currentPage < pageCount) {
      currentPage++;
      return true;
    }
  } else {
    if (currentPage > 0) {
      currentPage--;
      return true;
    }
  }
  return false;
}

bool BcePageBookReaderActivity::skipPages(const int amount) {
  if (!container) return false;
  const int pageCount = static_cast<int>(container->meta().chunkCount);
  int newPage = static_cast<int>(currentPage) + amount;
  if (newPage < 0) newPage = 0;
  if (newPage > pageCount) newPage = pageCount;
  if (newPage != static_cast<int>(currentPage)) {
    currentPage = static_cast<uint32_t>(newPage);
    return true;
  }
  return false;
}

bool BcePageBookReaderActivity::isAtEndOfBook() const {
  return container && currentPage >= container->meta().chunkCount;
}

void BcePageBookReaderActivity::onReturnFromEndOfBook() {
  if (container && container->meta().chunkCount > 0) {
    currentPage = container->meta().chunkCount - 1;
  } else {
    currentPage = 0;
  }
}

void BcePageBookReaderActivity::saveProgress() const {
  if (!container || cachePath.empty()) return;
  uint8_t data[4];
  memcpy(data, &currentPage, sizeof(data));

  const uint32_t pageCount = container->meta().chunkCount;
  uint16_t percentBp = 0;
  if (pageCount > 0) {
    const uint32_t clamped = std::min<uint32_t>(currentPage + 1, pageCount);
    percentBp = static_cast<uint16_t>((static_cast<uint64_t>(clamped) * 10000ULL) / pageCount);
  }

  if (!ProgressFile::writeAtomic(cachePath, data, sizeof(data), percentBp)) {
    LOG_ERR(TAG, "Failed to save BCE progress: page %lu", static_cast<unsigned long>(currentPage));
    return;
  }
#if FREEINK_CAP_BLE_TRANSFER
  BLE_LINK.notePositionChanged();
#endif
}

void BcePageBookReaderActivity::loadProgress() {
  if (!container || cachePath.empty()) return;
  HalFile f;
  if (Storage.openFileForRead(TAG, cachePath + "/progress.bin", f)) {
    uint8_t data[4];
    if (f.read(data, sizeof(data)) == sizeof(data)) {
      uint32_t savedPage = 0;
      memcpy(&savedPage, data, sizeof(savedPage));
      const uint32_t pageCount = container->meta().chunkCount;
      currentPage = (pageCount > 0 && savedPage >= pageCount) ? (pageCount - 1) : savedPage;
      LOG_DBG(TAG, "Loaded BCE progress: page %lu/%lu", static_cast<unsigned long>(currentPage + 1),
              static_cast<unsigned long>(pageCount));
    }
  }
}

ScreenshotInfo BcePageBookReaderActivity::getScreenshotInfo() const {
  ScreenshotInfo info;
  info.readerType = ScreenshotInfo::ReaderType::Xtc;
  const std::string t = getBookTitle();
  snprintf(info.title, sizeof(info.title), "%s", t.c_str());
  if (container) {
    const uint32_t pageCount = container->meta().chunkCount;
    info.totalPages = static_cast<int>(pageCount);
    const uint32_t clampedPage = (pageCount > 0 && currentPage >= pageCount) ? (pageCount - 1) : currentPage;
    info.progressPercent = pageCount > 0 ? static_cast<int>(((clampedPage + 1) * 100ULL) / pageCount) : 0;
    info.currentPage = static_cast<int>(clampedPage) + 1;
  } else {
    info.currentPage = static_cast<int>(currentPage) + 1;
  }
  return info;
}
