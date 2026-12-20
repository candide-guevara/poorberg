#include "raw/idtree.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

#include "absl/log/check.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace poorberg::storage {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::ElementsAre;

// A bump allocator over a fixed buffer so that pointers stay valid.
class FakeStorage final : public IdTreeStorage {
 public:
  static constexpr size_t kBaseAlign = 64;

  explicit FakeStorage(size_t capacity)
      : buf_(static_cast<char*>(std::aligned_alloc(kBaseAlign, AlignUp(capacity, kBaseAlign))),
             &std::free),
        capacity_(capacity) {
    CHECK(buf_ != nullptr);
    std::memset(buf_.get(), 0xAB, capacity);
  }

  absl::StatusOr<char*> Read(size_t at, size_t len) const override {
    if (at == 0 || at > used_ || len > used_ - at)
      return absl::OutOfRangeError(absl::StrCat("read at ", at));
    return buf_.get() + at;
  }

  char* Base() const override { return buf_.get(); }

  absl::StatusOr<uint32_t> Write(const char* buf, size_t len, size_t align) override {
    if (fail_after_ == 0) return absl::FailedPreconditionError("injected failure");
    if (fail_after_ > 0) --fail_after_;
    const size_t at = AlignUp(used_, align);
    if (at + len > capacity_) return absl::FailedPreconditionError("fake storage is full");
    std::memcpy(buf_.get() + at, buf, len);
    used_ = at + len;
    ++writes_;
    return at;
  }

  // Lets `writes` succeed then fails all the following ones, -1 never fails.
  void set_fail_after(int writes) { fail_after_ = writes; }
  size_t writes() const { return writes_; }
  size_t used() const { return used_; }

  static size_t AlignUp(size_t value, size_t align) { return (value + align - 1) / align * align; }

 private:
  std::unique_ptr<char, decltype(&std::free)> buf_;
  size_t capacity_;
  // Offset 0 is never handed out.
  size_t used_ = kBaseAlign;
  size_t writes_ = 0;
  int fail_after_ = -1;
};

// Derived from the public constants of an IdTree configuration.
template <typename T>
struct Layout {
  static constexpr size_t kOvf = T::kOverflowEntries;
  static constexpr size_t kBlock = T::kBlockEntries;
  // A 3 level tree has one chunk per level2 node.
  static constexpr size_t k3Tree = (T::kNodeEntries + 1) * kBlock;
  // The id (aka number of entries) at which the tree switches to 2/3/4 levels.
  static constexpr uint32_t kTo2 = kOvf + 1;
  static constexpr uint32_t kTo3 = kBlock + kOvf + 1;
  static constexpr uint32_t kTo4 = k3Tree + kOvf + 1;
  // After a growth, the moved overflow page fills the first new block: the next block starts later.
  static constexpr uint32_t kFirstLazyChunk = 2 * kBlock + 1;
  static constexpr uint32_t kFirstLazySubtree = k3Tree + kBlock + 1;

  static int ExpectedLevels(size_t entries) {
    return entries < kTo2 ? 0 : entries < kTo3 ? 2 : entries < kTo4 ? 3 : 4;
  }
  // Number of entries in the tree (aka not in the overflow page) after adding `entries`.
  static size_t TreeEntries(size_t entries) {
    const int levels = ExpectedLevels(entries);
    const size_t capacity = levels == 0   ? 0
                            : levels == 2 ? kBlock
                            : levels == 3 ? k3Tree
                                          : kBlock * kBlock;
    return std::min(entries, capacity);
  }

  static size_t AlignedBlockLen() { return FakeStorage::AlignUp(T::kBlockLen, T::kBlockAlign); }
  static size_t AlignedPageLen() {
    return FakeStorage::AlignUp(T::kOverflowPageLen, T::kBlockAlign);
  }

  // Enough for a full tree: one block per subtree, the 4 level top block and the garbage 3 level
  // top block.
  // Doubled to have room for a compacted copy.
  static size_t StorageLen() {
    const size_t blocks = T::kMaxEntries / kBlock + 3;
    return 2 * (FakeStorage::kBaseAlign + AlignedPageLen() + blocks * AlignedBlockLen());
  }

  // Layout of a compacted tree holding `live` entries.
  static int CompactedLevels(size_t live) {
    return live <= kOvf ? 0 : live <= kBlock ? 2 : live <= k3Tree ? 3 : 4;
  }
  // Number of chunks / subtrees below the top block of a 3/4 level tree.
  static size_t CompactedLowerBlocks(size_t live) {
    const size_t in_tree = std::min(live, kBlock * kBlock);
    return CompactedLevels(live) > 2 ? (in_tree + kBlock - 1) / kBlock : 0;
  }
  // The overflow page followed by contiguous aligned blocks.
  static size_t CompactedLen(size_t live) {
    const int levels = CompactedLevels(live);
    const size_t blocks = levels == 0 ? 0 : levels == 2 ? 1 : 1 + CompactedLowerBlocks(live);
    if (blocks == 0) return T::kOverflowPageLen;
    return AlignedPageLen() + (blocks - 1) * AlignedBlockLen() + T::kBlockLen;
  }
};

