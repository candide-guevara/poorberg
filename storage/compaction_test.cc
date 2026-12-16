#include "compaction.h"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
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

std::string BlobOf(uint32_t tree_id, uint32_t i) { return absl::StrCat("blob ", i, " of tree ", tree_id); }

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
      const uint32_t tree_id = *storage.GetByName(name);
      for (uint32_t i = 1; i <= count; ++i) {
        const std::string blob = BlobOf(tree_id, i);
        CHECK_OK(storage.WriteBlob(tree_id, blob.data(), blob.size() + 1));
      }
    }
  }

  // Removes every `kRemoveEvery` id of `name` and returns the remaining ids.
  std::vector<uint32_t> RemoveSome(const std::string& name, uint32_t count) {
    RawStorage storage = OpenOrDie();
    MmapHandle::Scope scope = storage.WriteScope(false);
    absl::StatusOr<IdTree> tree = UnsafeRawStorage::From(storage).GetIdTree(*storage.GetByName(name));
    CHECK_OK(tree.status());
    std::vector<uint32_t> kept;
    for (uint32_t id = 1; id <= count; ++id) {
      if (id % kRemoveEvery == 0) {
        CHECK_OK(tree->Remove(id));
      } else {
        kept.push_back(id);
      }
    }
    return kept;
  }

  // Returns the ids scanned in `tree_id` and checks their blobs.
  static std::vector<uint32_t> ScanAndCheck(const RawStorage& storage, uint32_t tree_id) {
    std::vector<uint32_t> scanned;
    storage.Scan(tree_id, [&](std::span<const uint32_t> ids, std::span<char* const> blobs) {
      for (size_t i = 0; i < ids.size(); ++i) {
        if (blobs[i] == nullptr) continue;
        EXPECT_EQ(std::string(blobs[i]), BlobOf(tree_id, ids[i]));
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
  uint32_t prices = 0;
  uint32_t trades = 0;
  uint32_t quotes = 0;
  {
    RawStorage storage = OpenOrDie();
    MmapHandle::Scope scope = storage.WriteScope(false);
    prices = *storage.GetByName(kPrices);
    trades = *storage.GetByName(kTrades);
    quotes = *storage.GetByName(kQuotes);
    ASSERT_THAT(UnsafeRawStorage::From(storage).DeleteIdTrees({trades}), IsOk());
  }

  ASSERT_THAT(CompactionOrDie().Run(), IsOk());
  // Only the live blobs were visited.
  EXPECT_EQ(len_.calls(), kept.size() + count);
  EXPECT_FALSE(std::filesystem::exists(path_ + std::string(K_COMPACTION_SUFFIX)));

  RawStorage storage = OpenOrDie();
  MmapHandle::Scope scope = storage.WriteScope(false);
  EXPECT_THAT(storage.GetByName(kPrices), IsOkAndHolds(prices));
  EXPECT_THAT(storage.GetByName(kQuotes), IsOkAndHolds(quotes));
  EXPECT_THAT(storage.GetByName(kTrades), StatusIs(absl::StatusCode::kNotFound));
  EXPECT_THAT(ScanAndCheck(storage, prices), ElementsAreArray(kept));
  EXPECT_EQ(ScanAndCheck(storage, quotes).size(), count);
  EXPECT_THAT(storage.ReadBlob(prices, kRemoveEvery), StatusIs(absl::StatusCode::kNotFound));

  // Blob ids are never re-used.
  const std::string blob = BlobOf(prices, count + 1);
  EXPECT_THAT(storage.WriteBlob(prices, blob.data(), blob.size() + 1), IsOkAndHolds(count + 1));
}

TEST_F(CompactionTest, CompactsGrownTrees) {
  // Enough blobs to outgrow the overflow page.
  const uint32_t count = IdTree::kOverflowEntries + IdTree::kNodeEntries;
  Populate({kPrices}, count);
  const std::vector<uint32_t> kept = RemoveSome(kPrices, count);

  ASSERT_THAT(CompactionOrDie().Run(), IsOk());
  RawStorage storage = OpenOrDie();
  MmapHandle::Scope scope = storage.WriteScope(false);
  const uint32_t prices = *storage.GetByName(kPrices);
  EXPECT_THAT(ScanAndCheck(storage, prices), ElementsAreArray(kept));
  const std::string blob = BlobOf(prices, count + 1);
  EXPECT_THAT(storage.WriteBlob(prices, blob.data(), blob.size() + 1), IsOkAndHolds(count + 1));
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
  const uint32_t trades = *storage.GetByName(kTrades);
  EXPECT_THAT(ScanAndCheck(storage, trades), IsEmpty());
  const std::string blob = BlobOf(trades, 1);
  EXPECT_THAT(storage.WriteBlob(trades, blob.data(), blob.size() + 1), IsOkAndHolds(1));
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
  EXPECT_THAT(ScanAndCheck(storage, *storage.GetByName(kPrices)), ElementsAreArray(all));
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
  EXPECT_EQ(ScanAndCheck(storage, *storage.GetByName(kPrices)).size(), kRemoveEvery);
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
