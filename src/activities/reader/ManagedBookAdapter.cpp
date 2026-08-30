#include "ManagedBookAdapter.h"

#include <ArduinoJson.h>
#include <FsHelpers.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Txt.h>

#include <array>
#include <cstring>
#include <string>
#include <string_view>

namespace {
constexpr size_t COPY_BUFFER_SIZE = 128;
constexpr size_t IDENTITY_COMPARE_BUFFER_SIZE = 64;
// These limits keep ArduinoJson's heap document bounded while allowing
// generous metadata and a 128-entry table of short chapter IDs.
constexpr uint64_t MAX_MANAGED_BOOK_JSON_BYTES = 8 * 1024;
constexpr uint64_t MAX_MANAGED_TOC_JSON_BYTES = 16 * 1024;
constexpr size_t MAX_MANAGED_BOOK_CHAPTERS = 128;
constexpr char CACHE_MARKER_PREFIX[] = "managed-v2\n";
constexpr std::string_view MANAGED_BOOK_ROOT = "/managed-books/";
constexpr std::string_view MANIFEST_SUFFIX = "/book.json";

bool isSafeId(const std::string_view value) {
  if (value.empty() || value.size() > 96) return false;
  for (size_t i = 0; i < value.size(); i++) {
    const unsigned char c = static_cast<unsigned char>(value[i]);
    const bool alphaNumeric = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    if (!alphaNumeric && c != '-' && c != '_') return false;
  }
  return true;
}

std::string childPath(const std::string& rootPath, const char* child) {
  return rootPath == "/" ? std::string("/") + child : rootPath + "/" + child;
}

bool compareLiteral(HalFile& file, const std::string_view literal) {
  for (const unsigned char expected : literal) {
    if (file.read() != expected) return false;
  }
  return true;
}

// The marker stores the canonical path and the complete book.json byte stream.
// The path hash only selects a directory; it is never trusted as identity.
bool cacheMatchesManifest(const std::string& manifestPath, const std::string& markerPath) {
  HalFile manifest;
  HalFile marker;
  if (!Storage.openFileForRead("MBK", manifestPath, manifest) || !Storage.openFileForRead("MBK", markerPath, marker)) {
    return false;
  }

  const uint64_t manifestSize = manifest.fileSize64();
  const uint64_t markerSize = marker.fileSize64();
  const uint64_t headerSize = (sizeof(CACHE_MARKER_PREFIX) - 1) + manifestPath.size() + 1;
  if (manifestSize > MAX_MANAGED_BOOK_JSON_BYTES || markerSize < headerSize ||
      markerSize - headerSize != manifestSize) {
    return false;
  }

  if (!compareLiteral(marker, CACHE_MARKER_PREFIX) || !compareLiteral(marker, manifestPath) || marker.read() != '\n') {
    return false;
  }

  std::array<uint8_t, IDENTITY_COMPARE_BUFFER_SIZE> manifestBuffer{};
  std::array<uint8_t, IDENTITY_COMPARE_BUFFER_SIZE> markerBuffer{};
  while (true) {
    const int manifestCount = manifest.read(manifestBuffer.data(), manifestBuffer.size());
    const int markerCount = marker.read(markerBuffer.data(), markerBuffer.size());
    if (manifestCount < 0 || markerCount < 0 || manifestCount != markerCount) return false;
    if (manifestCount == 0) return true;
    if (memcmp(manifestBuffer.data(), markerBuffer.data(), static_cast<size_t>(manifestCount)) != 0) return false;
  }
}

bool writeManifestIdentity(const std::string& manifestPath, const std::string& markerPath) {
  HalFile manifest;
  if (!Storage.openFileForRead("MBK", manifestPath, manifest)) return false;
  if (manifest.fileSize64() > MAX_MANAGED_BOOK_JSON_BYTES) return false;

  HalFile marker;
  if (!Storage.openFileForWrite("MBK", markerPath, marker)) return false;
  if (marker.write(CACHE_MARKER_PREFIX, sizeof(CACHE_MARKER_PREFIX) - 1) != sizeof(CACHE_MARKER_PREFIX) - 1 ||
      marker.write(manifestPath.data(), manifestPath.size()) != manifestPath.size() || marker.write('\n') != 1) {
    return false;
  }

  std::array<uint8_t, IDENTITY_COMPARE_BUFFER_SIZE> buffer{};
  while (true) {
    const int count = manifest.read(buffer.data(), buffer.size());
    if (count < 0) return false;
    if (count == 0) break;
    if (marker.write(buffer.data(), static_cast<size_t>(count)) != static_cast<size_t>(count)) return false;
  }
  marker.flush();
  return true;
}

bool removeIfPresent(const std::string& path) { return !Storage.exists(path.c_str()) || Storage.remove(path.c_str()); }

bool invalidateReaderCache(const std::string& manifestPath) {
  const std::string contentPath = ManagedBookAdapter::contentPathForManifest(manifestPath);
  if (contentPath.empty()) return false;

  // Constructing Txt here is intentional: it is the single owner of the
  // native TXT cache naming rule, including the upstream std::hash key.
  const Txt txt(contentPath, "/.crosspoint");
  const std::string cachePath = txt.getCachePath();
  return removeIfPresent(cachePath + "/index.bin") && removeIfPresent(cachePath + "/progress.bin");
}

bool copyChapter(const std::string& chapterPath, HalFile& output) {
  HalFile input;
  if (!Storage.openFileForRead("MBK", chapterPath, input)) {
    LOG_ERR("MBK", "Missing chapter: %s", chapterPath.c_str());
    return false;
  }

  std::array<uint8_t, COPY_BUFFER_SIZE> buffer{};
  while (true) {
    const int count = input.read(buffer.data(), buffer.size());
    if (count < 0) {
      LOG_ERR("MBK", "Failed reading chapter: %s", chapterPath.c_str());
      return false;
    }
    if (count == 0) break;
    if (output.write(buffer.data(), static_cast<size_t>(count)) != static_cast<size_t>(count)) {
      LOG_ERR("MBK", "Failed writing derived content");
      return false;
    }
  }
  static constexpr char separator[] = "\n\n";
  return output.write(separator, sizeof(separator) - 1) == sizeof(separator) - 1;
}

bool replaceCache(const std::string& temporaryPath, const std::string& contentPath, const std::string& backupPath) {
  const bool hadContent = Storage.exists(contentPath.c_str());
  if (Storage.exists(backupPath.c_str())) Storage.remove(backupPath.c_str());
  if (hadContent && !Storage.rename(contentPath.c_str(), backupPath.c_str())) {
    LOG_ERR("MBK", "Failed to stage old derived cache");
    Storage.remove(temporaryPath.c_str());
    return false;
  }
  if (!Storage.rename(temporaryPath.c_str(), contentPath.c_str())) {
    LOG_ERR("MBK", "Failed to publish derived cache");
    if (hadContent) Storage.rename(backupPath.c_str(), contentPath.c_str());
    Storage.remove(temporaryPath.c_str());
    return false;
  }
  if (hadContent) Storage.remove(backupPath.c_str());
  return true;
}

}  // namespace

