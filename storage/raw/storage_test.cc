#include "raw/storage.h"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "absl/log/check.h"
#include "absl/status/status_matchers.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace poorberg::storage {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::IsEmpty;
using ::testing::Pair;
using ::testing::UnorderedElementsAre;

const std::string kPrices = "prices";
const std::string kTrades = "trades";
const std::string kQuotes = "quotes";
const std::string kFirstBlob = "first blob";
const std::string kSecondBlob = "second blob";
constexpr uint32_t kRemoveEvery = 5;

// The tree ids stored in the closed file at `path`.
struct TreeIds {
  std::map<std::string, uint32_t> ids;
  uint32_t next = 0;
  bool operator==(const TreeIds&) const = default;
};

TreeIds ReadTreeIds(const std::string& path) {
  // The `MemoryIdTreeTable` is the first blob of the file, right after the `MmapFileHeader`.
  std::ifstream file(path, std::ios::binary);
  MemoryIdTreeTable header;
  file.seekg(sizeof(MmapFileHeader));
  file.read(reinterpret_cast<char*>(&header), sizeof(header));
  std::vector<char> blob(header.total_blob_len);
  file.seekg(sizeof(MmapFileHeader));
  file.read(blob.data(), blob.size());
  CHECK(file) << "cannot read the idtree table of " << path;
  absl::StatusOr<IdTreeTable> table = ReadIdTreeTableFrom(blob.data());
  CHECK_OK(table.status());
  TreeIds result{.ids = {}, .next = header.next_tree_id};
  for (const auto& [name, id] : table->TableNames()) result.ids.emplace(name, id);
  return result;
}

class StorageTest : public ::testing::Test {
 protected:
  void SetUp() override {
    char tmpl[] = "/dev/shm/storage_test_XXXXXX";
    ASSERT_NE(mkdtemp(tmpl), nullptr);
    dir_ = tmpl;
    path_ = dir_ + "/data";
  }
  void TearDown() override { std::filesystem::remove_all(dir_); }

  RawStorage OpenOrDie() {
    absl::StatusOr<RawStorage> storage = RawStorage::Create(path_);
    CHECK_OK(storage.status());
    return std::move(*storage);
  }

  // Creates a new file with `names` trees.
  RawStorage CreateOrDie(const std::vector<std::string>& names) {
    RawStorage storage = OpenOrDie();
    {
      MmapHandle::Scope scope = storage.WriteScope(false);
      CHECK_OK(UnsafeRawStorage::From(storage).CreateIdTrees(names, true));
    }
    return storage;
  }

  static IdTreeReader TreeOf(const RawStorage& storage, absl::string_view name) {
    absl::StatusOr<IdTreeReader> tree = storage.GetByName(name);
    CHECK_OK(tree.status());
    return *tree;
  }

  static uint32_t Write(RawStorage& storage, const IdTreeReader& tree, const std::string& blob) {
    absl::StatusOr<uint32_t> id = storage.InsertBlob(tree, blob.data(), blob.size());
    CHECK_OK(id.status());
    return *id;
  }

  static std::string Read(const RawStorage& storage, const IdTreeReader& tree, uint32_t id,
                          size_t len) {
    const char* const blob = storage.ReadBlob(tree, id);
    CHECK(blob != nullptr) << "id " << id;
    return std::string(blob, len);
  }

  std::string dir_;
  std::string path_;
};

