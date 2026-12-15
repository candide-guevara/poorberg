#pragma once

namespace poorberg::storage {

// What we call an "IdTree" is a special b+ tree taylored to map an integer to a file offset.
// The memory layout of an IdTree can be serialized as-is to a file.
// And IdTree is composed of 3 memory regions:
// * Metadata and name
// * Where the tree nodes are stored
// * Where the overflow page is starts (see `IdTreeTemplate`)
struct IdTreeMetadata {
  // Should never be zero and will remain constant throughout the whole life of the IdTree.
  uint32_t ovrflw_ptr; 
  uint32_t node_ptr; 
  // Keys are ALWAYS inserted to an IdTree in ascending order.
  // This variable contains the lowest id that has not been inserted.
  // For an empty IdTree this value is 1.
  uint32_t next_id;
  // The id for the tree itself, unrelated to the id **contained** inside the tree.
  uint16_t id;  
  // The number of levels for the tree.
  uint8_t  levels;
  uint8_t  flags;
}
static_assert(sizeof(IdTreeMetadata) % size_of(uint32_t) == 0,
              "IdTreeMetadata size must be alligned");

// A blob containing the metadata and name arrays for idtrees.
// It is structured as follows
// `total_blob_len`, `entries`, array of `entries` IdTreeMetadata,
// array of char containing the concatenation of `entries` table names (null terminated strings).
struct MemoryIdTreeTable {
  constexpr kMinSize = 4096;
  uint32_t total_blob_len;
  uint32_t entries;
  char[] meta_and_names;
}

class IdTreeTable {
  public:
   IdTreeMetadata& WritableMetadata(uint32_t id);
   absl::string_view TableName(uint32_t id) const;
   const IdTreeMetadata& Metadata(uint32_t id) const;
   const absl::flat_hash_map<absl::string_view, uint32_t>& TableNames() const;

   // These operations cannot be done "in-place" since they may invalidate the positions of other elements in the blob.
   // For this reasons, they return a brand new blob to be written when it is safe (aka ALL previous references
   // to the metadata or name entries must have been dropped)..
   absl::StatusOr<std::vector<char>> AddTable(absl::string_view name);
   absl::StatusOr<std::vector<char>> DelTable(absl::string_view name);
  private:
    // Points to the start of the tree table blob.
    MemoryIdTreeTable* const metadata_blob_;
    const std::span<IdTreeMetadata&> metadata_view_;
    const std::vector<absl::string_view> names_;
    const absl::flat_hash_map<absl::string_view, uint32_t> table_names_;
};

// The idtree table is ALWAYS the first blob in `mem`.
// Checks that `total_blob_len` is a multiple of `MemoryIdTreeTable.kMinSize`.
// If there is no first blob then return NOT_FOUND error.
absl::StatusOr<IdTreeTable> ReadIdTreeTableFrom(char* buf);

// Even if the table is smaller, the blob will be `len` size.
absl::StatusOr<std::vector<char>> InitIdTreeTable(MmapHandle& mem, size_t len,
                                                  const std::vector<std::string>& names);
}

