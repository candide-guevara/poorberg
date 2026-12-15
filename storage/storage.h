#pragma once

namespace poorberg::storage {

class RawStorage {
 public:
  ~RawStorage();
  absl::StatusOr<RawStorage> Create(absl:string_view path);
  absl::Status Close();

  // Higher layers with the knowledge of the lifetime of read blobs
  // should synchronize access.
  MmapHandle::Scope ReadScope() { return ...; }
  MmapHandle::Scope WriteScope(bool end_scope_flush) { return ...; }
  
  absl::StatusOr<uint32_t> GetByName(absl::string_view name) const;

  // Up to the higher layers to understand the size of the blob starting at the returned address.
  absl::StatusOr<char*> ReadBlob(uint32_t tree_id, uint32_t id) const;

  using Scanner = bool (*)(std::span<uint32_t> id, std::span<char*> blob);
  // Scan the idtree in ascending order and call `scanner` with chunks.
  // If `scanner` returns false then stop the scan.
  void Scan(uint32_t tree_id, Scanner scanner) const;

  // Writes `buf` in `handle_`.
  // Adds the offset where `buf` got written to `tree`.
  // Returns the blob id stored in the IdTree.
  absl::StatusOr<uint32_t> WriteBlob(uint32_t tree_id, char* buf, size_t len);
 protected:
  MmapHandle handle_;
  IdTreeTable tree_table_;
};

// The extended set of operations on `RawStorage` which are unsafe as they invalidate pointers.
class UnsafeRawStorage: public RawStorage {
 public:
  // Make sure to allocate `IdTreeMetadata.ovrflw_ptr` so that tables are fully created.
  // If `new_file` is set, allocates the space needed for the `MemoryIdTreeTable` with
  // some extra space to add tables later if needed.
  // Return FAILED_PRECONDITION if there is not enough space to add all the tables
  // because the first blob is too small.
  absl::Status CreateIdTrees(const std::vector<std::string>& names, bool new_file);
  absl::Status DeleteIdTrees(const std::vector<uint32_t>& ids);

  absl::StatusOr<IdTree> GetIdTree(uint32_t tree_id) const;
}

}

