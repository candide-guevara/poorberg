#include "raw/compaction.h"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <string>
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
using ::testing::ElementsAreArray;
using ::testing::IsEmpty;
using ::testing::Pair;
using ::testing::UnorderedElementsAre;

const std::string kPrices = "prices";
const std::string kTrades = "trades";
const std::string kQuotes = "quotes";
constexpr uint32_t kRemoveEvery = 5;

// Blobs are null terminated strings.
class StringLen final : public BlobLen {
 public:
  absl::StatusOr<size_t> Len(uint32_t, char* blob) override {
    ++calls_;
    if (error_.has_value()) return *error_;
    if (len_.has_value()) return *len_;
    return std::strlen(blob) + 1;
  }

  void set_error(std::optional<absl::Status> error) { error_ = std::move(error); }
  void set_len(std::optional<size_t> len) { len_ = len; }
  size_t calls() const { return calls_; }

 private:
  std::optional<absl::Status> error_;
  std::optional<size_t> len_;
  size_t calls_ = 0;
};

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

std::string BlobOf(absl::string_view tree, uint32_t i) {
  return absl::StrCat("blob ", i, " of tree ", tree);
}

class CompactionTest : public ::testing::Test {
 protected:
  void SetUp() override {
    char tmpl[] = "/dev/shm/compaction_test_XXXXXX";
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

  Compaction CompactionOrDie() {
    absl::StatusOr<Compaction> compaction = Compaction::Create(&len_, path_);
    CHECK_OK(compaction.status());
    return std::move(*compaction);
  }

  // Creates `names` trees and writes `count` blobs (see `BlobOf`) in each of them.
  void Populate(const std::vector<std::string>& names, uint32_t count) {
    RawStorage storage = OpenOrDie();
    MmapHandle::Scope scope = storage.WriteScope(false);
    CHECK_OK(UnsafeRawStorage::From(storage).CreateIdTrees(names, true));
    for (const std::string& name : names) {
      const IdTreeReader tree = *storage.GetByName(name);
      for (uint32_t i = 1; i <= count; ++i) {
        const std::string blob = BlobOf(name, i);
        CHECK_OK(storage.InsertBlob(tree, blob.data(), blob.size() + 1));
      }
    }
  }

  // Removes the value of every `kRemoveEvery` id of `name` and returns the other ids.
  std::vector<uint32_t> RemoveSome(const std::string& name, uint32_t count) {
    RawStorage storage = OpenOrDie();
    MmapHandle::Scope scope = storage.WriteScope(false);
    absl::StatusOr<IdTreeReader> tree = storage.GetByName(name);
    CHECK_OK(tree.status());
    std::vector<uint32_t> kept;
    for (uint32_t id = 1; id <= count; ++id) {
      if (id % kRemoveEvery == 0) {
        CHECK_OK(IdTree::From(*tree).RemoveValue(id));
      }
      else {
        kept.push_back(id);
      }
    }
    return kept;
  }

  // Returns the ids scanned in the tree `name` and checks their blobs.
  static std::vector<uint32_t> ScanAndCheck(const RawStorage& storage, const std::string& name) {
    std::vector<uint32_t> scanned;
    absl::StatusOr<IdTreeReader> tree = storage.GetByName(name);
    CHECK_OK(tree.status());
    storage.Scan(*tree, [&](std::span<const uint32_t> ids, std::span<char* const> blobs) {
      for (size_t i = 0; i < ids.size(); ++i) {
        if (blobs[i] == nullptr) continue;
        EXPECT_EQ(std::string(blobs[i]), BlobOf(name, ids[i]));
        scanned.push_back(ids[i]);
      }
      return true;
    });
    return scanned;
  }

  StringLen len_;
  std::string dir_;
  std::string path_;
};

TEST_F(CompactionTest, KeepsTreesAndLiveBlobs) {
  const uint32_t count = 2 * kRemoveEvery;
  Populate({kPrices, kTrades, kQuotes}, count);
  const std::vector<uint32_t> kept = RemoveSome(kPrices, count);
  {
    RawStorage storage = OpenOrDie();
    MmapHandle::Scope scope = storage.WriteScope(false);
    ASSERT_THAT(UnsafeRawStorage::From(storage).DeleteIdTrees({kTrades}), IsOk());
  }

  ASSERT_THAT(CompactionOrDie().Run(), IsOk());
  // Only the live blobs were visited.
  EXPECT_EQ(len_.calls(), kept.size() + count);
  EXPECT_FALSE(std::filesystem::exists(path_ + std::string(K_COMPACTION_SUFFIX)));

  RawStorage storage = OpenOrDie();
  MmapHandle::Scope scope = storage.WriteScope(false);
  EXPECT_THAT(storage.GetByName(kTrades), StatusIs(absl::StatusCode::kNotFound));
  EXPECT_THAT(ScanAndCheck(storage, kPrices), ElementsAreArray(kept));
  EXPECT_EQ(ScanAndCheck(storage, kQuotes).size(), count);
  const IdTreeReader prices = *storage.GetByName(kPrices);
  EXPECT_THAT(storage.ReadBlob(prices, kRemoveEvery), StatusIs(absl::StatusCode::kNotFound));

  // Blob ids are never re-used.
  const std::string blob = BlobOf(kPrices, count + 1);
  EXPECT_THAT(storage.InsertBlob(prices, blob.data(), blob.size() + 1), IsOkAndHolds(count + 1));
}

TEST_F(CompactionTest, KeepsKeysWithoutBlob) {
  Populate({kPrices}, kRemoveEvery);
  RemoveSome(kPrices, kRemoveEvery);
  constexpr uint32_t kKey = 2 * kRemoveEvery;
  {
    RawStorage storage = OpenOrDie();
    MmapHandle::Scope scope = storage.WriteScope(false);
    ASSERT_THAT(storage.AllocateKey(*storage.GetByName(kPrices), kKey), IsOk());
  }

  ASSERT_THAT(CompactionOrDie().Run(), IsOk());
  RawStorage storage = OpenOrDie();
  MmapHandle::Scope scope = storage.WriteScope(false);
  const IdTreeReader prices = *storage.GetByName(kPrices);
  for (uint32_t id : {kRemoveEvery, kKey}) {
    EXPECT_THAT(storage.ReadBlob(prices, id), StatusIs(absl::StatusCode::kNotFound));
    const std::string blob = BlobOf(kPrices, id);
    ASSERT_THAT(
        UnsafeRawStorage::From(storage).UpdateBlob(prices, id, blob.data(), blob.size() + 1, 0),
        IsOk());
    EXPECT_EQ(std::string(*storage.ReadBlob(prices, id)), blob);
  }
}

TEST_F(CompactionTest, KeepsTreeIds) {
  const uint32_t count = 2 * kRemoveEvery;
  Populate({kPrices, kTrades, kQuotes}, count);
  RemoveSome(kTrades, count);
  {
    // Deletes the tree with the largest id: rebuilding the table would give it back.
    RawStorage storage = OpenOrDie();
    MmapHandle::Scope scope = storage.WriteScope(false);
    ASSERT_THAT(UnsafeRawStorage::From(storage).DeleteIdTrees({kQuotes}), IsOk());
  }
  const TreeIds before = ReadTreeIds(path_);

  ASSERT_THAT(CompactionOrDie().Run(), IsOk());
  EXPECT_EQ(ReadTreeIds(path_), before);
  ASSERT_THAT(CompactionOrDie().Run(), IsOk());
  EXPECT_EQ(ReadTreeIds(path_), before);

  {
    RawStorage storage = OpenOrDie();
    MmapHandle::Scope scope = storage.WriteScope(false);
    ASSERT_THAT(UnsafeRawStorage::From(storage).CreateIdTrees({kQuotes}, false), IsOk());
  }
  const TreeIds after = ReadTreeIds(path_);
  EXPECT_EQ(after.ids.at(kQuotes), before.next);
  for (const auto& [name, id] : before.ids) EXPECT_EQ(after.ids.at(name), id) << name;
}

TEST_F(CompactionTest, CompactsGrownTrees) {
  // Enough blobs to outgrow the overflow page.
  const uint32_t count = IdTree::kOverflowEntries + IdTree::kNodeEntries;
  Populate({kPrices}, count);
  const std::vector<uint32_t> kept = RemoveSome(kPrices, count);

  ASSERT_THAT(CompactionOrDie().Run(), IsOk());
  RawStorage storage = OpenOrDie();
  MmapHandle::Scope scope = storage.WriteScope(false);
  EXPECT_THAT(ScanAndCheck(storage, kPrices), ElementsAreArray(kept));
  const IdTreeReader prices = *storage.GetByName(kPrices);
  const std::string blob = BlobOf(kPrices, count + 1);
  EXPECT_THAT(storage.InsertBlob(prices, blob.data(), blob.size() + 1), IsOkAndHolds(count + 1));
}

TEST_F(CompactionTest, CompactsFileWithoutTrees) {
  OpenOrDie();
  ASSERT_THAT(CompactionOrDie().Run(), IsOk());
  RawStorage storage = OpenOrDie();
  MmapHandle::Scope scope = storage.ReadScope();
  EXPECT_THAT(storage.GetByName(kPrices), StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(CompactionTest, CompactsEmptyTrees) {
  Populate({kPrices, kTrades}, 0);
  ASSERT_THAT(CompactionOrDie().Run(), IsOk());
  RawStorage storage = OpenOrDie();
  MmapHandle::Scope scope = storage.WriteScope(false);
  EXPECT_THAT(ScanAndCheck(storage, kTrades), IsEmpty());
  const IdTreeReader trades = *storage.GetByName(kTrades);
  const std::string blob = BlobOf(kTrades, 1);
  EXPECT_THAT(storage.InsertBlob(trades, blob.data(), blob.size() + 1), IsOkAndHolds(1));
}

TEST_F(CompactionTest, ErrorsLeaveTheFileUntouched) {
  const uint32_t count = kRemoveEvery;
  Populate({kPrices}, count);
  {
    Compaction compaction = CompactionOrDie();
    const absl::Status error = absl::InternalError("injected");
    len_.set_error(error);
    EXPECT_EQ(compaction.Run(), error);
    len_.set_error(std::nullopt);
    len_.set_len(std::numeric_limits<uint32_t>::max());
    EXPECT_THAT(compaction.Run(), StatusIs(absl::StatusCode::kDataLoss));
    len_.set_len(0);
    EXPECT_THAT(compaction.Run(), StatusIs(absl::StatusCode::kDataLoss));
    EXPECT_FALSE(std::filesystem::exists(path_ + std::string(K_COMPACTION_SUFFIX)));
  }
  RawStorage storage = OpenOrDie();
  MmapHandle::Scope scope = storage.ReadScope();
  std::vector<uint32_t> all(count);
  for (uint32_t id = 1; id <= count; ++id) all[id - 1] = id;
  EXPECT_THAT(ScanAndCheck(storage, kPrices), ElementsAreArray(all));
}

TEST_F(CompactionTest, CanRunAgainAfterAnError) {
  Populate({kPrices}, kRemoveEvery);
  Compaction compaction = CompactionOrDie();
  len_.set_error(absl::InternalError("injected"));
  EXPECT_THAT(compaction.Run(), StatusIs(absl::StatusCode::kInternal));
  len_.set_error(std::nullopt);
  EXPECT_THAT(compaction.Run(), IsOk());
  EXPECT_THAT(compaction.Run(), StatusIs(absl::StatusCode::kFailedPrecondition));
}

TEST_F(CompactionTest, RemovesStaleCopy) {
  Populate({kPrices}, kRemoveEvery);
  std::ofstream(path_ + std::string(K_COMPACTION_SUFFIX)) << "stale";
  ASSERT_THAT(CompactionOrDie().Run(), IsOk());
  RawStorage storage = OpenOrDie();
  MmapHandle::Scope scope = storage.ReadScope();
  EXPECT_EQ(ScanAndCheck(storage, kPrices).size(), kRemoveEvery);
}

TEST_F(CompactionTest, LocksTheFile) {
  {
    RawStorage storage = OpenOrDie();
    EXPECT_THAT(Compaction::Create(&len_, path_), StatusIs(absl::StatusCode::kUnavailable));
  }
  Compaction compaction = CompactionOrDie();
  EXPECT_THAT(RawStorage::Create(path_), StatusIs(absl::StatusCode::kUnavailable));
  ASSERT_THAT(compaction.Run(), IsOk());
  EXPECT_THAT(RawStorage::Create(path_), IsOk());
}

}  // namespace
}  // namespace poorberg::storage
