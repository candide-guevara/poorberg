#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"

namespace poorberg::storage {

// What we call an "IdTree" is a special b+ tree taylored to map an integer to a file offset.
// The memory layout of an IdTree can be serialized as-is to a file.
// And IdTree is composed of 3 memory regions:
// * Metadata and name
// * Where the tree nodes are stored
// * Where the overflow page is starts (see `IdTreeTemplate`)
struct IdTreeMetadata {
  // Should never be zero and will remain constant throughout the whole life of the IdTree.
  // Note: `AddTable` creates entries with a zero value, higher layers must allocate it.
  uint32_t ovrflw_ptr;
  uint32_t node_ptr;
  // Keys are ALWAYS inserted to an IdTree in ascending order, possibly with gaps (see `IdTree::AddWithKey`).
  // This variable contains the lowest id that can still be inserted, aka one past the largest id ever inserted.
  // For an empty IdTree this value is 1.
  uint32_t next_id;
  // The id for the tree itself, unrelated to the id **contained** inside the tree.
  // Strictly positive, never changes and is never re-used (see `MemoryIdTreeTable.next_tree_id`).
  uint16_t id;
  // The number of levels for the tree.
  uint8_t  levels;
  uint8_t  flags;
};
static_assert(sizeof(IdTreeMetadata) % sizeof(uint32_t) == 0,
              "IdTreeMetadata size must be alligned");

// A blob containing the metadata and name arrays for idtrees.
// It is structured as follows
// `total_blob_len`, `entries`, `next_tree_id`, array of `entries` IdTreeMetadata,
// array of char containing the concatenation of `entries` table names (null terminated strings).
// Names are in the same order as the metadata entries, the rest of the blob is zeroed out.
//
// Invariant: tree ids are stable. A tree keeps its `IdTreeMetadata.id` across any number of table
// additions, removals and compactions, and the id of a deleted tree is never given to another one.
struct MemoryIdTreeTable {
  static constexpr uint32_t kMinSize = 4096;
  static constexpr uint32_t kMaxTreeId = std::numeric_limits<uint16_t>::max();
  uint32_t total_blob_len;
  uint32_t entries;
  // The id of the next tree added: greater than every id ever assigned, it only grows.
  // `kMaxTreeId + 1` once all the ids have been used.
  uint32_t next_tree_id;
  // Followed by `meta_and_names`.
};
static_assert(sizeof(MemoryIdTreeTable) % alignof(IdTreeMetadata) == 0,
              "IdTreeMetadata entries must be aligned after the MemoryIdTreeTable header");

// A view over a `MemoryIdTreeTable` blob, it does not own the memory.
// Methods taking an `id` refer to `IdTreeMetadata.id`, it panics if the id does not exist.
class IdTreeTable {
  public:
   IdTreeMetadata& WritableMetadata(uint32_t id);
   absl::string_view TableName(uint32_t id) const;
   const IdTreeMetadata& Metadata(uint32_t id) const;
   // Maps table names to their id.
   const absl::flat_hash_map<absl::string_view, uint32_t>& TableNames() const;

   // These operations cannot be done "in-place" since they may invalidate the positions of other elements in the blob.
   // For this reasons, they return a brand new blob to be written when it is safe (aka ALL previous references
   // to the metadata or name entries must have been dropped)..
   // The new blob has the same `total_blob_len`, this object is NOT modified.
   //
   // New tables get `next_tree_id`, which is then incremented: ids of deleted tables are never re-used.
   // Returns INVALID_ARGUMENT if the name is empty or contains '\0'.
   // Returns ALREADY_EXISTS if the name is taken.
   // Returns FAILED_PRECONDITION if the new table does not fit in the blob.
   // Returns RESOURCE_EXHAUSTED if all the ids up to `kMaxTreeId` have been used.
   absl::StatusOr<std::vector<char>> AddTable(absl::string_view name) const;
   // Returns NOT_FOUND if there is no table with that name.
   absl::StatusOr<std::vector<char>> DelTable(absl::string_view name) const;

  private:
    friend absl::StatusOr<IdTreeTable> ReadIdTreeTableFrom(char* buf);

    IdTreeTable() = default;
    // Linear scan: there are at most a few thousand tables.
    size_t IndexOf(uint32_t id) const;

    // Logically const: not marked `const` only so that the object can be re-assigned
    // after a new blob has been written and read back.
    //
    // Points to the start of the tree table blob.
    MemoryIdTreeTable* metadata_blob_ = nullptr;
    std::span<IdTreeMetadata> metadata_view_;
    // Same order as `metadata_view_`.
    std::vector<absl::string_view> names_;
    absl::flat_hash_map<absl::string_view, uint32_t> table_names_;
};

// Checks that `total_blob_len` is a non-zero multiple of `MemoryIdTreeTable.kMinSize`
// and that the blob is well formed (unique ids in `[1, next_tree_id)`), returns DATA_LOSS otherwise.
// `buf` must be alligned for `IdTreeMetadata` (INVALID_ARGUMENT otherwise) and outlive the result.
absl::StatusOr<IdTreeTable> ReadIdTreeTableFrom(char* buf);

// Even if the table is smaller, the blob will be `len` size.
// Tables get ids 1..N in the order of `names`, `next_tree_id` is N + 1.
// Returns INVALID_ARGUMENT if `len` is not a non-zero multiple of `MemoryIdTreeTable.kMinSize`,
// or if `names` contains duplicates, empty names or names containing '\0'.
// Returns FAILED_PRECONDITION if the tables do not fit in `len`.
absl::StatusOr<std::vector<char>> InitIdTreeTable(size_t len,
                                                  const std::vector<std::string>& names);
}  // namespace poorberg::storage
