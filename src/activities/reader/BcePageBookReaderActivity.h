#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "BceContainer.h"
#include "ReaderActivity.h"

class BcePageBookReaderActivity final : public ReaderActivity {
  std::unique_ptr<BceContainer> container;
  std::unique_ptr<uint8_t[]> pageBuffer;
  size_t pageBufferSize = 0;
  std::string cachePath;
  uint32_t currentPage = 0;

  enum class StatusBarOverlayPosition { Bottom, Top };

  void renderPage();
  void renderStatusBarOverlay(GfxRenderer& renderer, StatusBarOverlayPosition position) const;
  void saveProgress() const;
  void loadProgress();

  bool loadBook() override;
  std::string getBookTitle() const override;
  std::string getBookAuthor() const override { return container ? container->meta().author : ""; }
  std::string getBookThumbBmpPath() const override;
  void renderBook() override;
  void applyInitialOrientation() override;
  bool handleFormatInput() override;

 public:
  explicit BcePageBookReaderActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string bookPath)
      : ReaderActivity("BcePageBookReader", renderer, mappedInput, std::move(bookPath)) {}
  ~BcePageBookReaderActivity() override = default;

  void onExit() override;

  bool pageTurn(bool isForward) override;
  bool skipPages(int amount) override;
  bool isAtEndOfBook() const override;
  void onReturnFromEndOfBook() override;

  ScreenshotInfo getScreenshotInfo() const override;
};