bool ManagedBookAdapter::isManagedManifestPath(const std::string_view manifestPath) {
  if (manifestPath.size() <= MANAGED_BOOK_ROOT.size() + MANIFEST_SUFFIX.size()) return false;
  if (manifestPath.substr(0, MANAGED_BOOK_ROOT.size()) != MANAGED_BOOK_ROOT ||
      manifestPath.substr(manifestPath.size() - MANIFEST_SUFFIX.size()) != MANIFEST_SUFFIX) {
    return false;
  }

  const size_t idStart = MANAGED_BOOK_ROOT.size();
  const size_t idLength = manifestPath.size() - idStart - MANIFEST_SUFFIX.size();
  const std::string_view id = manifestPath.substr(idStart, idLength);
  return id.find('/') == std::string_view::npos && isSafeId(id);
}

std::string ManagedBookAdapter::manifestPathForDirectory(const std::string_view directoryPath) {
  std::string_view normalized = directoryPath;
  if (!normalized.empty() && normalized.back() == '/') normalized.remove_suffix(1);
  if (normalized.size() <= MANAGED_BOOK_ROOT.size() ||
      normalized.substr(0, MANAGED_BOOK_ROOT.size()) != MANAGED_BOOK_ROOT) {
    return {};
  }

  const std::string_view id = normalized.substr(MANAGED_BOOK_ROOT.size());
  if (id.empty() || id.find('/') != std::string_view::npos || !isSafeId(id)) return {};
  return std::string(MANAGED_BOOK_ROOT) + std::string(id) + std::string(MANIFEST_SUFFIX);
}

