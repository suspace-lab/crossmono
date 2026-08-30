#pragma once

#include <cstdint>
#include <string>

// Source manifests may omit this field because the original Managed Book
// contract predates versioning; omitted values are treated as v1. Derived
// cache artifacts always encode the version and are never reused across it.
inline constexpr uint16_t MANAGED_BOOK_SCHEMA_VERSION = 1;

struct ManagedBookDescriptor {
  std::string id;
  std::string title;
  std::string author;
  long revision = -1;
  uint16_t schemaVersion = MANAGED_BOOK_SCHEMA_VERSION;
};

// Stable source contract shared by the manifest adapter and the native TXT
// reader. The browser only needs the descriptor; the factory receives this
// materialized source and does not know the manifest layout.
struct ManagedBookSource {
  std::string contentPath;
  std::string title;
  std::string author;
};

namespace ManagedBookAdapter {

// Reads and validates the small book.json metadata object without touching
// chapters. Used by library UIs that need a title before a book is opened.
bool readMetadata(const std::string& manifestPath, ManagedBookDescriptor& descriptor);

// Validates a Managed Book's book.json and toc.json, then materializes the
// chapter sequence as a rebuildable TXT cache consumed by CrossPoint's native
// TXT reader. Chapter bodies are streamed, never retained as a whole book in
// RAM. The cache is reused while the book revision is unchanged.
bool materialize(const std::string& manifestPath, ManagedBookSource& source);

}  // namespace ManagedBookAdapter
