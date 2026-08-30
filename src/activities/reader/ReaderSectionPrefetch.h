#pragma once

#include <Epub/ReaderRenderSpec.h>

#include <memory>

class Epub;
class GfxRenderer;
class Section;

// Owns the optional next-section build so EpubReaderActivity only decides when
// an idle window is available and how to navigate. The section and its render
// spec remain paired until adoption, which prevents a setting change from
// reusing a page built for a different layout.
class ReaderSectionPrefetch {
 public:
  ReaderSectionPrefetch() = default;
  ~ReaderSectionPrefetch();

  ReaderSectionPrefetch(const ReaderSectionPrefetch&) = delete;
  ReaderSectionPrefetch& operator=(const ReaderSectionPrefetch&) = delete;

  void clear();

  // Starts or advances a single next-section build when the current section is
  // within the prefetch margin and the conservative heap gates pass. The caller
  // must hold the reader RenderLock while invoking this method.
  bool tryPrefetch(const std::shared_ptr<Epub>& epub, int targetSpineIndex, int currentPage, int currentPageCount,
                   const ReaderRenderSpec& renderSpec, GfxRenderer& renderer);

  // Takes ownership only when both the target spine and render spec still
  // match. A mismatch clears the stale work and returns nullptr.
  std::unique_ptr<Section> take(int spineIndex, const ReaderRenderSpec& renderSpec);

 private:
  std::unique_ptr<Section> section;
  ReaderRenderSpec renderSpec;
  int spineIndex = -1;
  bool fontPrewarmed = false;
};
