#include "ManagedBookAdapter.h"

#include <ArduinoJson.h>
#include <FsHelpers.h>
#include <HalStorage.h>
#include <Logging.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <string>

namespace {
constexpr size_t COPY_BUFFER_SIZE = 128;
constexpr char CACHE_MARKER_PREFIX[] = "managed-v1:";

bool isSafeId(const char* value) {
  if (!value) return false;
  const size_t length = strlen(value);
  if (length == 0 || length > 96) return false;
  for (size_t i = 0; i < length; i++) {
    const unsigned char c = static_cast<unsigned char>(value[i]);
    const bool alphaNumeric = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    if (!alphaNumeric && c != '-' && c != '_') return false;
  }
  return true;
}

std::string childPath(const std::string& rootPath, const char* child) {
  return rootPath == "/" ? std::string("/") + child : rootPath + "/" + child;
}

std::string cacheRootForManifest(const std::string& manifestPath) {
  return "/.crosspoint/managed_v1_" + std::to_string(FsHelpers::stablePathHash(manifestPath));
}

bool cacheMatchesRevision(const std::string& markerPath, const long revision) {
  char actual[64] = {};
  if (Storage.readFileToBuffer(markerPath.c_str(), actual, sizeof(actual)) == 0) return false;
  char expected[64] = {};
  snprintf(expected, sizeof(expected), "%s%ld", CACHE_MARKER_PREFIX, revision);
  return strcmp(actual, expected) == 0;
}

bool writeRevisionMarker(const std::string& markerPath, const long revision) {
  char marker[64] = {};
  const int length = snprintf(marker, sizeof(marker), "%s%ld", CACHE_MARKER_PREFIX, revision);
  if (length <= 0 || static_cast<size_t>(length) >= sizeof(marker)) return false;

  HalFile file;
  if (!Storage.openFileForWrite("MBK", markerPath, file)) return false;
  const bool written = file.write(marker, static_cast<size_t>(length)) == static_cast<size_t>(length);
  file.close();
  return written;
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
      input.close();
      return false;
    }
    if (count == 0) break;
    if (output.write(buffer.data(), static_cast<size_t>(count)) != static_cast<size_t>(count)) {
      LOG_ERR("MBK", "Failed writing derived content");
      input.close();
      return false;
    }
  }
  input.close();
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

bool ManagedBookAdapter::readMetadata(const std::string& manifestPath, ManagedBookDescriptor& descriptor) {
  descriptor = {};
  HalFile manifestFile;
  if (!Storage.openFileForRead("MBK", manifestPath, manifestFile)) return false;

  JsonDocument metadata;
  const DeserializationError metadataError = deserializeJson(metadata, manifestFile);
  manifestFile.close();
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
  JsonDocument toc;
  const DeserializationError tocError = deserializeJson(toc, tocFile);
  tocFile.close();
  if (tocError) {
    LOG_ERR("MBK", "Invalid toc.json: %s", tocError.c_str());
    return false;
  }

  const char* tocBookId = toc["bookId"] | "";
  const long tocRevision = toc["revision"] | -1L;
  const long tocSchemaVersion = toc["schemaVersion"] | static_cast<long>(MANAGED_BOOK_SCHEMA_VERSION);
  JsonArrayConst chapters = toc["chapters"].as<JsonArrayConst>();
  if (descriptor.id != tocBookId || tocRevision != descriptor.revision || tocSchemaVersion != descriptor.schemaVersion ||
      chapters.isNull() || chapters.size() == 0) {
    LOG_ERR("MBK", "book.json and toc.json do not describe the same committed revision");
    return false;
  }

  const std::string cacheRoot = cacheRootForManifest(manifestPath);
  const std::string contentPath = cacheRoot + "/content.txt";
  const std::string markerPath = cacheRoot + "/revision";
  if (Storage.exists(contentPath.c_str()) && cacheMatchesRevision(markerPath, descriptor.revision)) {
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

  // Txt's index cache validates file size but not content. A new Managed Book
  // revision can keep the same byte count while changing line breaks, so drop
  // only the rebuildable page index and preserve progress.bin.
  const std::string txtCacheRoot = "/.crosspoint/txt_v1_" + std::to_string(FsHelpers::stablePathHash(contentPath));
  Storage.remove((txtCacheRoot + "/index.bin").c_str());
  if (!writeRevisionMarker(markerPath, descriptor.revision)) {
    LOG_ERR("MBK", "Failed to record derived cache revision");
  }
  source = {contentPath, descriptor.title, descriptor.author};
  LOG_DBG("MBK", "Materialized revision %ld with %zu chapters", descriptor.revision, chapterCount);
  return true;
}
