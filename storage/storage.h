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
#include "idtree.h"
#include "idtree_table.h"
#include "mmap_file.h"

namespace poorberg::storage {

// A file of blobs indexed by IdTrees.
// The `MemoryIdTreeTable` is always the first blob of the file (right after `MmapFileHeader`).
//
// All the methods (but `Create` and `Close`) must be called while holding a scope:
// `ReadScope` for const methods, `WriteScope` for the others.
// The object is movable as long as no scope is alive.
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
  absl::StatusOr<uint32_t> GetByName(absl::string_view name) const;

  // Up to the higher layers to understand the size of the blob starting at the returned address.
  // Returns NOT_FOUND if the tree or the id do not exist (or the id was removed).
  absl::StatusOr<char*> ReadBlob(uint32_t tree_id, uint32_t id) const;

  // Removed ids are passed with a nullptr blob.
  using Scanner = absl::FunctionRef<bool(std::span<const uint32_t> id, std::span<char* const> blob)>;
  // Scan the idtree in ascending order and call `scanner` with chunks.
  // If `scanner` returns false then stop the scan.
  // Panics if the tree does not exist.
  void Scan(uint32_t tree_id, Scanner scanner) const;

  // Writes `buf` in `handle_` (no alignment, see `MmapHandle::SafeWrite`).
  // Adds the offset where `buf` got written to `tree`.
  // Returns the blob id stored in the IdTree.
  // Returns INVALID_ARGUMENT if `len` is zero, NOT_FOUND if the tree does not exist.
  // If an error is returned the space written for `buf` is cleared.
  absl::StatusOr<uint32_t> WriteBlob(uint32_t tree_id, const char* buf, size_t len);

 protected:
  // Copies the trees and their blobs to a new file.
  friend class Compaction;

  static constexpr size_t kTreeTableOffset = sizeof(MmapFileHeader);

  // Adapts `MmapHandle` to the interface needed by `IdTree`.
  class TreeStorage final : public IdTreeStorage {
   public:
    explicit TreeStorage(MmapHandle* handle) : handle_(handle) {}
    absl::StatusOr<char*> Read(size_t at, size_t len) const override;
    absl::StatusOr<uint32_t> Write(const char* buf, size_t len, size_t align) override;

   private:
    MmapHandle* const handle_;
  };

  RawStorage(MmapHandle handle, std::optional<IdTreeTable> tree_table);

  // Returns NOT_FOUND if the tree does not exist,
  // FAILED_PRECONDITION if its overflow page was not allocated.
  absl::StatusOr<IdTree> Tree(uint32_t tree_id) const;
  // Reads the `MemoryIdTreeTable` blob, returns nullopt if the file has none yet.
  static absl::StatusOr<std::optional<IdTreeTable>> ReadTreeTable(const MmapHandle& handle);

  MmapHandle handle_;
  // Mutable since they are views over `handle_`: writes through them are guarded by its scopes.
  // Empty if the file has no `MemoryIdTreeTable` yet.
  mutable std::optional<IdTreeTable> tree_table_;
  mutable TreeStorage tree_storage_;
};

// The extended set of operations on `RawStorage` which are unsafe as they invalidate pointers.
// It only groups the unsafe methods for readability: it must not add data members nor override methods,
// so any `RawStorage` can be viewed as one with `From`.
class UnsafeRawStorage : public RawStorage {
 public:
  static UnsafeRawStorage& From(RawStorage& storage) { return static_cast<UnsafeRawStorage&>(storage); }

  // Make sure to allocate `IdTreeMetadata.ovrflw_ptr` so that tables are fully created.
  // If `new_file` is set, allocates the space needed for the `MemoryIdTreeTable` with
  // some extra space to add tables later if needed.
  // Return FAILED_PRECONDITION if there is not enough space to add all the tables
  // because the first blob is too small.
  // Return FAILED_PRECONDITION if `new_file` does not match whether the file has a `MemoryIdTreeTable`.
  // Same errors as `InitIdTreeTable` (new file) or `IdTreeTable::AddTable` otherwise,
  // the table is unchanged on these errors.
  // If allocating an overflow page fails the trees are added but unusable (FAILED_PRECONDITION)
  // until `CreateIdTrees` is called again (even with no names).
  absl::Status CreateIdTrees(const std::vector<std::string>& names, bool new_file);
  // Only removes the trees from the table: their nodes are left for `Compaction`.
  // Returns NOT_FOUND if any of the trees does not exist, the table is unchanged in that case.
  absl::Status DeleteIdTrees(const std::vector<uint32_t>& ids);

  // Returns NOT_FOUND if the tree does not exist.
  absl::StatusOr<IdTree> GetIdTree(uint32_t tree_id) const;

 private:
  // Replaces the `MemoryIdTreeTable` blob in place and reads it back.
  absl::Status WriteTreeTable(const std::vector<char>& blob);
  // Allocates the overflow pages of the trees which do not have one.
  absl::Status AllocateOverflowPages();
};
static_assert(sizeof(UnsafeRawStorage) == sizeof(RawStorage), "UnsafeRawStorage must not add data members");

}  // namespace poorberg::storage