using Tree = IdTreeForTest;
using L = Layout<Tree>;
constexpr size_t kMax = Tree::kMaxEntries;
static_assert(kMax < 1000,
              "IdTreeForTest must stay small enough to check every entry after every Add");

uint32_t ValueOf(uint32_t id) { return 1000 + id; }

// Patterns used to remove / update some ids.
constexpr uint32_t kRemoveEvery = 5;
constexpr uint32_t kUpdateEvery = 3;

// Creates the reader and views it as the full tree.
template <typename T>
absl::StatusOr<T> CreateTree(IdTreeMetadata& meta, IdTreeStorage& storage) {
  ABSL_ASSIGN_OR_RETURN(typename T::Reader reader, T::Reader::Create(meta, storage));
  return T::From(reader);
}

IdTreeMetadata NewMetadata() {
  return IdTreeMetadata{
      .ovrflw_ptr = 0, .node_ptr = 0, .next_id = 1, .id = 7, .levels = 0, .flags = 0};
}

class IdTreeTest : public ::testing::Test {
 protected:
  void Reset() {
    storage_ = FakeStorage(L::StorageLen());
    meta_ = NewMetadata();
  }

  Tree CreateOrDie() {
    absl::StatusOr<Tree> tree = CreateTree<Tree>(meta_, storage_);
    CHECK_OK(tree.status());
    return *tree;
  }

  Tree CreateWithEntries(size_t entries) {
    Tree tree = CreateOrDie();
    for (uint32_t id = 1; id <= entries; ++id) CHECK_OK(tree.Add(ValueOf(id)).status());
    return tree;
  }

  void ExpectContent(const Tree& tree, size_t entries) {
    for (uint32_t id = 1; id <= entries; ++id) ASSERT_EQ(tree.Get(id), ValueOf(id)) << "id " << id;
    EXPECT_EQ(tree.Get(0), 0u);
    EXPECT_EQ(tree.Get(entries + 1), 0u);
  }

  struct Scanned {
    std::vector<uint32_t> ids;
    std::vector<uint32_t> vals;
    size_t calls = 0;
  };
  Scanned ScanAll(const Tree& tree) {
    Scanned out;
    tree.Scan([&](std::span<const uint32_t> ids, std::span<const uint32_t> vals) {
      EXPECT_EQ(ids.size(), vals.size());
      out.ids.insert(out.ids.end(), ids.begin(), ids.end());
      out.vals.insert(out.vals.end(), vals.begin(), vals.end());
      ++out.calls;
      return true;
    });
    return out;
  }

  FakeStorage storage_{L::StorageLen()};
  IdTreeMetadata meta_ = NewMetadata();
};

TEST_F(IdTreeTest, CreateAllocatesOverflowPage) {
  Tree tree = CreateOrDie();
  EXPECT_NE(meta_.ovrflw_ptr, 0u);
  EXPECT_EQ(meta_.levels, 0);
  EXPECT_EQ(storage_.writes(), 1u);
  EXPECT_EQ(tree.Get(1), 0u);
  EXPECT_EQ(ScanAll(tree).calls, 0u);
}

TEST_F(IdTreeTest, CreateRejectsInconsistentMetadata) {
  IdTreeMetadata meta = meta_;
  meta.levels = 1;
  EXPECT_THAT(CreateTree<Tree>(meta, storage_), StatusIs(absl::StatusCode::kDataLoss));
  meta = meta_;
  meta.next_id = 0;
  EXPECT_THAT(CreateTree<Tree>(meta, storage_), StatusIs(absl::StatusCode::kDataLoss));
  meta = meta_;
  meta.levels = 2;
  EXPECT_THAT(CreateTree<Tree>(meta, storage_), StatusIs(absl::StatusCode::kDataLoss));
  // A tree with entries must already have an overflow page.
  meta = meta_;
  meta.next_id = 2;
  EXPECT_THAT(CreateTree<Tree>(meta, storage_), StatusIs(absl::StatusCode::kDataLoss));
  meta = meta_;
  meta.ovrflw_ptr = L::StorageLen();
  EXPECT_THAT(CreateTree<Tree>(meta, storage_), StatusIs(absl::StatusCode::kOutOfRange));
}

TEST_F(IdTreeTest, AddThroughAllLevels) {
  Tree tree = CreateOrDie();
  for (uint32_t id = 1; id <= kMax; ++id) {
    ASSERT_THAT(tree.Add(ValueOf(id)), IsOkAndHolds(id));
    ASSERT_EQ(meta_.levels, L::ExpectedLevels(id)) << "id " << id;
    ASSERT_EQ(meta_.next_id, id + 1);
    ExpectContent(tree, id);
  }
  EXPECT_THAT(tree.Add(1), StatusIs(absl::StatusCode::kResourceExhausted));
  EXPECT_EQ(meta_.next_id, kMax + 1);
  ExpectContent(tree, kMax);
}