std::string ManagedBookAdapter::cacheRootForManifest(const std::string_view manifestPath) {
  if (!isManagedManifestPath(manifestPath)) return {};
  return "/.crosspoint/managed_v1_" + std::to_string(FsHelpers::stablePathHash(manifestPath));
}

std::string ManagedBookAdapter::contentPathForManifest(const std::string_view manifestPath) {
  const std::string cacheRoot = cacheRootForManifest(manifestPath);
  return cacheRoot.empty() ? std::string{} : cacheRoot + "/content.txt";
}

std::string ManagedBookAdapter::markerPathForManifest(const std::string_view manifestPath) {
  const std::string cacheRoot = cacheRootForManifest(manifestPath);
  return cacheRoot.empty() ? std::string{} : cacheRoot + "/revision";
}

bool ManagedBookAdapter::clearDerivedCache(const std::string_view manifestPath) {
  const std::string cacheRoot = cacheRootForManifest(manifestPath);
  const std::string contentPath = contentPathForManifest(manifestPath);
  if (cacheRoot.empty() || contentPath.empty()) return false;

  const Txt txt(contentPath, "/.crosspoint");
  bool success = txt.clearCache();
  if (Storage.exists(cacheRoot.c_str()) && !Storage.removeDir(cacheRoot.c_str())) success = false;
  return success;
}

bool ManagedBookAdapter::readMetadata(const std::string& manifestPath, ManagedBookDescriptor& descriptor) {
  descriptor = {};
  if (!isManagedManifestPath(manifestPath)) {
    LOG_ERR("MBK", "Managed Book manifest has a non-canonical path: %s", manifestPath.c_str());
    return false;
  }

  HalFile manifestFile;
  if (!Storage.openFileForRead("MBK", manifestPath, manifestFile)) return false;
  const uint64_t manifestSize = manifestFile.fileSize64();
  if (manifestSize == 0 || manifestSize > MAX_MANAGED_BOOK_JSON_BYTES) {
    LOG_ERR("MBK", "book.json exceeds the %llu-byte safety limit",
            static_cast<unsigned long long>(MAX_MANAGED_BOOK_JSON_BYTES));
    return false;
  }

  JsonDocument metadata;
  const DeserializationError metadataError = deserializeJson(metadata, manifestFile);
  if (metadataError) {
    LOG_ERR("MBK", "Invalid book.json: %s", metadataError.c_str());
    return false;
  }

  const char* bookId = metadata["id"] | "";
  const char* title = metadata["title"] | "";
  const char* author = metadata["author"] | "";
  const long revision = metadata["revision"] | -1L;
  const long schemaVersion = metadata["schemaVersion"] | static_cast<long>(MANAGED_BOOK_SCHEMA_VERSION);
  if (!isSafeId(bookId) || title[0] == '\0' || revision < 0 || schemaVersion != MANAGED_BOOK_SCHEMA_VERSION) {
    LOG_ERR("MBK", "book.json is missing valid schema, id, title, or revision");
    return false;
  }

  descriptor.id = bookId;
  descriptor.title = title;
  descriptor.author = author;
  descriptor.revision = revision;
  descriptor.schemaVersion = static_cast<uint16_t>(schemaVersion);
  return true;
}

