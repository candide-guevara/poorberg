#pragma once

namespace poorberg::storage {

// An IdTree uses different structures depending on its size and fullness.
//
// TIP: ids are ALWAYS STRICKLY POSITIVE, you can use 0 to denote an empty entry.
//
// If entries <= (kOverflowPageLen/kOverflowEntryLen) then this is just an array of ordered elements.
// The overflow page is split half/half between keys and values.
// Example: (I1, I2, ...In, V1, V2, ...Vn)
//
// If entries == (1+kOverflowPageLen/kOverflowEntryLen) then the overflow page will be emptied
// and the values will be stored in a 2 level b+tree which can hold up to kNodeEntries**2 ids.
// The 2-level tree will be stored in a contiguous block of kNodeEntries*sizeof(uint32_t) + kOverflowEntryLen*(1+kNodeEntries**2) bytes.
// Here is the memory layout: level1 (In+1, ...In**2),
//                            level2 (I1, ...In), ...(In**2+1, ...In**2+n)
//                            values (V1 ...Vn**2+n)
// (make sure the contiguous block is alligned to the cache line size).
// Note that level1 does not need to hold any values since we can determine a level1 entry children by offset using a sort of
// Eytzinger indexing.
//
// If the 2 level tree is full then use the overflow page to add new elements.
// An id lookup will first try the 2 level tree, if nothing is found then try the overflow page.
//
// If both the 2 level tree and the overflow are full then we will empty the the overflow page and create an extra level.
// The 3 level will be allocated in (1+kNodeEntries) chunks of memory, each chunk has this layout
//   0-pad  kNodeEntries*sizeof(uint32_t) bytes
//   level3 (Ij+1, ...Ij+n), ...(Ij+n**2+1, ...Ij+n**2+n)
//   values (Vj+1 ...Vj+n**2+n)
// (make sure the contiguous block is alligned to the cache line size).
//
// If the 3 level tree is full then use the overflow page to add new elements.
// An id lookup will first try the 2 level tree, if nothing is found then try the overflow page.
//
// If both the 3 level tree and the overflow are full then we will empty the the overflow page and create an extra level.
// This will effectively split the tree in 2 2-level subtrees.
// Aka the values of the first subtree will point to the root of the second subtree,
// and the second subtree leafs will contain the actual values.
// Note that this makes the memory layout of both subtrees equal.
// Note2: the chunks of memory for the 3rd level have a start padding on purpose so they can
// be re-used for the second subtrees (they have the same size).
// Note3: Pointers to the second subtrees use uint32_t since they represent an offset from the start of `MmapHandle`.
//
// What do all this complexity buys us?
// * Memory and file layout are equal.
// * additions of a few elements are 0(1) since they use the overflow page.
// * efficient space utilization since the tree only grows in small chunks.
// * Ids are stored contiguously (in each chunk) for quicker look-ups.
// * Values are stored contiguously (in each chunk) for quicker bulk scans.
template<size_t NODE_ENTRIES_T, size_t OVERFLOW_LEN_T>
class IdTreeTemplate {
 public:
  constexpr size_t kOverflowPageLen = OVERFLOW_LEN_T;
  constexpr size_t kOverflowEntryLen = 2*sizeof(uint32_t);
  constexpr size_t kNodeEntries = NODE_ENTRIES_T;
  constexpr size_t kMaxLevels = 4
  constexpr size_t kMaxEntries = kNodeEntries ** kMaxLevels;

  static absl::StatusOr<IdTreeTemplate> Create(IdTreeMetadata& meta);

  // Generate code optmized for the number of levels of the tree.
  std::optional<uint32_t> Get(uint32_t id) const;

  // Returns the id corresponding to the added `val`.
  // Tries hard NOT to allocate extra space to the IdTree but inevitably when
  // all the nodes are full a new level will have to be created.
  //
  // TIP: we ALWAYS add ids monotonically increasing, this means that to optimize space
  //      utilization splits must be chosen wisely.
  //
  // PREREQUISITE: val > 0.
  absl::StatusOr<uint32_t> Add(MmapHandle& mem, uint32_t val);

  // Returns NOT_FOUND if the id was not there.
  // Otherwise simply overwrite the value corresponding to `id` with zero.
  absl::Status Remove(uint32_t id);

  // Ascii graphic representation of the tree.
  std::string DebugString() const;
 private:
  IdTreeMetadata& meta_;
};

// Only these combinations are allowed.
// To enforce this, the implementation must go in the cpp file
// which should explicitly instantiate ONLY the allowed combinations.
using IdTree = IdTreeTemplate<32, 4096>;
using IdTreeForTest = IdTreeTemplate<3, 8>;

}

