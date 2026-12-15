#pragma once

namespace poorberg::storage {

// This class only needs to know a blob length, it does not need to deserialize them.
// We introduce this abstraction to break dependency with higher layers.
class BlobLen {
 public:
  virtual absl::StatusOr<size_t> Len(uint32_t tree_id, char* blob) = 0;
};

// Removes unused space by peforming a tracing garbage collection for space in the file which
// is not referenced by any IdTree.
// For simplicity, the compaction will be done on a brand new file which will be atomically
// renamed once done.
// Note: even if the goal is to reduce the file size, some blobs like `MemoryIdTreeTable` will
// still have some slack because they cannot be resized without rewriting the whole file.
class Compaction {
 public:
  static absl::StatusOr<Compaction> Create(BlobLen* len, absl::string_view path);
  
  // If an error is returned then the file to be compacted is untouched and
  // the temp copy is removed.
  absl::Status Run();
 private:
  BlobLen* const len_;
  const UnsafeRawStorage source_;
  UnsafeRawStorage dest_;
};

}

