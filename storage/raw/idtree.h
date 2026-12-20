#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "raw/idtree_table.h"

namespace poorberg::storage {

// Isolates the IdTree implementation from the storage layer.
// Implementations should be `final` so that LTO has a chance to devirtualize the calls.
class IdTreeStorage {
 public:
  virtual ~IdTreeStorage() = default;
  // Returns a pointer to `len` bytes starting at offset `at`.
  virtual absl::StatusOr<char*> Read(size_t at, size_t len) const = 0;
  // The address of offset 0, it must remain valid for the lifetime of the storage.
  // Used for unchecked accesses once `Read` validated the tree (see
  // `IdTreeReaderTemplate::Create`).
  virtual char* Base() const = 0;
  // Writes `buf`, may add padding to make sure the buffer is written to the specified allignment.
  // Returns the start offset at which the blob was written, it is never 0.
  // Existing pointers returned by `Read` must remain valid.
  virtual absl::StatusOr<uint32_t> Write(const char* buf, size_t len, size_t align) = 0;
};

// An IdTree uses different structures depending on its size and fullness.
// Objects of this class are full value types.
//
// TIP: ids are ALWAYS STRICKLY POSITIVE, you can use 0 to denote an empty entry.
//
// If entries <= (kOverflowPageLen/kOverflowEntryLen) then this is just an array of ordered
// elements. The overflow page is split half/half between keys and values.
// Example: (I1, I2, ...In, V1, V2, ...Vn)
// `IdTreeMetadata.levels` is 0 in this case.
//
// If entries == (1+kOverflowPageLen/kOverflowEntryLen) then the overflow page will be emptied and
// the values will be stored in a 2 level b+tree which can hold up to kNodeEntries*(kNodeEntries+1)
// ids. The 2-level tree will be stored in a contiguous block of kBlockLen bytes.
// Here is the memory layout: level1 (In+1, I2n+1, ...In**2+1),
//                            level2 (I1, ...In), ...(In**2+1, ...In**2+n)
//                            values (V1 ...Vn**2+n)
// (make sure the contiguous block is alligned to the cache line size).
// Note that level1 does not need to hold any values since we can determine a level1 entry children
// by offset using a sort of Eytzinger indexing.
//
// If the 2 level tree is full then use the overflow page to add new elements.
// The overflow page holds the newest ids: a lookup compares the id with the first overflow id to
// search either the tree or the overflow page.
//
// If both the 2 level tree and the overflow are full then we will empty the the overflow page and
// create an extra level.
// The 3 level will be allocated in (1+kNodeEntries) chunks of memory, each chunk has this layout
//   0-pad  kNodeEntries*sizeof(uint32_t) bytes
//   level3 (Ij+1, ...Ij+n), ...(Ij+n**2+1, ...Ij+n**2+n)
//   values (Vj+1 ...Vj+n**2+n)
// (make sure the contiguous block is alligned to the cache line size).
// The former 2 level block becomes the first chunk, a new top block holds level1 and level2.
// The chunks are allocated lazily, their offsets are stored in the (otherwise unused) values of the
// top block: the j-th value points to the chunk under the j-th level2 node.
//
// If the 3 level tree is full then use the overflow page to add new elements.
// The overflow page holds the newest ids: a lookup compares the id with the first overflow id to
// search either the tree or the overflow page.
//
// If both the 3 level tree and the overflow are full then we will empty the the overflow page and
// create an extra level.
// This will effectively split the tree in 2 2-level subtrees.
// Aka the values of the first subtree will point to the root of the second subtree,
// and the second subtree leafs will contain the actual values.
// Note that this makes the memory layout of both subtrees equal.
// Note2: the chunks of memory for the 3rd level have a start padding on purpose so they can
// be re-used for the second subtrees (they have the same size).
// Note3: Pointers to the second subtrees use uint32_t since they represent an offset from the start
// of `MmapHandle`.
//
// Invariant: entries are packed in ascending id order, every node is full except the last one.
// Removed ids keep their slot with a zero value, except in the overflow page where the entry is
// removed completely (the following entries are shifted) so its slot can be re-used.
//
// What do all this complexity buys us?
// * Memory and file layout are equal.
// * additions of a few elements are 0(1) since they use the overflow page.
// * efficient space utilization since the tree only grows in small chunks.
// * Ids are stored contiguously (in each chunk) for quicker look-ups.
// * Values are stored contiguously (in each chunk) for quicker bulk scans.
//
// This class only holds the operations which do not modify the tree, see `IdTreeTemplate` for the
// rest.
template <size_t NODE_ENTRIES_T, size_t OVERFLOW_LEN_T>
class IdTreeReaderTemplate {
 public:
  static constexpr size_t kOverflowPageLen = OVERFLOW_LEN_T;
  static constexpr size_t kOverflowEntryLen = 2 * sizeof(uint32_t);
  static constexpr size_t kOverflowEntries = kOverflowPageLen / kOverflowEntryLen;
  static constexpr size_t kNodeEntries = NODE_ENTRIES_T;
  // Number of entries in the leaves of a 2 level block.
  static constexpr size_t kBlockEntries = kNodeEntries * (kNodeEntries + 1);
  static constexpr size_t kBlockLen = sizeof(uint32_t) * (kNodeEntries + 2 * kBlockEntries);
  static constexpr size_t kMaxLevels = 4;
  // Maximum number of slots, removed ids included (except those removed from the overflow page).
  static constexpr size_t kMaxEntries = kBlockEntries * kBlockEntries + kOverflowEntries;
  // Allignment of blocks and overflow pages (cache line).
  static constexpr size_t kBlockAlign = 64;