TEST_F(IdTreeTest, AddZeroIsInvalid) {
  Tree tree = CreateOrDie();
  EXPECT_THAT(tree.Add(0), StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_EQ(meta_.next_id, 1u);
}

// `AddWithKey` tests give the i-th entry the key `KeyOf(i)`, leaving gaps between the keys.
constexpr uint32_t kKeyGap = 7;
uint32_t KeyOf(uint32_t i) { return i * kKeyGap; }

// Checks every id up to the key after the last one: only the keys of the `entries` first entries
// are set.
void ExpectSparseContent(const Tree& tree, size_t entries) {
  for (uint32_t id = 0; id <= KeyOf(entries) + 1; ++id) {
    const uint32_t expected =
        id != 0 && id % kKeyGap == 0 && id <= KeyOf(entries) ? ValueOf(id) : 0;
    ASSERT_EQ(tree.Get(id), expected) << "id " << id;
  }
}

TEST_F(IdTreeTest, AddWithKeyThroughAllLevels) {
  Tree tree = CreateOrDie();
  for (uint32_t i = 1; i <= kMax; ++i) {
    ASSERT_THAT(tree.AddWithKey(KeyOf(i), ValueOf(KeyOf(i))), IsOk());
    ASSERT_EQ(meta_.levels, L::ExpectedLevels(i)) << "entry " << i;
    ASSERT_EQ(meta_.next_id, KeyOf(i) + 1);
    ExpectSparseContent(tree, i);
  }
  Scanned scanned = ScanAll(tree);
  ASSERT_EQ(scanned.ids.size(), kMax);
  for (uint32_t i = 1; i <= kMax; ++i) ASSERT_EQ(scanned.ids[i - 1], KeyOf(i));
  EXPECT_THAT(tree.AddWithKey(KeyOf(kMax + 1), 1), StatusIs(absl::StatusCode::kResourceExhausted));
  EXPECT_EQ(meta_.next_id, KeyOf(kMax) + 1);
}

TEST_F(IdTreeTest, AddContinuesAfterKey) {
  Tree tree = CreateWithEntries(kKeyGap);
  // `next_id` itself is a valid key.
  ASSERT_THAT(tree.AddWithKey(kKeyGap + 1, ValueOf(kKeyGap + 1)), IsOk());
  ASSERT_THAT(tree.AddWithKey(KeyOf(kKeyGap), ValueOf(KeyOf(kKeyGap))), IsOk());
  ASSERT_THAT(tree.Add(ValueOf(KeyOf(kKeyGap) + 1)), IsOkAndHolds(KeyOf(kKeyGap) + 1));
  for (uint32_t id = 1; id <= KeyOf(kKeyGap) + 2; ++id) {
    const bool set = id <= kKeyGap + 1 || id == KeyOf(kKeyGap) || id == KeyOf(kKeyGap) + 1;
    ASSERT_EQ(tree.Get(id), set ? ValueOf(id) : 0) << "id " << id;
  }
}

TEST_F(IdTreeTest, AddWithKeyErrorsLeaveTreeUnchanged) {
  Tree tree = CreateOrDie();
  ASSERT_THAT(tree.AddWithKey(kKeyGap, ValueOf(kKeyGap)), IsOk());
  const IdTreeMetadata meta_before = meta_;
  const std::string debug_before = tree.DebugString();

  // Keys must increase.
  EXPECT_THAT(tree.AddWithKey(kKeyGap, 1), StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(tree.AddWithKey(kKeyGap - 1, 1), StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(tree.AddWithKey(0, 1), StatusIs(absl::StatusCode::kInvalidArgument));
  // `next_id` must fit after the key.
  EXPECT_THAT(tree.AddWithKey(std::numeric_limits<uint32_t>::max(), 1),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(tree.AddWithKey(kKeyGap + 1, 0), StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_EQ(std::memcmp(&meta_, &meta_before, sizeof(meta_)), 0);
  EXPECT_EQ(tree.DebugString(), debug_before);
}

TEST_F(IdTreeTest, AddWithKeyFailedWriteLeavesTreeUnchanged) {
  Tree tree = CreateWithEntries(L::kTo2 - 1);
  const IdTreeMetadata meta_before = meta_;
  const std::string debug_before = tree.DebugString();
  const uint32_t key = L::kTo2 + kKeyGap;

  storage_.set_fail_after(0);
  EXPECT_THAT(tree.AddWithKey(key, ValueOf(key)), StatusIs(absl::StatusCode::kFailedPrecondition));
  EXPECT_EQ(std::memcmp(&meta_, &meta_before, sizeof(meta_)), 0);
  EXPECT_EQ(tree.DebugString(), debug_before);

  storage_.set_fail_after(-1);
  ASSERT_THAT(tree.AddWithKey(key, ValueOf(key)), IsOk());
  EXPECT_EQ(meta_.levels, 2);
  EXPECT_EQ(tree.Get(key), ValueOf(key));
  EXPECT_EQ(tree.Get(L::kTo2), 0u);
}

TEST_F(IdTreeTest, AddWithKeyRunsOutOfIds) {
  Tree tree = CreateOrDie();
  constexpr uint32_t kLastId = std::numeric_limits<uint32_t>::max() - 1;
  ASSERT_THAT(tree.AddWithKey(kLastId, ValueOf(1)), IsOk());
  EXPECT_EQ(tree.Get(kLastId), ValueOf(1));
  EXPECT_THAT(tree.Add(1), StatusIs(absl::StatusCode::kResourceExhausted));
  EXPECT_THAT(tree.AddWithKey(kLastId, 1), StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST_F(IdTreeTest, ScanReturnsEverythingInOrder) {
  for (size_t entries = 0; entries <= kMax; ++entries) {
    Reset();
    Tree tree = CreateWithEntries(entries);
    Scanned scanned = ScanAll(tree);
    ASSERT_EQ(scanned.ids.size(), entries);
    for (uint32_t i = 0; i < entries; ++i) {
      ASSERT_EQ(scanned.ids[i], i + 1);
      ASSERT_EQ(scanned.vals[i], ValueOf(i + 1));
    }
  }
}

TEST_F(IdTreeTest, ScanChunksAreContiguousBlocks) {
  // A full 3 level tree and a full overflow page.
  Tree tree = CreateWithEntries(L::kTo4 - 1);
  ASSERT_EQ(meta_.levels, 3);
  EXPECT_EQ(ScanAll(tree).calls, Tree::kNodeEntries + 1 + 1);
}

TEST_F(IdTreeTest, ScanStopsEarly) {
  Tree tree = CreateWithEntries(L::kFirstLazyChunk);
  size_t calls = 0;
  tree.Scan([&](std::span<const uint32_t>, std::span<const uint32_t>) { return ++calls < 2; });
  EXPECT_EQ(calls, 2u);
}

TEST_F(IdTreeTest, UnsafeScanWritesValues) {
  Tree tree = CreateWithEntries(kMax);
  tree.UnsafeScan([](std::span<const uint32_t>, std::span<uint32_t> vals) {
    for (uint32_t& val : vals) val *= 2;
    return true;
  });
  for (uint32_t id = 1; id <= kMax; ++id) ASSERT_EQ(tree.Get(id), 2 * ValueOf(id));
}

TEST_F(IdTreeTest, UpdateAndRemoveAtEveryLevel) {
  // One size per layout, with and without entries in the overflow page.
  for (size_t entries : {L::kOvf, size_t{L::kTo2}, size_t{L::kTo3 - 1}, size_t{L::kFirstLazyChunk},
                         size_t{L::kTo4 - 1}, size_t{L::kFirstLazySubtree}, kMax}) {
    SCOPED_TRACE(absl::StrCat("entries ", entries));
    Reset();
    Tree tree = CreateWithEntries(entries);
    for (uint32_t id = 1; id <= entries; ++id) {
      if (id % kRemoveEvery == 0) {
        ASSERT_THAT(tree.Remove(id), IsOk());
      }
      else if (id % kUpdateEvery == 0) {
        ASSERT_THAT(tree.Update(id, 7 * id), IsOk());
      }
    }
    for (uint32_t id = 1; id <= entries; ++id) {
      const uint32_t expected = id % kRemoveEvery == 0   ? 0
                                : id % kUpdateEvery == 0 ? 7 * id
                                                         : ValueOf(id);
      ASSERT_EQ(tree.Get(id), expected) << "id " << id;
    }
    // Removed ids are still scanned with a zero value, unless they were in the overflow page.
    size_t removed_from_overflow = 0;
    for (uint32_t id = L::TreeEntries(entries) + 1; id <= entries; ++id)
      removed_from_overflow += id % kRemoveEvery == 0;
    EXPECT_EQ(ScanAll(tree).ids.size(), entries - removed_from_overflow);
    EXPECT_THAT(tree.Update(0, 1), StatusIs(absl::StatusCode::kNotFound));
    EXPECT_THAT(tree.Update(entries + 1, 1), StatusIs(absl::StatusCode::kNotFound));
    EXPECT_THAT(tree.Update(1, 0), StatusIs(absl::StatusCode::kInvalidArgument));
    EXPECT_THAT(tree.Remove(0), StatusIs(absl::StatusCode::kNotFound));
    EXPECT_THAT(tree.Remove(entries + 1), StatusIs(absl::StatusCode::kNotFound));
    if (entries >= kRemoveEvery) {
      EXPECT_THAT(tree.Remove(kRemoveEvery), StatusIs(absl::StatusCode::kNotFound));
      EXPECT_THAT(tree.Update(kRemoveEvery, 1), StatusIs(absl::StatusCode::kNotFound));
    }
  }
}

TEST_F(IdTreeTest, RemovedOverflowSlotIsReused) {
  // The overflow page is full at each of these sizes, the last id is in it.
  for (uint32_t entries : {L::kTo2 - 1, L::kTo3 - 1, L::kTo4 - 1}) {
    SCOPED_TRACE(absl::StrCat("entries ", entries));
    Reset();
    Tree tree = CreateWithEntries(entries);
    const int levels = meta_.levels;
    ASSERT_THAT(tree.Remove(entries), IsOk());
    EXPECT_EQ(tree.Get(entries), 0u);
    EXPECT_THAT(tree.Update(entries, 1), StatusIs(absl::StatusCode::kNotFound));
    EXPECT_THAT(tree.Remove(entries), StatusIs(absl::StatusCode::kNotFound));

    // The next entry takes the freed slot instead of growing the tree.
    ASSERT_THAT(tree.Add(ValueOf(entries + 1)), IsOkAndHolds(entries + 1));
    EXPECT_EQ(meta_.levels, levels);
    for (uint32_t id = 1; id < entries; ++id) ASSERT_EQ(tree.Get(id), ValueOf(id)) << "id " << id;
    EXPECT_EQ(tree.Get(entries + 1), ValueOf(entries + 1));
  }
}

TEST_F(IdTreeTest, FullTreeAcceptsAddsAfterOverflowRemoval) {
  Tree tree = CreateWithEntries(kMax);
  ASSERT_THAT(tree.Remove(kMax), IsOk());
  ASSERT_THAT(tree.Add(ValueOf(kMax + 1)), IsOkAndHolds(kMax + 1));
  EXPECT_EQ(tree.Get(kMax + 1), ValueOf(kMax + 1));
  EXPECT_THAT(tree.Add(1), StatusIs(absl::StatusCode::kResourceExhausted));
}

TEST_F(IdTreeTest, RunsOutOfIds) {
  Tree tree = CreateOrDie();
  constexpr uint32_t kLastId = std::numeric_limits<uint32_t>::max() - 1;
  meta_.next_id = kLastId;
  ASSERT_THAT(tree.Add(ValueOf(1)), IsOkAndHolds(kLastId));
  EXPECT_THAT(tree.Add(1), StatusIs(absl::StatusCode::kResourceExhausted));
  EXPECT_EQ(meta_.next_id, kLastId + 1);
  EXPECT_EQ(tree.Get(kLastId), ValueOf(1));
}

TEST_F(IdTreeTest, ReopenKeepsContent) {
  CreateWithEntries(kMax - 1);
  const size_t used = storage_.used();
  Tree tree = CreateOrDie();
  EXPECT_EQ(storage_.used(), used);
  ExpectContent(tree, kMax - 1);
  ASSERT_THAT(tree.Add(ValueOf(kMax)), IsOkAndHolds(kMax));
  ExpectContent(tree, kMax);
}

TEST_F(IdTreeTest, CopiesShareTheSameTree) {
  Tree tree = CreateWithEntries(L::kTo2);
  Tree copy = tree;
  ASSERT_THAT(copy.Add(ValueOf(L::kTo2 + 1)), IsOk());
  ExpectContent(tree, L::kTo2 + 1);
}

TEST_F(IdTreeTest, ChunksAreAllocatedLazily) {
  Tree tree = CreateWithEntries(L::kTo3 - 1);
  for (uint32_t id = L::kTo3; id <= kMax; ++id) {
    const size_t writes = storage_.writes();
    ASSERT_THAT(tree.Add(ValueOf(id)), IsOk());
    // Growths write the block holding the moved overflow page and a new top block.
    const bool grows = id == L::kTo3 || id == L::kTo4;
    // Otherwise a new chunk / subtree is needed when crossing a block boundary,
    // unless the entry goes to the overflow page because the tree is full.
    const bool to_overflow = (id > L::kTo4 - 1 - L::kOvf && id < L::kTo4) || id > kMax - L::kOvf;
    const bool new_block = (id - 1) % L::kBlock == 0 && !to_overflow;
    ASSERT_EQ(storage_.writes() - writes, grows ? 2u : new_block ? 1u : 0u) << "id " << id;
  }
}

TEST_F(IdTreeTest, FailedWriteLeavesTreeUnchanged) {
  // Growth to 2/3/4 levels, new 3 level chunk, new 4 level subtree.
  // Growths to 3/4 levels write twice, fail either write.
  for (auto [id, fail_after] : std::vector<std::pair<uint32_t, int>>{{L::kTo2, 0},
                                                                     {L::kTo3, 0},
                                                                     {L::kTo3, 1},
                                                                     {L::kFirstLazyChunk, 0},
                                                                     {L::kTo4, 0},
                                                                     {L::kTo4, 1},
                                                                     {L::kFirstLazySubtree, 0}}) {
    SCOPED_TRACE(absl::StrCat("id ", id, " fail_after ", fail_after));
    Reset();
    Tree tree = CreateWithEntries(id - 1);
    const IdTreeMetadata meta_before = meta_;
    const std::string debug_before = tree.DebugString();

    storage_.set_fail_after(fail_after);
    EXPECT_THAT(tree.Add(ValueOf(id)), StatusIs(absl::StatusCode::kFailedPrecondition));
    EXPECT_EQ(std::memcmp(&meta_, &meta_before, sizeof(meta_)), 0);
    EXPECT_EQ(tree.DebugString(), debug_before);

    storage_.set_fail_after(-1);
    ASSERT_THAT(tree.Add(ValueOf(id)), IsOkAndHolds(id));
    ExpectContent(tree, id);
  }
}

TEST_F(IdTreeTest, DebugString) {
  static_assert(Tree::kNodeEntries == 3 && Tree::kOverflowEntries == 1,
                "the golden output below assumes this configuration");
  Tree tree = CreateWithEntries(5);
  ASSERT_THAT(tree.Remove(2), IsOk());
  EXPECT_EQ(tree.DebugString(), absl::StrCat("IdTree id=7 levels=2 next_id=6\n"
                                             "  block@",
                                             meta_.node_ptr,
                                             " keys=[4]\n"
                                             "    {1:1001 2:0 3:1003}\n"
                                             "    {4:1004 5:1005}\n"
                                             "  overflow@",
                                             meta_.ovrflw_ptr, " {}\n"));
}

constexpr uint16_t kDestId = 9;

// Writes `pit` after the current content of `storage` and returns the metadata of the copy.
template <typename T>
IdTreeMetadata Place(FakeStorage& storage, const typename T::PositionIndependentIdTree& pit) {
  const std::vector<char> zeros(pit.buffer.size(), 0);
  const absl::StatusOr<uint32_t> offset = storage.Write(zeros.data(), zeros.size(), T::kBlockAlign);
  CHECK_OK(offset.status());
  CHECK_OK(pit.WriteData(*storage.Read(*offset, zeros.size()), *offset));
  IdTreeMetadata dest = NewMetadata();
  dest.id = kDestId;
  CHECK_OK(pit.WriteMetadata(dest, *offset));
  return dest;
}

// Removes every `kRemoveEvery` id, returns the number of remaining entries.
template <typename T>
size_t RemoveSome(T& tree, size_t entries) {
  for (uint32_t id = kRemoveEvery; id <= entries; id += kRemoveEvery) CHECK_OK(tree.Remove(id));
  return entries - entries / kRemoveEvery;
}

TEST_F(IdTreeTest, CompactAtEverySize) {
  for (size_t entries = 0; entries <= kMax; ++entries) {
    SCOPED_TRACE(absl::StrCat("entries ", entries));
    Reset();
    Tree tree = CreateWithEntries(entries);
    const size_t live = RemoveSome(tree, entries);

    absl::StatusOr<Tree::PositionIndependentIdTree> pit = tree.Compact();
    ASSERT_THAT(pit, IsOk());
    EXPECT_EQ(pit->buffer.size(), L::CompactedLen(live));
    EXPECT_EQ(pit->rewrite_table.size(), L::CompactedLowerBlocks(live));

    IdTreeMetadata dest = Place<Tree>(storage_, *pit);
    EXPECT_EQ(dest.id, kDestId);
    EXPECT_EQ(dest.levels, L::CompactedLevels(live));
    EXPECT_EQ(dest.next_id, meta_.next_id);
    absl::StatusOr<Tree> copy = CreateTree<Tree>(dest, storage_);
    ASSERT_THAT(copy, IsOk());
    for (uint32_t id = 0; id <= entries + 1; ++id)
      ASSERT_EQ(copy->Get(id), tree.Get(id)) << "id " << id;

    // Only the remaining entries are kept.
    Scanned scanned = ScanAll(*copy);
    ASSERT_EQ(scanned.ids.size(), live);
    for (size_t i = 0; i < live; ++i) ASSERT_EQ(scanned.vals[i], ValueOf(scanned.ids[i]));

    // The copy keeps growing until it holds `kMax` entries.
    for (uint32_t id = entries + 1; id <= entries + kMax - live; ++id) {
      ASSERT_THAT(copy->Add(ValueOf(id)), IsOkAndHolds(id));
    }
    EXPECT_THAT(copy->Add(1), StatusIs(absl::StatusCode::kResourceExhausted));
    for (uint32_t id = 1; id <= entries + kMax - live; ++id) {
      const uint32_t expected = id <= entries && id % kRemoveEvery == 0 ? 0 : ValueOf(id);
      ASSERT_EQ(copy->Get(id), expected) << "id " << id;
    }
  }
}

TEST_F(IdTreeTest, CompactKeepsSparseKeys) {
  Tree tree = CreateOrDie();
  for (uint32_t i = 1; i <= kMax; ++i)
    ASSERT_THAT(tree.AddWithKey(KeyOf(i), ValueOf(KeyOf(i))), IsOk());
  absl::StatusOr<Tree::PositionIndependentIdTree> pit = tree.Compact();
  ASSERT_THAT(pit, IsOk());
  IdTreeMetadata dest = Place<Tree>(storage_, *pit);
  absl::StatusOr<Tree> copy = CreateTree<Tree>(dest, storage_);
  ASSERT_THAT(copy, IsOk());
  EXPECT_EQ(dest.next_id, meta_.next_id);
  ExpectSparseContent(*copy, kMax);
}

TEST_F(IdTreeTest, CompactKeepsOverflowWhenTreeIsFull) {
  Tree tree = CreateWithEntries(kMax);
  absl::StatusOr<Tree::PositionIndependentIdTree> pit = tree.Compact();
  ASSERT_THAT(pit, IsOk());
  IdTreeMetadata dest = Place<Tree>(storage_, *pit);
  absl::StatusOr<Tree> copy = CreateTree<Tree>(dest, storage_);
  ASSERT_THAT(copy, IsOk());
  EXPECT_EQ(dest.levels, 4);
  ExpectContent(*copy, kMax);
  EXPECT_THAT(copy->Add(1), StatusIs(absl::StatusCode::kResourceExhausted));
}

TEST_F(IdTreeTest, CompactIsIdempotent) {
  Tree tree = CreateWithEntries(L::kFirstLazySubtree);
  RemoveSome(tree, L::kFirstLazySubtree);
  absl::StatusOr<Tree::PositionIndependentIdTree> pit = tree.Compact();
  ASSERT_THAT(pit, IsOk());
  IdTreeMetadata dest = Place<Tree>(storage_, *pit);
  absl::StatusOr<Tree> copy = CreateTree<Tree>(dest, storage_);
  ASSERT_THAT(copy, IsOk());

  absl::StatusOr<Tree::PositionIndependentIdTree> again = copy->Compact();
  ASSERT_THAT(again, IsOk());
  EXPECT_EQ(again->buffer, pit->buffer);
  EXPECT_EQ(again->rewrite_table, pit->rewrite_table);
  EXPECT_EQ(again->meta.ovrflw_ptr, pit->meta.ovrflw_ptr);
  EXPECT_EQ(again->meta.node_ptr, pit->meta.node_ptr);
  EXPECT_EQ(again->meta.next_id, pit->meta.next_id);
  EXPECT_EQ(again->meta.levels, pit->meta.levels);
}

TEST_F(IdTreeTest, PositionIndependentTreeErrors) {
  Tree tree = CreateWithEntries(L::kTo4);
  absl::StatusOr<Tree::PositionIndependentIdTree> pit = tree.Compact();
  ASSERT_THAT(pit, IsOk());
  std::vector<char> dest_buf(pit->buffer.size());
  IdTreeMetadata dest = NewMetadata();
  const IdTreeMetadata dest_before = dest;

  const uint32_t misaligned = Tree::kBlockAlign + 1;
  EXPECT_THAT(pit->WriteData(dest_buf.data(), misaligned),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(pit->WriteMetadata(dest, misaligned), StatusIs(absl::StatusCode::kInvalidArgument));
  // The last aligned offset of a 4GB file cannot hold the buffer.
  const uint32_t too_far =
      std::numeric_limits<uint32_t>::max() / Tree::kBlockAlign * Tree::kBlockAlign;
  EXPECT_THAT(pit->WriteData(dest_buf.data(), too_far), StatusIs(absl::StatusCode::kOutOfRange));
  EXPECT_THAT(pit->WriteMetadata(dest, too_far), StatusIs(absl::StatusCode::kOutOfRange));
  EXPECT_EQ(std::memcmp(&dest, &dest_before, sizeof(dest)), 0);
}

TEST(IdTreeFullSizeTest, Compact) {
  using FullL = Layout<IdTree>;
  FakeStorage storage(FullL::StorageLen());
  IdTreeMetadata meta = NewMetadata();
  absl::StatusOr<IdTree> tree = CreateTree<IdTree>(meta, storage);
  ASSERT_THAT(tree, IsOk());
  const size_t entries = FullL::kFirstLazySubtree;
  for (uint32_t id = 1; id <= entries; ++id) ASSERT_THAT(tree->Add(ValueOf(id)), IsOk());
  const size_t live = RemoveSome(*tree, entries);

  absl::StatusOr<IdTree::PositionIndependentIdTree> pit = tree->Compact();
  ASSERT_THAT(pit, IsOk());
  EXPECT_EQ(pit->buffer.size(), FullL::CompactedLen(live));
  IdTreeMetadata dest = Place<IdTree>(storage, *pit);
  EXPECT_EQ(dest.levels, FullL::CompactedLevels(live));
  absl::StatusOr<IdTree> copy = CreateTree<IdTree>(dest, storage);
  ASSERT_THAT(copy, IsOk());
  for (uint32_t id = 0; id <= entries + 1; ++id)
    ASSERT_EQ(copy->Get(id), tree->Get(id)) << "id " << id;
}

TEST(IdTreeFullSizeTest, RemoveFromOverflowShiftsEntries) {
  using FullL = Layout<IdTree>;
  FakeStorage storage(FullL::StorageLen());
  IdTreeMetadata meta = NewMetadata();
  absl::StatusOr<IdTree> tree = CreateTree<IdTree>(meta, storage);
  ASSERT_THAT(tree, IsOk());
  // A full overflow page, no tree yet.
  const uint32_t entries = FullL::kTo2 - 1;
  for (uint32_t id = 1; id <= entries; ++id) ASSERT_THAT(tree->Add(ValueOf(id)), IsOk());

  // First, middle and last entries.
  const std::vector<uint32_t> removed = {1, entries / 2, entries};
  for (uint32_t id : removed) ASSERT_THAT(tree->Remove(id), IsOk());
  auto is_removed = [&](uint32_t id) {
    return std::find(removed.begin(), removed.end(), id) != removed.end();
  };
  for (uint32_t id = 1; id <= entries; ++id)
    ASSERT_EQ(tree->Get(id), is_removed(id) ? 0 : ValueOf(id)) << id;

  std::vector<uint32_t> scanned;
  tree->Scan([&](std::span<const uint32_t> ids, std::span<const uint32_t> vals) {
    for (size_t i = 0; i < ids.size(); ++i) {
      EXPECT_EQ(vals[i], ValueOf(ids[i]));
      scanned.push_back(ids[i]);
    }
    return true;
  });
  ASSERT_EQ(scanned.size(), entries - removed.size());
  EXPECT_TRUE(std::is_sorted(scanned.begin(), scanned.end()));

  // The freed slots are re-used before growing to 2 levels.
  const uint32_t last_in_overflow = entries + removed.size();
  for (uint32_t id = entries + 1; id <= last_in_overflow; ++id) {
    ASSERT_THAT(tree->Add(ValueOf(id)), IsOkAndHolds(id));
    ASSERT_EQ(meta.levels, 0);
  }
  ASSERT_THAT(tree->Add(ValueOf(last_in_overflow + 1)), IsOk());
  EXPECT_EQ(meta.levels, 2);
  for (uint32_t id = 1; id <= last_in_overflow + 1; ++id) {
    ASSERT_EQ(tree->Get(id), is_removed(id) ? 0 : ValueOf(id)) << id;
  }
}

// Overflow lookups bisect cache lines (only with the full-size configuration, see the `IdTree`
// static_assert).
TEST(IdTreeFullSizeTest, GetInOverflowPage) {
  using FullL = Layout<IdTree>;
  constexpr uint32_t kLineKeys = IdTree::kBlockAlign / sizeof(uint32_t);
  FakeStorage storage(FullL::StorageLen());
  IdTreeMetadata meta = NewMetadata();
  absl::StatusOr<IdTree> tree = CreateTree<IdTree>(meta, storage);
  ASSERT_THAT(tree, IsOk());

  // Every fill level, so the last id lands at every position of every cache line.
  for (uint32_t entries = 1; entries <= IdTree::kOverflowEntries; ++entries) {
    ASSERT_THAT(tree->Add(ValueOf(entries)), IsOkAndHolds(entries));
    for (uint32_t id = 1; id <= entries; ++id)
      ASSERT_EQ(tree->Get(id), ValueOf(id)) << id << " of " << entries;
    ASSERT_EQ(tree->Get(entries + 1), 0u) << entries;
  }
  ASSERT_EQ(meta.levels, 0);
  EXPECT_EQ(tree->Get(0), 0u);

  // Removing the first id of every line shifts the following ones across line boundaries.
  auto is_removed = [&](uint32_t id) { return (id - 1) % kLineKeys == 0; };
  for (uint32_t id = 1; id <= IdTree::kOverflowEntries; id += kLineKeys)
    ASSERT_THAT(tree->Remove(id), IsOk());
  for (uint32_t id = 1; id <= IdTree::kOverflowEntries + 1; ++id) {
    ASSERT_EQ(tree->Get(id), is_removed(id) || id > IdTree::kOverflowEntries ? 0 : ValueOf(id))
        << id;
  }
}

TEST(IdTreeFullSizeTest, FillsToMaxEntries) {
  using FullL = Layout<IdTree>;
  FakeStorage storage(FullL::StorageLen());
  IdTreeMetadata meta = NewMetadata();
  absl::StatusOr<IdTree> tree = CreateTree<IdTree>(meta, storage);
  ASSERT_THAT(tree, IsOk());

  std::vector<std::pair<uint32_t, int>> transitions;
  for (uint32_t id = 1; id <= IdTree::kMaxEntries; ++id) {
    const int levels = meta.levels;
    ASSERT_THAT(tree->Add(ValueOf(id)), IsOkAndHolds(id));
    if (meta.levels != levels) transitions.emplace_back(id, meta.levels);
  }
  EXPECT_THAT(tree->Add(1), StatusIs(absl::StatusCode::kResourceExhausted));
  EXPECT_THAT(transitions, ElementsAre(std::pair<uint32_t, int>{FullL::kTo2, 2},
                                       std::pair<uint32_t, int>{FullL::kTo3, 3},
                                       std::pair<uint32_t, int>{FullL::kTo4, 4}));

  for (uint32_t id = 1; id <= IdTree::kMaxEntries; ++id)
    ASSERT_EQ(tree->Get(id), ValueOf(id)) << id;
  size_t scanned = 0;
  uint32_t last = 0;
  tree->Scan([&](std::span<const uint32_t> ids, std::span<const uint32_t>) {
    for (uint32_t id : ids) {
      EXPECT_EQ(id, last + 1);
      last = id;
    }
    scanned += ids.size();
    return true;
  });
  EXPECT_EQ(scanned, IdTree::kMaxEntries);
}

}  // namespace
}  // namespace poorberg::storage
