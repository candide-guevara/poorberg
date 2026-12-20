#include "raw/idtree_table.h"

#include <cstring>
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
using ::absl_testing::StatusIs;
using ::testing::Pair;
using ::testing::UnorderedElementsAre;

constexpr size_t kLen = MemoryIdTreeTable::kMinSize;

std::vector<char> InitOrDie(const std::vector<std::string>& names, size_t len = kLen) {
  absl::StatusOr<std::vector<char>> blob = InitIdTreeTable(len, names);
  CHECK_OK(blob.status());
  return std::move(*blob);
}

IdTreeTable ReadOrDie(std::vector<char>& blob) {
  absl::StatusOr<IdTreeTable> table = ReadIdTreeTableFrom(blob.data());
  CHECK_OK(table.status());
  return std::move(*table);
}

MemoryIdTreeTable& Header(std::vector<char>& blob) {
  return *reinterpret_cast<MemoryIdTreeTable*>(blob.data());
}

IdTreeMetadata& RawMetadata(std::vector<char>& blob, size_t index) {
  return reinterpret_cast<IdTreeMetadata*>(blob.data() + sizeof(MemoryIdTreeTable))[index];
}

// Offset of the first byte after the last name.
size_t NamesEnd(std::vector<char>& blob) {
  const uint32_t entries = Header(blob).entries;
  size_t at = sizeof(MemoryIdTreeTable) + entries * sizeof(IdTreeMetadata);
  for (uint32_t i = 0; i < entries; ++i) at += std::strlen(blob.data() + at) + 1;
  return at;
}

TEST(InitIdTreeTableTest, EmptyTable) {
  std::vector<char> blob = InitOrDie({});
  EXPECT_EQ(blob.size(), kLen);
  EXPECT_EQ(Header(blob).total_blob_len, kLen);
  EXPECT_EQ(Header(blob).entries, 0u);
  EXPECT_EQ(Header(blob).next_tree_id, 1u);
  IdTreeTable table = ReadOrDie(blob);
  EXPECT_TRUE(table.TableNames().empty());
}

TEST(InitIdTreeTableTest, AssignsIdsInOrder) {
  const std::vector<std::string> names = {"prices", "funds", "corp_actions"};
  std::vector<char> blob = InitOrDie(names, 2 * kLen);
  EXPECT_EQ(blob.size(), 2 * kLen);
  EXPECT_EQ(Header(blob).next_tree_id, names.size() + 1);
  IdTreeTable table = ReadOrDie(blob);
  EXPECT_THAT(table.TableNames(),
              UnorderedElementsAre(Pair("prices", 1), Pair("funds", 2), Pair("corp_actions", 3)));
  EXPECT_EQ(table.TableName(1), "prices");
  EXPECT_EQ(table.TableName(3), "corp_actions");

  const IdTreeMetadata& meta = table.Metadata(2);
  EXPECT_EQ(meta.id, 2);
  EXPECT_EQ(meta.ovrflw_ptr, 0u);
  EXPECT_EQ(meta.node_ptr, 0u);
  EXPECT_EQ(meta.next_id, 1u);
  EXPECT_EQ(meta.levels, 0);
  EXPECT_EQ(meta.flags, 0);
}

TEST(InitIdTreeTableTest, SlackIsZeroed) {
  std::vector<char> blob = InitOrDie({"a", "b"});
  for (size_t i = NamesEnd(blob); i < blob.size(); ++i) ASSERT_EQ(blob[i], 0) << i;
}

