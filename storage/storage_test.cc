#include "storage.h"

#include <cstdlib>
#include <cstring>
#include <filesystem>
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

const std::string kPrices = "prices";
const std::string kTrades = "trades";
const std::string kQuotes = "quotes";
const std::string kFirstBlob = "first blob";
const std::string kSecondBlob = "second blob";
constexpr uint32_t kRemoveEvery = 5;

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

  static uint32_t IdOf(const RawStorage& storage, absl::string_view name) {
    absl::StatusOr<uint32_t> id = storage.GetByName(name);
    CHECK_OK(id.status());
    return *id;
  }

  static uint32_t Write(RawStorage& storage, uint32_t tree_id, const std::string& blob) {
    absl::StatusOr<uint32_t> id = storage.WriteBlob(tree_id, blob.data(), blob.size());
    CHECK_OK(id.status());
    return *id;
  }

  static std::string Read(const RawStorage& storage, uint32_t tree_id, uint32_t id, size_t len) {
    absl::StatusOr<char*> blob = storage.ReadBlob(tree_id, id);
    CHECK_OK(blob.status());
    return std::string(*blob, len);
  }

  std::string dir_;
  std::string path_;
};

TEST_F(StorageTest, NewFileHasNoTrees) {
  RawStorage raw = OpenOrDie();
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.WriteScope(false);
  EXPECT_THAT(storage.GetByName(kPrices), StatusIs(absl::StatusCode::kNotFound));
  const uint32_t tree_id = 1;
  EXPECT_THAT(storage.ReadBlob(tree_id, 1), StatusIs(absl::StatusCode::kNotFound));
  EXPECT_THAT(storage.WriteBlob(tree_id, kFirstBlob.data(), kFirstBlob.size()),
              StatusIs(absl::StatusCode::kNotFound));
  EXPECT_THAT(storage.GetIdTree(tree_id), StatusIs(absl::StatusCode::kNotFound));
  EXPECT_THAT(storage.DeleteIdTrees({tree_id}), StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(StorageTest, CreateIdTreesChecksNewFile) {
  RawStorage raw = OpenOrDie();
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.WriteScope(false);
  EXPECT_THAT(storage.CreateIdTrees({kPrices}, false), StatusIs(absl::StatusCode::kFailedPrecondition));
  ASSERT_THAT(storage.CreateIdTrees({kPrices}, true), IsOk());
  EXPECT_THAT(storage.CreateIdTrees({kTrades}, true), StatusIs(absl::StatusCode::kFailedPrecondition));
  EXPECT_THAT(storage.GetByName(kTrades), StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(StorageTest, InvalidNamesLeaveTheFileEmpty) {
  RawStorage raw = OpenOrDie();
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.WriteScope(false);
  EXPECT_THAT(storage.CreateIdTrees({kPrices, kPrices}, true), StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(storage.CreateIdTrees({kPrices}, false), StatusIs(absl::StatusCode::kFailedPrecondition));
}

TEST_F(StorageTest, WritesAndReadsBlobs) {
  RawStorage raw = CreateOrDie({kPrices, kTrades});
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.WriteScope(false);
  const uint32_t prices = IdOf(storage, kPrices);
  const uint32_t trades = IdOf(storage, kTrades);
  EXPECT_NE(prices, trades);

  const uint32_t first = Write(storage, prices, kFirstBlob);
  const uint32_t second = Write(storage, prices, kSecondBlob);
  EXPECT_EQ(second, first + 1);
  EXPECT_EQ(Read(storage, prices, first, kFirstBlob.size()), kFirstBlob);
  EXPECT_EQ(Read(storage, prices, second, kSecondBlob.size()), kSecondBlob);

  // Trees have independent ids.
  EXPECT_EQ(Write(storage, trades, kSecondBlob), first);
  EXPECT_EQ(Read(storage, trades, first, kSecondBlob.size()), kSecondBlob);

  EXPECT_THAT(storage.ReadBlob(prices, second + 1), StatusIs(absl::StatusCode::kNotFound));
  EXPECT_THAT(storage.ReadBlob(std::max(prices, trades) + 1, first), StatusIs(absl::StatusCode::kNotFound));
  EXPECT_THAT(storage.WriteBlob(prices, kFirstBlob.data(), 0), StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST_F(StorageTest, PersistsAcrossReopen) {
  uint32_t prices = 0;
  uint32_t id = 0;
  {
    RawStorage raw = CreateOrDie({kPrices});
    UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
    MmapHandle::Scope scope = storage.WriteScope(false);
    prices = IdOf(storage, kPrices);
    id = Write(storage, prices, kFirstBlob);
  }
  RawStorage raw = OpenOrDie();
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.WriteScope(false);
  EXPECT_THAT(storage.GetByName(kPrices), IsOkAndHolds(prices));
  EXPECT_EQ(Read(storage, prices, id, kFirstBlob.size()), kFirstBlob);
  EXPECT_THAT(storage.WriteBlob(prices, kSecondBlob.data(), kSecondBlob.size()), IsOkAndHolds(id + 1));
}

TEST_F(StorageTest, AddsTreesToExistingFile) {
  RawStorage raw = CreateOrDie({kPrices});
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.WriteScope(false);
  const uint32_t prices = IdOf(storage, kPrices);
  const uint32_t id = Write(storage, prices, kFirstBlob);

  ASSERT_THAT(storage.CreateIdTrees({kTrades}, false), IsOk());
  EXPECT_THAT(storage.GetByName(kPrices), IsOkAndHolds(prices));
  EXPECT_EQ(Read(storage, prices, id, kFirstBlob.size()), kFirstBlob);
  const uint32_t trades = IdOf(storage, kTrades);
  EXPECT_EQ(Read(storage, trades, Write(storage, trades, kSecondBlob), kSecondBlob.size()), kSecondBlob);

  // Nothing is added if one of the names is taken.
  EXPECT_THAT(storage.CreateIdTrees({kQuotes, kPrices}, false), StatusIs(absl::StatusCode::kAlreadyExists));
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
  EXPECT_THAT(storage.CreateIdTrees({too_long}, false), StatusIs(absl::StatusCode::kFailedPrecondition));
  EXPECT_THAT(storage.GetByName(kPrices), IsOk());
}

TEST_F(StorageTest, DeletesTrees) {
  uint32_t trades = 0;
  uint32_t id = 0;
  {
    RawStorage raw = CreateOrDie({kPrices, kTrades});
    UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
    MmapHandle::Scope scope = storage.WriteScope(false);
    const uint32_t prices = IdOf(storage, kPrices);
    trades = IdOf(storage, kTrades);
    Write(storage, prices, kFirstBlob);
    id = Write(storage, trades, kSecondBlob);

    ASSERT_THAT(storage.DeleteIdTrees({prices}), IsOk());
    EXPECT_THAT(storage.GetByName(kPrices), StatusIs(absl::StatusCode::kNotFound));
    EXPECT_THAT(storage.ReadBlob(prices, id), StatusIs(absl::StatusCode::kNotFound));
    EXPECT_EQ(Read(storage, trades, id, kSecondBlob.size()), kSecondBlob);

    // Nothing is deleted if one of the trees does not exist.
    EXPECT_THAT(storage.DeleteIdTrees({trades, prices}), StatusIs(absl::StatusCode::kNotFound));
    EXPECT_THAT(storage.GetByName(kTrades), IsOkAndHolds(trades));
  }
  RawStorage raw = OpenOrDie();
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.WriteScope(false);
  EXPECT_THAT(storage.GetByName(kPrices), StatusIs(absl::StatusCode::kNotFound));
  EXPECT_EQ(Read(storage, trades, id, kSecondBlob.size()), kSecondBlob);
}

TEST_F(StorageTest, ScansGrownTreeWithRemovedIds) {
  RawStorage raw = CreateOrDie({kPrices});
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.WriteScope(false);
  const uint32_t prices = IdOf(storage, kPrices);
  // Enough blobs to outgrow the overflow page, so removed ids keep their slot.
  const uint32_t count = IdTree::kOverflowEntries + IdTree::kNodeEntries;
  for (uint32_t i = 1; i <= count; ++i) {
    ASSERT_THAT(storage.WriteBlob(prices, reinterpret_cast<const char*>(&i), sizeof(i)), IsOkAndHolds(i));
  }
  absl::StatusOr<IdTree> tree = storage.GetIdTree(prices);
  ASSERT_THAT(tree, IsOk());
  for (uint32_t id = kRemoveEvery; id <= count; id += kRemoveEvery) ASSERT_THAT(tree->Remove(id), IsOk());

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
  storage.Scan(prices, [&](std::span<const uint32_t>, std::span<char* const>) { return ++calls, false; });
  EXPECT_EQ(calls, 1);
}

TEST_F(StorageTest, ScansEmptyTree) {
  RawStorage raw = CreateOrDie({kPrices});
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  MmapHandle::Scope scope = storage.ReadScope();
  std::vector<uint32_t> scanned;
  storage.Scan(IdOf(storage, kPrices), [&](std::span<const uint32_t> ids, std::span<char* const> blobs) {
    for (size_t i = 0; i < ids.size(); ++i) {
      if (blobs[i] != nullptr) scanned.push_back(ids[i]);
    }
    return true;
  });
  EXPECT_THAT(scanned, IsEmpty());
}

TEST_F(StorageTest, ScanPanicsOnUnknownTree) {
  RawStorage raw = CreateOrDie({kPrices});
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  const uint32_t unknown = IdOf(storage, kPrices) + 1;
  MmapHandle::Scope scope = storage.ReadScope();
  EXPECT_DEATH(storage.Scan(unknown, [](std::span<const uint32_t>, std::span<char* const>) { return true; }),
               "not found");
}

TEST_F(StorageTest, CloseTwiceIsFailedPrecondition) {
  RawStorage raw = CreateOrDie({kPrices});
  UnsafeRawStorage& storage = UnsafeRawStorage::From(raw);
  ASSERT_THAT(storage.Close(), IsOk());
  EXPECT_THAT(storage.Close(), StatusIs(absl::StatusCode::kFailedPrecondition));
}

}  // namespace
}  // namespace poorberg::storage
