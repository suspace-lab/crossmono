#include "ReaderSectionPrefetch.h"

#include <Arduino.h>
#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <Memory.h>

#include <Epub.h>
#include <Epub/Page.h>
#include <Epub/Section.h>

namespace {
constexpr int PREFETCH_MARGIN = 2;
constexpr size_t MIN_FREE_HEAP = 96 * 1024;
constexpr size_t MIN_MAX_ALLOC = 48 * 1024;
}  // namespace

ReaderSectionPrefetch::~ReaderSectionPrefetch() { clear(); }

void ReaderSectionPrefetch::clear() {
  section.reset();
  renderSpec = {};
  spineIndex = -1;
  fontPrewarmed = false;
}

bool ReaderSectionPrefetch::tryPrefetch(const std::shared_ptr<Epub>& epub, const int targetSpineIndex,
                                        const int currentPage, const int currentPageCount,
                                        const ReaderRenderSpec& requestedSpec, GfxRenderer& renderer) {
  if (!epub) return false;
  if (targetSpineIndex < 0 || targetSpineIndex >= epub->getSpineItemsCount()) {
    clear();
    return false;
  }
  if (currentPageCount <= 0 || currentPage + PREFETCH_MARGIN < currentPageCount) {
    return false;
  }

  if (section && (spineIndex != targetSpineIndex || renderSpec != requestedSpec)) {
    clear();
  }
  if (ESP.getFreeHeap() < MIN_FREE_HEAP || ESP.getMaxAllocHeap() < MIN_MAX_ALLOC) {
    return false;
  }

  if (!section) {
    section = makeUniqueNoThrow<Section>(epub, targetSpineIndex, renderer);
    if (!section) {
      LOG_ERR("ERS", "OOM: next section prefetch");
      return false;
    }
    spineIndex = targetSpineIndex;
    renderSpec = requestedSpec;
    if (section->loadSectionFile(requestedSpec)) {
      LOG_DBG("ERS", "Preloaded next section cache: %d", targetSpineIndex);
    } else if (!section->startBuild(requestedSpec)) {
      LOG_ERR("ERS", "Failed to start next section prefetch: %d", targetSpineIndex);
      clear();
      return false;
    } else {
      LOG_DBG("ERS", "Prefetching next section: %d", targetSpineIndex);
    }
  }

  if (section->isBuilding() && section->pageCount == 0 && !section->buildSomeMore(1)) {
    LOG_ERR("ERS", "Failed next section prefetch: %d", targetSpineIndex);
    clear();
    return false;
  }

  if (!fontPrewarmed && section->pageCount > 0) {
    if (const auto page = section->loadPage(0)) {
      if (auto* fcm = renderer.getFontCacheManager()) {
        auto scope = fcm->createPrewarmScope();
        page->render(renderer, requestedSpec.fontId, 0, 0);
        scope.endScanAndPrewarm();
      }
      fontPrewarmed = true;
    }
  }
  return true;
}

std::unique_ptr<Section> ReaderSectionPrefetch::take(const int requestedSpineIndex,
                                                      const ReaderRenderSpec& requestedSpec) {
  if (!section) return nullptr;
  if (spineIndex != requestedSpineIndex || renderSpec != requestedSpec) {
    clear();
    return nullptr;
  }

  std::unique_ptr<Section> result = std::move(section);
  renderSpec = {};
  spineIndex = -1;
  fontPrewarmed = false;
  LOG_DBG("ERS", "Using prefetched section: %d", requestedSpineIndex);
  return result;
}
