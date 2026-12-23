#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "absl/container/flat_hash_map.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "raw/storage.h"

namespace poorberg::storage {

// The compacted copy of `path` is written to `path + K_COMPACTION_SUFFIX` before being renamed.
constexpr absl::string_view K_COMPACTION_SUFFIX = ".compact";

// This class only needs to know a blob length, it does not need to deserialize them.
// We introduce this abstraction to break dependency with higher layers.
class BlobLen {
 public:
  virtual ~BlobLen() = default;
  virtual absl::StatusOr<size_t> Len(uint32_t tree_id, char* blob) = 0;
};

// Removes unused space by peforming a tracing garbage collection for space in the file which
// is not referenced by any IdTree.
// For simplicity, the compaction will be done on a brand new file which will be atomically
// renamed once done.
// Note: even if the goal is to reduce the file size, some blobs like `MemoryIdTreeTable` will
// still have some slack because they cannot be resized without rewriting the whole file.
//
// Tree ids, names and blob ids are preserved, including the ids without a blob.
// Blobs referenced several times are copied once.
class Compaction {
 public:
  // Opens the file to compact, which keeps it locked until `Run` succeeds or this object is
  // destroyed. `len` must outlive the returned object.
  static absl::StatusOr<Compaction> Create(BlobLen* len, absl::string_view path);

  // If an error is returned then the file to be compacted is untouched and
  // the temp copy is removed.
  // On success the file is closed: returns FAILED_PRECONDITION if called again.
  // Returns the errors of `BlobLen`, DATA_LOSS if a blob does not fit in the file.
  absl::Status Run();

 private:
  // Maps blob offsets in `source_` to their offset in the compacted file.
  using MovedBlobs = absl::flat_hash_map<uint32_t, uint32_t>;

  Compaction(BlobLen* len, std::string path, RawStorage source)
      : len_(len), path_(std::move(path)), source_(std::move(source)) {}

  // Writes the compacted file at `dest_path`.
  absl::Status WriteCompacted(const std::string& dest_path);
  // Copies the table, the trees and their blobs, both files must be scoped.
  absl::Status Copy(RawStorage& dest);
  // Writes the compacted tree, it still points to the blobs of `source_`.
  absl::Status CopyTree(uint32_t tree_id, RawStorage& dest);
  // Copies the blobs of a tree written by `CopyTree` and points the tree to them.
  absl::Status MoveBlobs(uint32_t tree_id, RawStorage& dest, MovedBlobs& moved);
  // Returns the offset in `dest` of the blob at `offset` in `source_`.
  absl::StatusOr<uint32_t> MoveBlob(uint32_t tree_id, uint32_t offset, RawStorage& dest,
                                    MovedBlobs& moved);

  BlobLen* const len_;
  const std::string path_;
  RawStorage source_;
  bool done_ = false;
};

}  // namespace poorberg::storage