  // Allocates the overflow page if `meta.ovrflw_ptr` is zero (only valid for a brand new tree),
  // this is the only write a reader may do.
  // Returns DATA_LOSS if `meta` is inconsistent.
  // `meta` and `storage` must outlive the returned object.
  // Use `IdTreeTemplate::From` on the result to modify the tree.
  static absl::StatusOr<IdTreeReaderTemplate> Create(IdTreeMetadata& meta, IdTreeStorage& storage);

  // Generate code optmized for the number of levels of the tree.
  // Returns zero if the key was not found (or was removed).
  // Nodes are accessed without bound checks: corrupted pointers inside the tree are undefined
  // behavior.
  uint32_t Get(uint32_t id) const;

  using Scanner =
      absl::FunctionRef<bool(std::span<const uint32_t> id, std::span<const uint32_t> val)>;
  // Scan the table in ascending order and call `scanner` with contiguous chunks of ids and values.
  // If `scanner` returns false then stop the scan.
  // `scanner` must ignore any id where corresponding value is zero.
  void Scan(Scanner scanner) const;

  // A self contained copy of an IdTree, it can be written anywhere in a file.
  struct PositionIndependentIdTree {
    // `ovrflw_ptr` and `node_ptr` are offsets from the start of `buffer`.
    IdTreeMetadata meta;
    // This buffer contains the overflow page followed by all the chunks needed to hold the
    // nodes of the tree.
    // It must be written at a file offset multiple of `kBlockAlign`.
    std::vector<char> buffer;
    // When the IdTree contains more than 2 levels, each element in this vector
    // is an offset from `buffer` where the current value must be added with the IdTree destination.
    std::vector<uint32_t> rewrite_table;

    // Write `meta` to `dest`, `offset` is the file offset at which `buffer` was written
    // (needed to rewrite the pointers in IdTreeMetadata).
    // `dest.id` is left untouched: the id belongs to the destination `IdTreeTable`.
    // Returns INVALID_ARGUMENT if `offset` is not alligned to `kBlockAlign`,
    // OUT_OF_RANGE if `buffer` does not fit in a file starting at `offset`.
    absl::Status WriteMetadata(IdTreeMetadata& dest, uint32_t offset) const;
    // Write `buffer` to `start_buf`.
    // `offset` is the offset from the start of the file of `start_buf`
    // Uses `rewrite_table` to add `offset` to the places that must be relocated.
    // Same errors as `WriteMetadata`.
    absl::Status WriteData(char* start_buf, uint32_t offset) const;
  };
  // Creates a copy of this IdTree where all chunks are stored contiguously.
  // Empties the overflow page into the tree if it is not empty.
  // Skips the IDs which have been removed (aka their value is 0).
  //
  // The copy uses the smallest layout that can hold the remaining entries (the overflow page alone
  // if they fit in it). The overflow page is only used if the entries exceed the 4 level capacity.
  // `next_id` is preserved so ids are never re-used.
  absl::StatusOr<PositionIndependentIdTree> Compact() const;

