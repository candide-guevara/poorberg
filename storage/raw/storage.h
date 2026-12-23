#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "raw/idtree.h"
#include "raw/idtree_table.h"
#include "raw/mmap_file.h"

namespace poorberg::storage {

// A file of blobs indexed by IdTrees.
// The `MemoryIdTreeTable` is always the first blob of the file (right after `MmapFileHeader`).
//
// All the methods (but `Create` and `Close`) must be called while holding a scope:
// `ReadScope` for const methods, `WriteScope` for the others.
// The object is movable as long as no scope is alive.
//
// IdTrees are accessed through the `IdTreeReader` returned by `GetByName`, which must only be used
// with the object that returned it. Readers are invalidated by moving this object and by
// `UnsafeRawStorage::CreateIdTrees` / `DeleteIdTrees` (they rewrite the table holding the trees
// metadata).
class RawStorage {
 public:
  RawStorage(RawStorage&& other) noexcept;
  RawStorage(const RawStorage&) = delete;
  RawStorage& operator=(const RawStorage&) = delete;
  RawStorage& operator=(RawStorage&&) = delete;
  ~RawStorage();

  // Opens or creates the file at `path`, see `Open`.
  // A brand new file has no IdTree until `UnsafeRawStorage::CreateIdTrees` is called.
  static absl::StatusOr<RawStorage> Create(absl::string_view path);
  // Returns FAILED_PRECONDITION if already closed.
  absl::Status Close();

  // Higher layers with the knowledge of the lifetime of read blobs
  // should synchronize access.
  MmapHandle::Scope ReadScope() { return handle_.ReadScope(); }
  MmapHandle::Scope WriteScope(bool end_scope_flush) { return handle_.WriteScope(end_scope_flush); }

  // Returns NOT_FOUND if there is no IdTree named `name`.
  absl::StatusOr<IdTreeReader> GetByName(absl::string_view name) const;

  // Up to the higher layers to understand the size of the blob starting at the returned address.
  // Returns nullptr if the id does not exist or has no blob.
  // Note: we do not use a `StatusOr` to keep the hot read path fast.
  char* ReadBlob(const IdTreeReader& tree, uint32_t id) const;

  // Ids without a blob are passed with a nullptr.
  using Scanner =
      absl::FunctionRef<bool(std::span<const uint32_t> id, std::span<char* const> blob)>;
  // Scan the idtree in ascending order and call `scanner` with chunks.
  // If `scanner` returns false then stop the scan.
  void Scan(const IdTreeReader& tree, Scanner scanner) const;

  // Writes `buf` in `handle_` (no alignment, see `MmapHandle::SafeWrite`).
  // Adds the offset where `buf` got written to `tree`.
  // Returns the blob id stored in the IdTree.
  // Returns INVALID_ARGUMENT if `len` is zero.
  // If an error is returned the space written for `buf` is cleared.
  absl::StatusOr<uint32_t> InsertBlob(const IdTreeReader& tree, const char* buf, size_t len);
  // Adds `key` to `tree` without a blob, use `UnsafeRawStorage::UpdateBlob` to set it later.
  // Idempotent: does nothing if `key` was already added, its blob (if any) is left untouched.
  // See `IdTree::AddWithKey` for the new keys accepted.
  absl::Status AllocateKey(const IdTreeReader& tree, uint32_t key);
  // Same but adds the next available key and returns it, so each call allocates a new one.
  // See `IdTree::Add` for the errors.
  absl::StatusOr<uint32_t> AllocateKey(const IdTreeReader& tree);

 protected:
  // Copies the trees and their blobs to a new file.
  friend class Compaction;

  static constexpr size_t kTreeTableOffset = sizeof(MmapFileHeader);

  // Adapts `MmapHandle` to the interface needed by `IdTree`.
  class TreeStorage final : public IdTreeStorage {
   public:
    explicit TreeStorage(MmapHandle* handle) : handle_(handle) {}
    absl::StatusOr<char*> Read(size_t at, size_t len) const override;
    char* Base() const override { return handle_->OffsetToAddr(0); }
    absl::StatusOr<uint32_t> Write(const char* buf, size_t len, size_t align) override;

   private:
    MmapHandle* const handle_;
  };

  explicit RawStorage(MmapHandle handle);

  // Clears the blob of a write that could not be added to its tree.
  void ClearFailedWrite(uint32_t offset, size_t len);

  // Panics if the tree does not exist or if its overflow page was not allocated
  // (an invariant enforced by `CreateIdTrees`).
  absl::StatusOr<IdTreeReader> Reader(uint32_t tree_id) const;
  // Reads the `MemoryIdTreeTable` blob, returns nullopt if the file has none yet.
  static absl::StatusOr<std::optional<IdTreeTable>> ReadTreeTable(const MmapHandle& handle);

  MmapHandle handle_;
  // Mutable since they are views over `handle_`: writes through them are guarded by its scopes.
  // Empty if the file has no `MemoryIdTreeTable` yet.
  mutable std::optional<IdTreeTable> tree_table_;
  mutable TreeStorage tree_storage_;
};

// The extended set of operations on `RawStorage` which are unsafe as they invalidate pointers.
// It only groups the unsafe methods for readability: it must not add data members nor override
// methods, so any `RawStorage` can be viewed as one with `From`.
class UnsafeRawStorage : public RawStorage {
 public:
  static UnsafeRawStorage& From(RawStorage& storage) {
    return static_cast<UnsafeRawStorage&>(storage);
  }

  // Allocates `IdTreeMetadata.ovrflw_ptr` before writing the table so that every tree in the table
  // has one.
  // If `new_file` is set, allocates the space needed for the `MemoryIdTreeTable` with
  // some extra space to add tables later if needed.
  // Return FAILED_PRECONDITION if there is not enough space to add all the tables
  // because the first blob is too small.
  // Return FAILED_PRECONDITION if `new_file` does not match whether the file has a
  // `MemoryIdTreeTable`.
  // Same errors as `InitIdTreeTable` (new file) or `IdTreeTable::AddTable` otherwise,
  // and the errors of the overflow pages allocation. On errors the table is unchanged, except for
  // a new file which may be left with an empty table (it must be the first blob).
  absl::Status CreateIdTrees(const std::vector<std::string>& names, bool new_file);
  // Only removes the trees from the table: their nodes are left for `Compaction`.
  // Returns NOT_FOUND if any of the trees does not exist, the table is unchanged in that case.
  absl::Status DeleteIdTrees(const std::vector<std::string>& names);

  // Replaces the blob of `key` by `buf`, then clears the `old_len` bytes of the old blob.
  // If `key` has no blob (see `AllocateKey`) there is nothing to clear and `old_len` is ignored.
  // The steps are ordered so that an interruption never leaves `key` pointing to a cleared blob:
  // write the new blob, point `key` to it, then clear the old one.
  // Returns NOT_FOUND if `key` does not exist, INVALID_ARGUMENT if `len` is zero.
  // If an error is returned the tree is unchanged and the space written for `buf` is cleared.
  // Failing to clear the old blob only leaks its space until the next compaction, it is not an
  // error.
  absl::Status UpdateBlob(const IdTreeReader& tree, uint32_t key, const char* buf, size_t len,
                          size_t old_len);

 private:
  // Replaces the `MemoryIdTreeTable` blob in place and reads it back.
  absl::Status WriteTreeTable(const std::vector<char>& blob);
};
static_assert(sizeof(UnsafeRawStorage) == sizeof(RawStorage),
              "UnsafeRawStorage must not add data members");

}  // namespace poorberg::storage