bool ManagedBookAdapter::materialize(const std::string& manifestPath, ManagedBookSource& source) {
  source = {};
  const size_t slash = manifestPath.find_last_of('/');
  if (slash == std::string::npos) {
    LOG_ERR("MBK", "Managed Book manifest must have a parent directory");
    return false;
  }
  const std::string rootPath = slash == 0 ? "/" : manifestPath.substr(0, slash);
  const std::string tocPath = childPath(rootPath, "toc.json");

  ManagedBookDescriptor descriptor;
  if (!readMetadata(manifestPath, descriptor)) return false;

  HalFile tocFile;
  if (!Storage.openFileForRead("MBK", tocPath, tocFile)) {
    LOG_ERR("MBK", "Missing toc.json: %s", tocPath.c_str());
    return false;
  }
  const uint64_t tocSize = tocFile.fileSize64();
  if (tocSize == 0 || tocSize > MAX_MANAGED_TOC_JSON_BYTES) {
    LOG_ERR("MBK", "toc.json exceeds the %llu-byte safety limit",
            static_cast<unsigned long long>(MAX_MANAGED_TOC_JSON_BYTES));
    return false;
  }
  JsonDocument toc;
  const DeserializationError tocError = deserializeJson(toc, tocFile);
  if (tocError) {
    LOG_ERR("MBK", "Invalid toc.json: %s", tocError.c_str());
    return false;
  }

  const char* tocBookId = toc["bookId"] | "";
  const long tocRevision = toc["revision"] | -1L;
  const long tocSchemaVersion = toc["schemaVersion"] | static_cast<long>(MANAGED_BOOK_SCHEMA_VERSION);
  JsonArrayConst chapters = toc["chapters"].as<JsonArrayConst>();
  if (descriptor.id != tocBookId || tocRevision != descriptor.revision ||
      tocSchemaVersion != descriptor.schemaVersion || chapters.isNull() || chapters.size() == 0 ||
      chapters.size() > MAX_MANAGED_BOOK_CHAPTERS) {
    LOG_ERR("MBK", "book.json and toc.json do not describe the same committed revision");
    return false;
  }

  const std::string cacheRoot = ManagedBookAdapter::cacheRootForManifest(manifestPath);
  const std::string contentPath = ManagedBookAdapter::contentPathForManifest(manifestPath);
  const std::string markerPath = ManagedBookAdapter::markerPathForManifest(manifestPath);
  if (Storage.exists(contentPath.c_str()) && cacheMatchesManifest(manifestPath, markerPath)) {
    source = {contentPath, descriptor.title, descriptor.author};
    LOG_DBG("MBK", "Using Managed Book cache for revision %ld", descriptor.revision);
    return true;
  }

  if (!Storage.ensureDirectoryExists("/.crosspoint") || !Storage.ensureDirectoryExists(cacheRoot.c_str())) {
    LOG_ERR("MBK", "Failed to create Managed Book cache directory");
    return false;
  }
  const std::string temporaryPath = cacheRoot + "/content.tmp";
  const std::string backupPath = cacheRoot + "/content.bak";
  if (Storage.exists(temporaryPath.c_str())) Storage.remove(temporaryPath.c_str());
  HalFile output;
  if (!Storage.openFileForWrite("MBK", temporaryPath, output)) {
    LOG_ERR("MBK", "Failed to create derived content cache");
    return false;
  }

  size_t chapterCount = 0;
  for (JsonObjectConst chapter : chapters) {
    const char* chapterId = chapter["id"] | "";
    if (!isSafeId(chapterId)) {
      LOG_ERR("MBK", "toc.json contains an invalid chapter id");
      output.close();
      Storage.remove(temporaryPath.c_str());
      return false;
    }
    const std::string chapterPath = childPath(rootPath, "chapters") + "/" + chapterId + ".txt";
    if (!copyChapter(chapterPath, output)) {
      output.close();
      Storage.remove(temporaryPath.c_str());
      return false;
    }
    chapterCount++;
  }
  output.flush();
  output.close();

  if (!replaceCache(temporaryPath, contentPath, backupPath)) return false;

  if (!invalidateReaderCache(manifestPath)) {
    LOG_ERR("MBK", "Failed to invalidate TXT reader cache");
    return false;
  }
  if (!writeManifestIdentity(manifestPath, markerPath)) {
    LOG_ERR("MBK", "Failed to record Managed Book identity");
    return false;
  }
  source = {contentPath, descriptor.title, descriptor.author};
  LOG_DBG("MBK", "Materialized revision %ld with %zu chapters", descriptor.revision, chapterCount);
  return true;
}