  // Ascii graphic representation of the tree.
  std::string DebugString() const;

 private:
  IdTreeReaderTemplate(IdTreeMetadata& meta, IdTreeStorage& storage)
      : meta_(meta), storage_(&storage) {}

 protected:
  // Higher layers must serialize calls to the modifying methods of `IdTreeTemplate` to avoid race
  // conditions.
  IdTreeMetadata& meta_;
  IdTreeStorage* const storage_;
};

// The extended set of operations on an IdTree, which modify it.
// It only groups the modifying methods for readability: it must not add data members nor override
// methods, so any reader can be viewed as one with `From`.
template <size_t NODE_ENTRIES_T, size_t OVERFLOW_LEN_T>
class IdTreeTemplate : public IdTreeReaderTemplate<NODE_ENTRIES_T, OVERFLOW_LEN_T> {
 public:
  using Reader = IdTreeReaderTemplate<NODE_ENTRIES_T, OVERFLOW_LEN_T>;
  static IdTreeTemplate& From(Reader& reader) { return static_cast<IdTreeTemplate&>(reader); }

  using WriteScanner =
      absl::FunctionRef<bool(std::span<const uint32_t> id, std::span<uint32_t> val)>;
  // Same as `Scan` but the values can be overwritten.
  void UnsafeScan(WriteScanner scanner) const;

  // Returns the id corresponding to the added `val`.
  //
  // TIP: we ALWAYS add ids monotonically increasing, this means that to optimize space
  //      utilization splits must be chosen wisely.
  //
  // PREREQUISITE: val > 0 (INVALID_ARGUMENT otherwise).
  // Returns RESOURCE_EXHAUSTED if the tree holds `kMaxEntries` or if there are no more ids.
  // If an error is returned the tree is unchanged.
  absl::StatusOr<uint32_t> Add(uint32_t val);
  // Same as `Add` with a caller chosen `key`: the ids between `next_id` and `key` are skipped for
  // good (`Add` continues after `key`).
  // Returns INVALID_ARGUMENT if `key` is below `next_id` (keys are inserted in increasing order)
  // or is `UINT32_MAX` (`next_id` must fit after it).
  absl::Status AddWithKey(uint32_t key, uint32_t val);

  // Returns NOT_FOUND if the id was not there (or was removed).
  // Otherwise overwrite the value corresponding to `id` with new_val.
  // PREREQUISITE: new_val > 0 (INVALID_ARGUMENT otherwise), use `Remove` instead.
  absl::Status Update(uint32_t id, uint32_t new_val);
  // Returns NOT_FOUND if the id was not there (or was removed).
  // If the id is in the overflow page the entries after it are shifted,
  // which invalidates pointers to them (eg. spans from a `Scan`).
  absl::Status Remove(uint32_t id);
};

// Only these combinations are allowed.
// To enforce this, the implementation must go in the cpp file
// which should explicitly instantiate ONLY the allowed combinations.
using IdTreeReader = IdTreeReaderTemplate<32, 4096>;
using IdTree = IdTreeTemplate<32, 4096>;
using IdTreeForTest = IdTreeTemplate<3, 8>;
static_assert(sizeof(IdTree) == sizeof(IdTreeReader), "IdTree must not add data members");
// Overflow lookups bisect cache lines then scan one (see `UpperBoundByLine`).
static_assert(IdTree::kOverflowEntries % (IdTree::kBlockAlign / sizeof(uint32_t)) == 0,
              "the overflow page keys must fill whole cache lines");

}  // namespace poorberg::storage
