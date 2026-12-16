#include "idtree.h"

#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "absl/log/check.h"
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
      : buf_(static_cast<char*>(std::aligned_alloc(kBaseAlign, AlignUp(capacity, kBaseAlign))), &std::free),
        capacity_(capacity) {
    CHECK(buf_ != nullptr);
    std::memset(buf_.get(), 0xAB, capacity);
  }

  absl::StatusOr<char*> Read(size_t at, size_t len) const override {
    if (at == 0 || at > used_ || len > used_ - at) return absl::OutOfRangeError(absl::StrCat("read at ", at));
    return buf_.get() + at;
  }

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

  // Enough for a full tree: one block per subtree, the 4 level top block and the garbage 3 level top block.
  // Assumes blocks are not aligned to more than `kBaseAlign`.
  static size_t StorageLen() {
    const size_t blocks = T::kMaxEntries / kBlock + 3;
    return FakeStorage::kBaseAlign + (blocks + 1) * (T::kBlockLen + T::kOverflowPageLen + FakeStorage::kBaseAlign);
  }
};

using Tree = IdTreeForTest;
using L = Layout<Tree>;
constexpr size_t kMax = Tree::kMaxEntries;
static_assert(kMax < 1000, "IdTreeForTest must stay small enough to check every entry after every Add");

uint32_t ValueOf(uint32_t id) { return 1000 + id; }

IdTreeMetadata NewMetadata() {
  return IdTreeMetadata{.ovrflw_ptr = 0, .node_ptr = 0, .next_id = 1, .id = 7, .levels = 0, .flags = 0};
}

class IdTreeTest : public ::testing::Test {
 protected:
  void Reset() {
    storage_ = FakeStorage(L::StorageLen());
    meta_ = NewMetadata();
  }

  Tree CreateOrDie() {
    absl::StatusOr<Tree> tree = Tree::Create(meta_, storage_);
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
  EXPECT_THAT(Tree::Create(meta, storage_), StatusIs(absl::StatusCode::kDataLoss));
  meta = meta_;
  meta.next_id = 0;
  EXPECT_THAT(Tree::Create(meta, storage_), StatusIs(absl::StatusCode::kDataLoss));
  meta = meta_;
  meta.levels = 2;
  EXPECT_THAT(Tree::Create(meta, storage_), StatusIs(absl::StatusCode::kDataLoss));
  // A tree with entries must already have an overflow page.
  meta = meta_;
  meta.next_id = 2;
  EXPECT_THAT(Tree::Create(meta, storage_), StatusIs(absl::StatusCode::kDataLoss));
  meta = meta_;
  meta.ovrflw_ptr = L::StorageLen();
  EXPECT_THAT(Tree::Create(meta, storage_), StatusIs(absl::StatusCode::kOutOfRange));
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
  constexpr uint32_t kRemoveEvery = 5;
  constexpr uint32_t kUpdateEvery = 3;
  // One size per layout, with and without entries in the overflow page.
  for (size_t entries : {L::kOvf, size_t{L::kTo2}, size_t{L::kTo3 - 1}, size_t{L::kFirstLazyChunk},
                         size_t{L::kTo4 - 1}, size_t{L::kFirstLazySubtree}, kMax}) {
    SCOPED_TRACE(absl::StrCat("entries ", entries));
    Reset();
    Tree tree = CreateWithEntries(entries);
    for (uint32_t id = 1; id <= entries; ++id) {
      if (id % kRemoveEvery == 0) {
        ASSERT_THAT(tree.Remove(id), IsOk());
      } else if (id % kUpdateEvery == 0) {
        ASSERT_THAT(tree.Update(id, 7 * id), IsOk());
      }
    }
    for (uint32_t id = 1; id <= entries; ++id) {
      const uint32_t expected = id % kRemoveEvery == 0 ? 0 : id % kUpdateEvery == 0 ? 7 * id : ValueOf(id);
      ASSERT_EQ(tree.Get(id), expected) << "id " << id;
    }
    // Removed ids are still scanned, with a zero value.
    EXPECT_EQ(ScanAll(tree).ids.size(), entries);
    EXPECT_THAT(tree.Update(0, 1), StatusIs(absl::StatusCode::kNotFound));
    EXPECT_THAT(tree.Update(entries + 1, 1), StatusIs(absl::StatusCode::kNotFound));
    if (entries >= kRemoveEvery) {
      EXPECT_THAT(tree.Remove(kRemoveEvery), StatusIs(absl::StatusCode::kNotFound));
      EXPECT_THAT(tree.Update(kRemoveEvery, 1), StatusIs(absl::StatusCode::kNotFound));
    }
  }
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
  EXPECT_EQ(tree.DebugString(),
            absl::StrCat("IdTree id=7 levels=2 next_id=6\n"
                         "  block@", meta_.node_ptr, " keys=[4]\n"
                         "    {1:1001 2:0 3:1003}\n"
                         "    {4:1004 5:1005}\n"
                         "  overflow@", meta_.ovrflw_ptr, " {}\n"));
}

TEST(IdTreeFullSizeTest, FillsToMaxEntries) {
  using FullL = Layout<IdTree>;
  FakeStorage storage(FullL::StorageLen());
  IdTreeMetadata meta = NewMetadata();
  absl::StatusOr<IdTree> tree = IdTree::Create(meta, storage);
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

  for (uint32_t id = 1; id <= IdTree::kMaxEntries; ++id) ASSERT_EQ(tree->Get(id), ValueOf(id)) << id;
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