TEST_F(StorageTest, NewFileHasNoTrees) {
  RawStorage raw = OpenOrDie();
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.WriteScope(false);
  EXPECT_THAT(storage.GetByName(kPrices), StatusIs(absl::StatusCode::kNotFound));
  EXPECT_THAT(storage.DeleteIdTrees({kPrices}), StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(StorageTest, CreateIdTreesChecksNewFile) {
  RawStorage raw = OpenOrDie();
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.WriteScope(false);
  EXPECT_THAT(storage.CreateIdTrees({kPrices}, false),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  ASSERT_THAT(storage.CreateIdTrees({kPrices}, true), IsOk());
  EXPECT_THAT(storage.CreateIdTrees({kTrades}, true),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  EXPECT_THAT(storage.GetByName(kTrades), StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(StorageTest, InvalidNamesLeaveTheFileEmpty) {
  RawStorage raw = OpenOrDie();
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.WriteScope(false);
  EXPECT_THAT(storage.CreateIdTrees({kPrices, kPrices}, true),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(storage.CreateIdTrees({kPrices}, false),
              StatusIs(absl::StatusCode::kFailedPrecondition));
}

TEST_F(StorageTest, WritesAndReadsBlobs) {
  RawStorage raw = CreateOrDie({kPrices, kTrades});
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.WriteScope(false);
  const IdTreeReader prices = TreeOf(storage, kPrices);
  const IdTreeReader trades = TreeOf(storage, kTrades);

  const uint32_t first = Write(storage, prices, kFirstBlob);
  const uint32_t second = Write(storage, prices, kSecondBlob);
  EXPECT_EQ(second, first + 1);
  EXPECT_EQ(Read(storage, prices, first, kFirstBlob.size()), kFirstBlob);
  EXPECT_EQ(Read(storage, prices, second, kSecondBlob.size()), kSecondBlob);

  // Trees have independent ids.
  EXPECT_EQ(Write(storage, trades, kSecondBlob), first);
  EXPECT_EQ(Read(storage, trades, first, kSecondBlob.size()), kSecondBlob);

  // Readers of the same tree share it.
  EXPECT_EQ(Read(storage, TreeOf(storage, kPrices), second, kSecondBlob.size()), kSecondBlob);

  EXPECT_EQ(storage.ReadBlob(prices, second + 1), nullptr);
  EXPECT_THAT(storage.InsertBlob(prices, kFirstBlob.data(), 0),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST_F(StorageTest, AllocatesKeys) {
  // Leaves a gap after the first blob.
  constexpr uint32_t kKey = 10;
  {
    RawStorage raw = CreateOrDie({kPrices});
    UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
    MmapHandle::Scope scope = storage.WriteScope(false);
    const IdTreeReader prices = TreeOf(storage, kPrices);
    const uint32_t first = Write(storage, prices, kFirstBlob);
    const char* const next_free = storage.ReadBlob(prices, first) + kFirstBlob.size();
    ASSERT_THAT(storage.AllocateKey(prices, kKey), IsOk());
    EXPECT_THAT(storage.AllocateKey(prices, kKey), IsOk());
    // Skipped keys are lost.
    EXPECT_THAT(storage.AllocateKey(prices, kKey - 1),
                StatusIs(absl::StatusCode::kInvalidArgument));
    for (uint32_t id = first + 1; id <= kKey; ++id) {
      EXPECT_EQ(storage.ReadBlob(prices, id), nullptr) << "id " << id;
    }
    EXPECT_THAT(storage.UpdateBlob(prices, kKey - 1, kSecondBlob.data(), kSecondBlob.size(), 0),
                StatusIs(absl::StatusCode::kNotFound));

    // No space was used until now. There is no old blob so its length is ignored.
    ASSERT_THAT(
        storage.UpdateBlob(prices, kKey, kSecondBlob.data(), kSecondBlob.size(), kFirstBlob.size()),
        IsOk());
    EXPECT_EQ(storage.ReadBlob(prices, kKey), next_free);
    // Allocating a key again keeps its blob.
    ASSERT_THAT(storage.AllocateKey(prices, kKey), IsOk());
    EXPECT_EQ(Read(storage, prices, kKey, kSecondBlob.size()), kSecondBlob);
    EXPECT_EQ(Read(storage, prices, first, kFirstBlob.size()), kFirstBlob);
    ASSERT_THAT(storage.AllocateKey(prices, kKey + 1), IsOk());
  }
  // The keys are persisted, `InsertBlob` keeps going after the largest one.
  RawStorage raw = OpenOrDie();
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.WriteScope(false);
  const IdTreeReader prices = TreeOf(storage, kPrices);
  EXPECT_EQ(Read(storage, prices, kKey, kSecondBlob.size()), kSecondBlob);
  EXPECT_EQ(Write(storage, prices, kSecondBlob), kKey + 2);
  ASSERT_THAT(storage.UpdateBlob(prices, kKey + 1, kFirstBlob.data(), kFirstBlob.size(), 0),
              IsOk());
  EXPECT_EQ(Read(storage, prices, kKey + 1, kFirstBlob.size()), kFirstBlob);
}

TEST_F(StorageTest, AllocatesNextKey) {
  RawStorage raw = CreateOrDie({kPrices});
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.WriteScope(false);
  const IdTreeReader prices = TreeOf(storage, kPrices);
  const uint32_t first = Write(storage, prices, kFirstBlob);
  ASSERT_THAT(storage.AllocateKey(prices), IsOkAndHolds(first + 1));
  ASSERT_THAT(storage.AllocateKey(prices), IsOkAndHolds(first + 2));
  EXPECT_EQ(storage.ReadBlob(prices, first + 1), nullptr);
  EXPECT_EQ(Write(storage, prices, kFirstBlob), first + 3);

  ASSERT_THAT(storage.UpdateBlob(prices, first + 1, kSecondBlob.data(), kSecondBlob.size(), 0),
              IsOk());
  EXPECT_EQ(Read(storage, prices, first + 1, kSecondBlob.size()), kSecondBlob);
  EXPECT_EQ(storage.ReadBlob(prices, first + 2), nullptr);

  // Continues after a caller chosen key.
  constexpr uint32_t kKey = 10;
  ASSERT_THAT(storage.AllocateKey(prices, kKey), IsOk());
  EXPECT_THAT(storage.AllocateKey(prices), IsOkAndHolds(kKey + 1));
}

TEST_F(StorageTest, UpdatesBlobs) {
  RawStorage raw = CreateOrDie({kPrices});
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.WriteScope(false);
  const IdTreeReader prices = TreeOf(storage, kPrices);
  const uint32_t first = Write(storage, prices, kFirstBlob);
  const uint32_t second = Write(storage, prices, kSecondBlob);
  const char* const old_blob = storage.ReadBlob(prices, first);

  ASSERT_THAT(
      storage.UpdateBlob(prices, first, kSecondBlob.data(), kSecondBlob.size(), kFirstBlob.size()),
      IsOk());
  EXPECT_EQ(Read(storage, prices, first, kSecondBlob.size()), kSecondBlob);
  EXPECT_EQ(Read(storage, prices, second, kSecondBlob.size()), kSecondBlob);
  // The old blob is cleared, its space is re-used by the next blob that fits.
  EXPECT_NE(storage.ReadBlob(prices, first), old_blob);
  EXPECT_EQ(storage.ReadBlob(prices, Write(storage, prices, kFirstBlob)), old_blob);
}

TEST_F(StorageTest, UpdateBlobErrorsLeaveTheTreeUnchanged) {
  RawStorage raw = CreateOrDie({kPrices});
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.WriteScope(false);
  const IdTreeReader prices = TreeOf(storage, kPrices);
  const uint32_t first = Write(storage, prices, kFirstBlob);
  const char* const next_free = storage.ReadBlob(prices, first) + kFirstBlob.size();

  EXPECT_THAT(storage.UpdateBlob(prices, first + 1, kSecondBlob.data(), kSecondBlob.size(),
                                 kFirstBlob.size()),
              StatusIs(absl::StatusCode::kNotFound));
  EXPECT_THAT(storage.UpdateBlob(prices, first, kSecondBlob.data(), 0, kFirstBlob.size()),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_EQ(Read(storage, prices, first, kFirstBlob.size()), kFirstBlob);
  // No blob was left behind.
  EXPECT_EQ(storage.ReadBlob(prices, Write(storage, prices, kSecondBlob)), next_free);
}

TEST_F(StorageTest, PersistsAcrossReopen) {
  uint32_t id = 0;
  {
    RawStorage raw = CreateOrDie({kPrices});
    UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
    MmapHandle::Scope scope = storage.WriteScope(false);
    id = Write(storage, TreeOf(storage, kPrices), kFirstBlob);
  }
  RawStorage raw = OpenOrDie();
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.WriteScope(false);
  const IdTreeReader prices = TreeOf(storage, kPrices);
  EXPECT_EQ(Read(storage, prices, id, kFirstBlob.size()), kFirstBlob);
  EXPECT_THAT(storage.InsertBlob(prices, kSecondBlob.data(), kSecondBlob.size()),
              IsOkAndHolds(id + 1));
}

TEST_F(StorageTest, AddsTreesToExistingFile) {
  RawStorage raw = CreateOrDie({kPrices});
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.WriteScope(false);
  const uint32_t id = Write(storage, TreeOf(storage, kPrices), kFirstBlob);

  ASSERT_THAT(storage.CreateIdTrees({kTrades}, false), IsOk());
  EXPECT_EQ(Read(storage, TreeOf(storage, kPrices), id, kFirstBlob.size()), kFirstBlob);
  const IdTreeReader trades = TreeOf(storage, kTrades);
  EXPECT_EQ(Read(storage, trades, Write(storage, trades, kSecondBlob), kSecondBlob.size()),
            kSecondBlob);

  // Nothing is added if one of the names is taken.
  EXPECT_THAT(storage.CreateIdTrees({kQuotes, kPrices}, false),
              StatusIs(absl::StatusCode::kAlreadyExists));
  EXPECT_THAT(storage.GetByName(kQuotes), StatusIs(absl::StatusCode::kNotFound));
  ASSERT_THAT(storage.CreateIdTrees({}, false), IsOk());
}

TEST_F(StorageTest, NewTableHasRoomForMoreTrees) {
  // Without extra space, a table holding the first name would be too small for the second one.
  const std::string first(MemoryIdTreeTable::kMinSize / 2, 'a');
  const std::string second(MemoryIdTreeTable::kMinSize / 2, 'b');
  RawStorage raw = CreateOrDie({first});
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.WriteScope(false);
  ASSERT_THAT(storage.CreateIdTrees({second}, false), IsOk());
  EXPECT_THAT(storage.GetByName(second), IsOk());
}

TEST_F(StorageTest, FullTableIsFailedPrecondition) {
  RawStorage raw = CreateOrDie({kPrices});
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.WriteScope(false);
  const std::string too_long(MemoryIdTreeTable::kMinSize, 'a');
  EXPECT_THAT(storage.CreateIdTrees({too_long}, false),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  EXPECT_THAT(storage.GetByName(kPrices), IsOk());
}

TEST_F(StorageTest, DeletesTrees) {
  uint32_t id = 0;
  {
    RawStorage raw = CreateOrDie({kPrices, kTrades});
    UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
    MmapHandle::Scope scope = storage.WriteScope(false);
    Write(storage, TreeOf(storage, kPrices), kFirstBlob);
    id = Write(storage, TreeOf(storage, kTrades), kSecondBlob);

    ASSERT_THAT(storage.DeleteIdTrees({kPrices}), IsOk());
    EXPECT_THAT(storage.GetByName(kPrices), StatusIs(absl::StatusCode::kNotFound));
    EXPECT_EQ(Read(storage, TreeOf(storage, kTrades), id, kSecondBlob.size()), kSecondBlob);

    // Nothing is deleted if one of the trees does not exist.
    EXPECT_THAT(storage.DeleteIdTrees({kTrades, kPrices}), StatusIs(absl::StatusCode::kNotFound));
    EXPECT_THAT(storage.GetByName(kTrades), IsOk());
  }
  RawStorage raw = OpenOrDie();
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.WriteScope(false);
  EXPECT_THAT(storage.GetByName(kPrices), StatusIs(absl::StatusCode::kNotFound));
  EXPECT_EQ(Read(storage, TreeOf(storage, kTrades), id, kSecondBlob.size()), kSecondBlob);
}

TEST_F(StorageTest, TreeIdsAreStable) {
  {
    RawStorage raw = CreateOrDie({kPrices, kTrades});
    UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
    MmapHandle::Scope scope = storage.WriteScope(false);
    ASSERT_THAT(storage.DeleteIdTrees({kTrades}), IsOk());
  }
  const TreeIds created = ReadTreeIds(path_);
  EXPECT_THAT(created.ids, UnorderedElementsAre(Pair(kPrices, 1)));
  {
    // The id of the deleted tree, the largest one, is not re-used, even after a reopen.
    RawStorage raw = OpenOrDie();
    UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
    MmapHandle::Scope scope = storage.WriteScope(false);
    ASSERT_THAT(storage.CreateIdTrees({kQuotes}, false), IsOk());
    ASSERT_THAT(storage.DeleteIdTrees({kPrices, kQuotes}), IsOk());
    ASSERT_THAT(storage.CreateIdTrees({kTrades}, false), IsOk());
  }
  const TreeIds recreated = ReadTreeIds(path_);
  EXPECT_THAT(recreated.ids, UnorderedElementsAre(Pair(kTrades, created.next + 1)));
  EXPECT_EQ(recreated.next, created.next + 2);
}

TEST_F(StorageTest, ScansGrownTreeWithRemovedValues) {
  RawStorage raw = CreateOrDie({kPrices});
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.WriteScope(false);
  IdTreeReader prices = TreeOf(storage, kPrices);
  // Enough blobs to outgrow the overflow page.
  const uint32_t count = IdTree::kOverflowEntries + IdTree::kNodeEntries;
  for (uint32_t i = 1; i <= count; ++i) {
    ASSERT_THAT(storage.InsertBlob(prices, reinterpret_cast<const char*>(&i), sizeof(i)),
                IsOkAndHolds(i));
  }
  for (uint32_t id = kRemoveEvery; id <= count; id += kRemoveEvery) {
    ASSERT_THAT(IdTree::From(prices).RemoveValue(id), IsOk());
  }

  uint32_t expected = 1;
  storage.Scan(prices, [&](std::span<const uint32_t> ids, std::span<char* const> blobs) {
    EXPECT_EQ(ids.size(), blobs.size());
    for (size_t i = 0; i < ids.size(); ++i, ++expected) {
      EXPECT_EQ(ids[i], expected);
      if (expected % kRemoveEvery == 0) {
        EXPECT_EQ(blobs[i], nullptr) << "id " << expected;
        continue;
      }
      uint32_t value = 0;
      std::memcpy(&value, blobs[i], sizeof(value));
      EXPECT_EQ(value, expected);
    }
    return true;
  });
  EXPECT_EQ(expected, count + 1);

  int calls = 0;
  storage.Scan(prices,
               [&](std::span<const uint32_t>, std::span<char* const>) { return ++calls, false; });
  EXPECT_EQ(calls, 1);
}

TEST_F(StorageTest, ScansEmptyTree) {
  RawStorage raw = CreateOrDie({kPrices});
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.ReadScope();
  std::vector<uint32_t> scanned;
  storage.Scan(TreeOf(storage, kPrices),
               [&](std::span<const uint32_t> ids, std::span<char* const> blobs) {
                 for (size_t i = 0; i < ids.size(); ++i) {
                   if (blobs[i] != nullptr) scanned.push_back(ids[i]);
                 }
                 return true;
               });
  EXPECT_THAT(scanned, IsEmpty());
}

TEST_F(StorageTest, CloseTwiceIsFailedPrecondition) {
  RawStorage raw = CreateOrDie({kPrices});
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  ASSERT_THAT(storage.Close(), IsOk());
  EXPECT_THAT(storage.Close(), StatusIs(absl::StatusCode::kFailedPrecondition));
}

}  // namespace
}  // namespace poorberg::storage