TEST(InitIdTreeTableTest, InvalidLength) {
  EXPECT_THAT(InitIdTreeTable(0, {}), StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(InitIdTreeTable(kLen + 1, {}), StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(InitIdTreeTable(size_t{1} << 32, {}), StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(InitIdTreeTableTest, InvalidNames) {
  EXPECT_THAT(InitIdTreeTable(kLen, {"a", ""}), StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(InitIdTreeTable(kLen, {std::string("a\0b", 3)}),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(InitIdTreeTable(kLen, {"a", "b", "a"}), StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(InitIdTreeTableTest, DoesNotFit) {
  // sizeof(MemoryIdTreeTable) + (sizeof(IdTreeMetadata) + len(name) + 1) * n bytes.
  std::vector<std::string> names;
  for (int i = 0; i < 227; ++i) names.push_back(std::string(1, 'A' + i % 26) + std::to_string(i));
  EXPECT_THAT(InitIdTreeTable(kLen, names), StatusIs(absl::StatusCode::kFailedPrecondition));
  EXPECT_THAT(InitIdTreeTable(2 * kLen, names), IsOk());
}

TEST(IdTreeTableTest, WritableMetadataWritesThroughToBlob) {
  std::vector<char> blob = InitOrDie({"a", "b"});
  IdTreeTable table = ReadOrDie(blob);
  table.WritableMetadata(2).ovrflw_ptr = 1234;
  table.WritableMetadata(2).levels = 3;
  EXPECT_EQ(RawMetadata(blob, 1).ovrflw_ptr, 1234u);
  EXPECT_EQ(table.Metadata(2).levels, 3);
  EXPECT_EQ(ReadOrDie(blob).Metadata(2).ovrflw_ptr, 1234u);
}

TEST(IdTreeTableTest, UnknownIdPanics) {
  std::vector<char> blob = InitOrDie({"a"});
  IdTreeTable table = ReadOrDie(blob);
  EXPECT_DEATH(table.Metadata(2), "unknown idtree id 2");
  EXPECT_DEATH(table.TableName(0), "unknown idtree id 0");
}

TEST(IdTreeTableTest, AddTable) {
  std::vector<char> blob = InitOrDie({"a", "b"});
  IdTreeTable table = ReadOrDie(blob);
  table.WritableMetadata(1).node_ptr = 42;

  absl::StatusOr<std::vector<char>> added = table.AddTable("c");
  ASSERT_THAT(added, IsOk());
  EXPECT_EQ(added->size(), kLen);
  // The current blob is untouched.
  EXPECT_EQ(Header(blob).entries, 2u);

  IdTreeTable new_table = ReadOrDie(*added);
  EXPECT_THAT(new_table.TableNames(),
              UnorderedElementsAre(Pair("a", 1), Pair("b", 2), Pair("c", 3)));
  EXPECT_EQ(new_table.Metadata(1).node_ptr, 42u);
  EXPECT_EQ(new_table.Metadata(3).next_id, 1u);
}

TEST(IdTreeTableTest, AddTableErrors) {
  std::vector<char> blob = InitOrDie({"a"});
  IdTreeTable table = ReadOrDie(blob);
  EXPECT_THAT(table.AddTable("a"), StatusIs(absl::StatusCode::kAlreadyExists));
  EXPECT_THAT(table.AddTable(""), StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(table.AddTable(absl::string_view("x\0y", 3)),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(table.AddTable(std::string(kLen, 'x')),
              StatusIs(absl::StatusCode::kFailedPrecondition));
}

TEST(IdTreeTableTest, AddTableUntilFull) {
  std::vector<char> blob = InitOrDie({});
  int added = 0;
  while (true) {
    absl::StatusOr<std::vector<char>> next = ReadOrDie(blob).AddTable(absl::StrCat("t", added));
    if (!next.ok()) {
      EXPECT_THAT(next, StatusIs(absl::StatusCode::kFailedPrecondition));
      break;
    }
    blob = std::move(*next);
    ++added;
  }
  // sizeof(MemoryIdTreeTable) + (sizeof(IdTreeMetadata) + len("tN") + 1) * n <= kLen
  EXPECT_GT(added, 190);
  EXPECT_EQ(ReadOrDie(blob).TableNames().size(), static_cast<size_t>(added));
}

TEST(IdTreeTableTest, AddTableRunsOutOfIds) {
  std::vector<char> blob = InitOrDie({"a"});
  Header(blob).next_tree_id = MemoryIdTreeTable::kMaxTreeId;
  absl::StatusOr<std::vector<char>> added = ReadOrDie(blob).AddTable("b");
  ASSERT_THAT(added, IsOk());
  EXPECT_EQ(ReadOrDie(*added).TableNames().at("b"), MemoryIdTreeTable::kMaxTreeId);
  EXPECT_THAT(ReadOrDie(*added).AddTable("c"), StatusIs(absl::StatusCode::kResourceExhausted));

  // Deleting a table does not give its id back.
  absl::StatusOr<std::vector<char>> deleted = ReadOrDie(*added).DelTable("b");
  ASSERT_THAT(deleted, IsOk());
  EXPECT_THAT(ReadOrDie(*deleted).AddTable("c"), StatusIs(absl::StatusCode::kResourceExhausted));
}

TEST(IdTreeTableTest, DelTableKeepsOtherIds) {
  std::vector<char> blob = InitOrDie({"a", "b", "c"});
  IdTreeTable table = ReadOrDie(blob);
  table.WritableMetadata(3).node_ptr = 7;

  absl::StatusOr<std::vector<char>> deleted = table.DelTable("b");
  ASSERT_THAT(deleted, IsOk());
  EXPECT_EQ(deleted->size(), kLen);
  EXPECT_EQ(Header(blob).entries, 3u);

  IdTreeTable new_table = ReadOrDie(*deleted);
  EXPECT_THAT(new_table.TableNames(), UnorderedElementsAre(Pair("a", 1), Pair("c", 3)));
  EXPECT_EQ(new_table.TableName(3), "c");
  EXPECT_EQ(new_table.Metadata(3).node_ptr, 7u);
  // Slack left by the removed entry is zeroed.
  for (size_t i = NamesEnd(*deleted); i < deleted->size(); ++i) ASSERT_EQ((*deleted)[i], 0) << i;

  EXPECT_EQ(Header(*deleted).next_tree_id, Header(blob).next_tree_id);
}

TEST(IdTreeTableTest, DeletedIdsAreNeverReused) {
  std::vector<char> blob = InitOrDie({"a", "b"});
  uint32_t next = Header(blob).next_tree_id;

  // Deleting the table with the largest id must not make it available again.
  blob = *ReadOrDie(blob).DelTable("b");
  blob = *ReadOrDie(blob).AddTable("c");
  EXPECT_THAT(ReadOrDie(blob).TableNames(), UnorderedElementsAre(Pair("a", 1), Pair("c", next)));
  ++next;

  // Nor deleting every table.
  blob = *ReadOrDie(blob).DelTable("a");
  blob = *ReadOrDie(blob).DelTable("c");
  EXPECT_EQ(Header(blob).entries, 0u);
  EXPECT_EQ(Header(blob).next_tree_id, next);
  blob = *ReadOrDie(blob).AddTable("a");
  EXPECT_THAT(ReadOrDie(blob).TableNames(), UnorderedElementsAre(Pair("a", next)));
  EXPECT_EQ(Header(blob).next_tree_id, next + 1);
}

TEST(IdTreeTableTest, DelTableNotFound) {
  std::vector<char> blob = InitOrDie({"a"});
  EXPECT_THAT(ReadOrDie(blob).DelTable("b"), StatusIs(absl::StatusCode::kNotFound));
}

TEST(IdTreeTableTest, CanBeReassigned) {
  std::vector<char> blob = InitOrDie({"a"});
  IdTreeTable table = ReadOrDie(blob);
  std::vector<char> new_blob = *table.AddTable("b");
  table = ReadOrDie(new_blob);
  EXPECT_EQ(table.TableNames().size(), 2u);
}

TEST(ReadIdTreeTableFromTest, BadLength) {
  std::vector<char> blob = InitOrDie({"a"});
  Header(blob).total_blob_len = 0;
  EXPECT_THAT(ReadIdTreeTableFrom(blob.data()), StatusIs(absl::StatusCode::kDataLoss));
  Header(blob).total_blob_len = kLen - 4;
  EXPECT_THAT(ReadIdTreeTableFrom(blob.data()), StatusIs(absl::StatusCode::kDataLoss));
}

TEST(ReadIdTreeTableFromTest, TooManyEntries) {
  std::vector<char> blob = InitOrDie({"a"});
  Header(blob).entries = kLen / sizeof(IdTreeMetadata);
  EXPECT_THAT(ReadIdTreeTableFrom(blob.data()), StatusIs(absl::StatusCode::kDataLoss));
}

TEST(ReadIdTreeTableFromTest, MissingNames) {
  std::vector<char> blob = InitOrDie({"a"});
  // The second name would be the empty string in the zeroed slack.
  Header(blob).entries = 2;
  RawMetadata(blob, 1).id = 2;
  Header(blob).next_tree_id = 3;
  EXPECT_THAT(ReadIdTreeTableFrom(blob.data()), StatusIs(absl::StatusCode::kDataLoss));
}

TEST(ReadIdTreeTableFromTest, UnterminatedName) {
  std::vector<char> blob = InitOrDie({"a"});
  std::memset(blob.data() + NamesEnd(blob) - 2, 'x', blob.size() - NamesEnd(blob) + 2);
  EXPECT_THAT(ReadIdTreeTableFrom(blob.data()), StatusIs(absl::StatusCode::kDataLoss));
}

TEST(ReadIdTreeTableFromTest, BadIds) {
  std::vector<char> blob = InitOrDie({"a", "b"});
  RawMetadata(blob, 1).id = 0;
  EXPECT_THAT(ReadIdTreeTableFrom(blob.data()), StatusIs(absl::StatusCode::kDataLoss));
  RawMetadata(blob, 1).id = 1;
  EXPECT_THAT(ReadIdTreeTableFrom(blob.data()), StatusIs(absl::StatusCode::kDataLoss));
  // Ids must be below `next_tree_id`.
  RawMetadata(blob, 1).id = Header(blob).next_tree_id;
  EXPECT_THAT(ReadIdTreeTableFrom(blob.data()), StatusIs(absl::StatusCode::kDataLoss));
}

TEST(ReadIdTreeTableFromTest, BadNextTreeId) {
  std::vector<char> blob = InitOrDie({});
  Header(blob).next_tree_id = 0;
  EXPECT_THAT(ReadIdTreeTableFrom(blob.data()), StatusIs(absl::StatusCode::kDataLoss));
  Header(blob).next_tree_id = MemoryIdTreeTable::kMaxTreeId + 2;
  EXPECT_THAT(ReadIdTreeTableFrom(blob.data()), StatusIs(absl::StatusCode::kDataLoss));
  // All the ids have been used.
  Header(blob).next_tree_id = MemoryIdTreeTable::kMaxTreeId + 1;
  EXPECT_THAT(ReadIdTreeTableFrom(blob.data()), IsOk());
}

TEST(ReadIdTreeTableFromTest, DuplicateNames) {
  std::vector<char> blob = InitOrDie({"a", "b"});
  blob[NamesEnd(blob) - 2] = 'a';
  EXPECT_THAT(ReadIdTreeTableFrom(blob.data()), StatusIs(absl::StatusCode::kDataLoss));
}

TEST(ReadIdTreeTableFromTest, Misaligned) {
  std::vector<char> blob(kLen + 1);
  EXPECT_THAT(ReadIdTreeTableFrom(blob.data() + 1), StatusIs(absl::StatusCode::kInvalidArgument));
}

}  // namespace
}  // namespace poorberg::storage
