#include "raw/mmap_file.h"

#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "absl/log/check.h"
#include "absl/status/status_matchers.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace poorberg::storage {

class MmapHandleTestPeer {
 public:
  static MmapFileHeader& Header(MmapHandle& handle) { return *handle.header_; }
  static bool HasWrites(MmapHandle& handle) {
    absl::MutexLock lock(handle.mu_);
    return handle.has_writes_;
  }
};

namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::Each;
using ::testing::Gt;
using ::testing::Ne;

constexpr size_t kHeaderLen = sizeof(MmapFileHeader);

class MmapFileTest : public ::testing::Test {
 protected:
  void SetUp() override {
    char tmpl[] = "/dev/shm/mmap_file_test_XXXXXX";
    ASSERT_NE(mkdtemp(tmpl), nullptr);
    dir_ = tmpl;
    path_ = dir_ + "/data";
  }
  void TearDown() override { std::filesystem::remove_all(dir_); }

  MmapHandle OpenOrDie() {
    absl::StatusOr<MmapHandle> handle = Open(path_);
    CHECK_OK(handle.status());
    return std::move(*handle);
  }

  std::string ReadString(MmapHandle& handle, uint32_t at, size_t len) {
    absl::StatusOr<char*> data = handle.Read(at, len);
    CHECK_OK(data.status());
    return std::string(*data, len);
  }

  void PokeFile(size_t at, char value) {
    const int fd = open(path_.c_str(), O_WRONLY);
    ASSERT_GE(fd, 0);
    ASSERT_EQ(pwrite(fd, &value, 1, at), 1);
    close(fd);
  }

  std::string dir_;
  std::string path_;
};

TEST_F(MmapFileTest, CreatesNewFile) {
  MmapHandle handle = OpenOrDie();
  EXPECT_EQ(std::filesystem::file_size(path_), MmapFileHeader::kMaxChunkLen);
  MmapFileHeader& header = MmapHandleTestPeer::Header(handle);
  EXPECT_EQ(header.magic_number, K_MAGIC_NUMBER);
  EXPECT_EQ(header.major_version, MmapFileHeader::kMajorVers);
  EXPECT_EQ(header.minor_version, MmapFileHeader::kMinorVers);
  EXPECT_EQ(header.write_head, kHeaderLen);
  EXPECT_THAT(handle.Close(), IsOk());

  // A new file without writes is valid when re-opened.
  EXPECT_THAT(Open(path_), IsOk());
}

TEST_F(MmapFileTest, MappingIsHugePageAligned) {
  MmapHandle handle = OpenOrDie();
  EXPECT_EQ(reinterpret_cast<uintptr_t>(handle.OffsetToAddr(0)) % K_MAPPING_ALIGN, 0u);
}

TEST_F(MmapFileTest, WriteThenReadBack) {
  MmapHandle handle = OpenOrDie();
  auto scope = handle.WriteScope(false);
  const std::string blob = "hello world";
  absl::StatusOr<uint32_t> at = handle.SafeWrite(blob.data(), blob.size(), 0);
  ASSERT_THAT(at, IsOkAndHolds(kHeaderLen));
  EXPECT_EQ(ReadString(handle, *at, blob.size()), blob);
  EXPECT_EQ(MmapHandleTestPeer::Header(handle).write_head, kHeaderLen + blob.size());
}

TEST_F(MmapFileTest, AppendsAreContiguousWithoutAlignment) {
  MmapHandle handle = OpenOrDie();
  auto scope = handle.WriteScope(false);
  EXPECT_THAT(handle.SafeWrite("abc", 3, 1), IsOkAndHolds(kHeaderLen));
  EXPECT_THAT(handle.SafeWrite("de", 2, 0), IsOkAndHolds(kHeaderLen + 3));
  EXPECT_EQ(ReadString(handle, kHeaderLen, 5), "abcde");
}

TEST_F(MmapFileTest, AlignedWriteAddsZeroPadding) {
  MmapHandle handle = OpenOrDie();
  auto scope = handle.WriteScope(false);
  ASSERT_THAT(handle.SafeWrite("abc", 3, 0), IsOk());
  // Leave garbage past the write head: padding must still be zeroed.
  std::memset(handle.OffsetToAddr(kHeaderLen + 3), 'x', 64);

  absl::StatusOr<uint32_t> at = handle.SafeWrite("def", 3, 64);
  ASSERT_THAT(at, IsOkAndHolds(kHeaderLen + 64));
  EXPECT_EQ(reinterpret_cast<uintptr_t>(handle.OffsetToAddr(*at)) % 64, 0u);
  EXPECT_EQ(ReadString(handle, kHeaderLen + 3, 61), std::string(61, '\0'));
  EXPECT_EQ(ReadString(handle, *at, 3), "def");
}

TEST_F(MmapFileTest, InvalidAlignment) {
  MmapHandle handle = OpenOrDie();
  auto scope = handle.WriteScope(false);
  EXPECT_THAT(handle.SafeWrite("a", 1, 3), StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(handle.SafeWrite("a", 1, 8192), StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST_F(MmapFileTest, BlobLargerThanMaxChunk) {
  MmapHandle handle = OpenOrDie();
  auto scope = handle.WriteScope(false);
  std::vector<char> blob(MmapFileHeader::kMaxChunkLen + 1);
  EXPECT_THAT(handle.SafeWrite(blob.data(), blob.size(), 0),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  EXPECT_EQ(MmapHandleTestPeer::Header(handle).write_head, kHeaderLen);
}

TEST_F(MmapFileTest, WritePastMaxFileSize) {
  MmapHandle handle = OpenOrDie();
  auto scope = handle.WriteScope(false);
  MmapFileHeader& header = MmapHandleTestPeer::Header(handle);
  header.write_head = K_MAX_FILE_SIZE - 100;
  EXPECT_THAT(handle.SafeWrite("a", 100, 0), StatusIs(absl::StatusCode::kFailedPrecondition));
  EXPECT_THAT(handle.SafeWrite("a", 1, 128), StatusIs(absl::StatusCode::kFailedPrecondition));
  EXPECT_EQ(header.write_head, K_MAX_FILE_SIZE - 100);
  // Avoid hashing 4GB on close.
  header.write_head = kHeaderLen;
}

TEST_F(MmapFileTest, GrowingKeepsPointersValid) {
  MmapHandle handle = OpenOrDie();
  auto scope = handle.WriteScope(false);
  ASSERT_THAT(handle.SafeWrite("first", 5, 0), IsOk());
  absl::StatusOr<char*> first = handle.Read(kHeaderLen, 5);
  ASSERT_THAT(first, IsOk());

  std::vector<char> blob(MmapFileHeader::kMaxChunkLen, 'z');
  for (int i = 0; i < 3; ++i) {
    absl::StatusOr<uint32_t> at = handle.SafeWrite(blob.data(), blob.size(), 4096);
    ASSERT_THAT(at, IsOk());
    EXPECT_EQ(*handle.OffsetToAddr(*at + blob.size() - 1), 'z');
  }
  EXPECT_THAT(std::filesystem::file_size(path_), Gt(3 * MmapFileHeader::kMaxChunkLen));
  EXPECT_THAT(handle.Read(kHeaderLen, 5), IsOkAndHolds(*first));
  EXPECT_EQ(std::string(*first, 5), "first");
}

TEST_F(MmapFileTest, ReadOutOfRange) {
  MmapHandle handle = OpenOrDie();
  {
    auto scope = handle.WriteScope(false);
    ASSERT_THAT(handle.SafeWrite("abc", 3, 0), IsOk());
  }
  auto scope = handle.ReadScope();
  EXPECT_THAT(handle.Read(kHeaderLen, 3), IsOk());
  EXPECT_THAT(handle.Read(kHeaderLen + 3, 0), IsOk());
  EXPECT_THAT(handle.Read(0, 8), StatusIs(absl::StatusCode::kOutOfRange));
  EXPECT_THAT(handle.Read(kHeaderLen, 4), StatusIs(absl::StatusCode::kOutOfRange));
  EXPECT_THAT(handle.Read(kHeaderLen + 4, 0), StatusIs(absl::StatusCode::kOutOfRange));
  EXPECT_THAT(handle.Read(kHeaderLen + 1, SIZE_MAX), StatusIs(absl::StatusCode::kOutOfRange));
}

TEST_F(MmapFileTest, UnsafeWriteInPlace) {
  MmapHandle handle = OpenOrDie();
  auto scope = handle.WriteScope(false);
  ASSERT_THAT(handle.SafeWrite("abcdef", 6, 0), IsOk());
  EXPECT_THAT(handle.UnsafeWrite("XY", kHeaderLen + 2, 2), IsOkAndHolds(kHeaderLen + 2));
  EXPECT_EQ(ReadString(handle, kHeaderLen, 6), "abXYef");
  EXPECT_THAT(handle.UnsafeWrite("XY", kHeaderLen + 5, 2),
              StatusIs(absl::StatusCode::kOutOfRange));
  EXPECT_THAT(handle.UnsafeWrite("XY", 0, 2), StatusIs(absl::StatusCode::kOutOfRange));
}

TEST_F(MmapFileTest, UnsafeClearZeroesAndRejectsOutOfRange) {
  MmapHandle handle = OpenOrDie();
  auto scope = handle.WriteScope(false);
  ASSERT_THAT(handle.SafeWrite("abcdef", 6, 0), IsOk());
  EXPECT_THAT(handle.UnsafeClear(kHeaderLen + 1, 3), IsOk());
  EXPECT_EQ(ReadString(handle, kHeaderLen, 6), std::string("a\0\0\0ef", 6));
  EXPECT_THAT(handle.UnsafeClear(kHeaderLen + 4, 3), StatusIs(absl::StatusCode::kOutOfRange));
}

TEST_F(MmapFileTest, SafeWriteReusesHoles) {
  MmapHandle handle = OpenOrDie();
  auto scope = handle.WriteScope(false);
  const std::string blob(100, 'a');
  ASSERT_THAT(handle.SafeWrite(blob.data(), blob.size(), 0), IsOk());
  ASSERT_THAT(handle.SafeWrite(blob.data(), blob.size(), 0), IsOk());
  ASSERT_THAT(handle.UnsafeClear(kHeaderLen, 100), IsOk());
  const uint32_t write_head = MmapHandleTestPeer::Header(handle).write_head;

  // Fits in the hole.
  EXPECT_THAT(handle.SafeWrite("xyz", 3, 0), IsOkAndHolds(kHeaderLen));
  // Aligned inside the remaining part of the hole.
  EXPECT_THAT(handle.SafeWrite("uvw", 3, 16), IsOkAndHolds(kHeaderLen + 16));
  // Does not fit in what is left of the hole.
  EXPECT_THAT(handle.SafeWrite(blob.data(), 90, 0), IsOkAndHolds(write_head));
  // The padding [3, 16) is still a hole.
  EXPECT_THAT(handle.SafeWrite("p", 1, 0), IsOkAndHolds(kHeaderLen + 3));
  EXPECT_EQ(ReadString(handle, kHeaderLen, 20), std::string("xyzp\0\0\0\0\0\0\0\0\0\0\0\0uvw\0", 20));
}

TEST_F(MmapFileTest, OverlappingClearsAreMerged) {
  MmapHandle handle = OpenOrDie();
  auto scope = handle.WriteScope(false);
  const std::string blob(300, 'a');
  ASSERT_THAT(handle.SafeWrite(blob.data(), blob.size(), 0), IsOk());
  ASSERT_THAT(handle.UnsafeClear(kHeaderLen, 100), IsOk());
  ASSERT_THAT(handle.UnsafeClear(kHeaderLen + 50, 100), IsOk());
  ASSERT_THAT(handle.UnsafeClear(kHeaderLen + 150, 50), IsOk());

  int tracked = 0;
  for (const auto& [start, len] : MmapHandleTestPeer::Header(handle).holes) {
    if (start == 0) continue;
    ++tracked;
    EXPECT_EQ(start, kHeaderLen);
    EXPECT_EQ(len, 200u);
  }
  EXPECT_EQ(tracked, 1);

  // The same region is never handed out twice.
  EXPECT_THAT(handle.SafeWrite(blob.data(), 120, 0), IsOkAndHolds(kHeaderLen));
  EXPECT_THAT(handle.SafeWrite(blob.data(), 80, 0), IsOkAndHolds(kHeaderLen + 120));
  EXPECT_THAT(handle.SafeWrite(blob.data(), 1, 0), IsOkAndHolds(kHeaderLen + 300));
}

TEST_F(MmapFileTest, HoleTableFullIsBestEffort) {
  MmapHandle handle = OpenOrDie();
  auto scope = handle.WriteScope(false);
  const size_t kBlobs = MmapFileHeader::kMaxHoles + 10;
  std::vector<uint32_t> offsets;
  for (size_t i = 0; i < kBlobs; ++i) {
    absl::StatusOr<uint32_t> at = handle.SafeWrite("ab", 2, 0);
    ASSERT_THAT(at, IsOk());
    offsets.push_back(*at);
  }
  // Clear every other byte so holes cannot be merged.
  for (uint32_t at : offsets) ASSERT_THAT(handle.UnsafeClear(at, 1), IsOk());
  for (uint32_t at : offsets) EXPECT_EQ(ReadString(handle, at, 2), std::string("\0b", 2));
  EXPECT_THAT(MmapHandleTestPeer::Header(handle).holes, Each(testing::Field(
                                                            &std::pair<uint32_t, uint32_t>::first, Ne(0u))));
}

TEST_F(MmapFileTest, DataPersistsAcrossReopen) {
  uint32_t at;
  {
    MmapHandle handle = OpenOrDie();
    auto scope = handle.WriteScope(true);
    absl::StatusOr<uint32_t> written = handle.SafeWrite("persist", 7, 8);
    ASSERT_THAT(written, IsOk());
    at = *written;
  }
  MmapHandle handle = OpenOrDie();
  auto scope = handle.ReadScope();
  EXPECT_EQ(ReadString(handle, at, 7), "persist");
}

TEST_F(MmapFileTest, HolesPersistAcrossReopen) {
  {
    MmapHandle handle = OpenOrDie();
    auto scope = handle.WriteScope(false);
    ASSERT_THAT(handle.SafeWrite("abcdef", 6, 0), IsOk());
    ASSERT_THAT(handle.UnsafeClear(kHeaderLen, 3), IsOk());
  }
  MmapHandle handle = OpenOrDie();
  auto scope = handle.WriteScope(false);
  EXPECT_THAT(handle.SafeWrite("xyz", 3, 0), IsOkAndHolds(kHeaderLen));
}

TEST_F(MmapFileTest, CorruptedContentFailsHash) {
  {
    MmapHandle handle = OpenOrDie();
    auto scope = handle.WriteScope(false);
    ASSERT_THAT(handle.SafeWrite("abcdef", 6, 0), IsOk());
  }
  PokeFile(kHeaderLen + 2, 'X');
  EXPECT_THAT(Open(path_), StatusIs(absl::StatusCode::kDataLoss));
}

TEST_F(MmapFileTest, ContentInHolesIsNotHashed) {
  {
    MmapHandle handle = OpenOrDie();
    auto scope = handle.WriteScope(false);
    ASSERT_THAT(handle.SafeWrite("abcdef", 6, 0), IsOk());
    ASSERT_THAT(handle.UnsafeClear(kHeaderLen + 1, 2), IsOk());
  }
  PokeFile(kHeaderLen + 2, 'X');
  EXPECT_THAT(Open(path_), IsOk());
}

TEST_F(MmapFileTest, ContentPastWriteHeadIsNotHashed) {
  {
    MmapHandle handle = OpenOrDie();
    auto scope = handle.WriteScope(false);
    ASSERT_THAT(handle.SafeWrite("abcdef", 6, 0), IsOk());
  }
  PokeFile(kHeaderLen + 6, 'X');
  EXPECT_THAT(Open(path_), IsOk());
}

TEST_F(MmapFileTest, BadMagicNumber) {
  OpenOrDie();
  PokeFile(offsetof(MmapFileHeader, magic_number), 'X');
  EXPECT_THAT(Open(path_), StatusIs(absl::StatusCode::kDataLoss));
}

TEST_F(MmapFileTest, UnsupportedVersion) {
  OpenOrDie();
  PokeFile(offsetof(MmapFileHeader, major_version), MmapFileHeader::kMajorVers + 1);
  EXPECT_THAT(Open(path_), StatusIs(absl::StatusCode::kDataLoss));
}

TEST_F(MmapFileTest, TruncatedFile) {
  OpenOrDie();
  std::filesystem::resize_file(path_, kHeaderLen - 1);
  EXPECT_THAT(Open(path_), StatusIs(absl::StatusCode::kDataLoss));
}

TEST_F(MmapFileTest, LockPreventsConcurrentOpen) {
  MmapHandle handle = OpenOrDie();
  EXPECT_THAT(Open(path_), StatusIs(absl::StatusCode::kUnavailable));
  ASSERT_THAT(handle.Close(), IsOk());
  EXPECT_THAT(Open(path_), IsOk());
}

TEST_F(MmapFileTest, ClosedHandleIsUnusable) {
  MmapHandle handle = OpenOrDie();
  ASSERT_THAT(handle.Close(), IsOk());
  EXPECT_THAT(handle.Close(), StatusIs(absl::StatusCode::kFailedPrecondition));
  auto scope = handle.WriteScope(false);
  EXPECT_THAT(handle.SafeWrite("a", 1, 0), StatusIs(absl::StatusCode::kFailedPrecondition));
  EXPECT_THAT(handle.Read(kHeaderLen, 0), StatusIs(absl::StatusCode::kFailedPrecondition));
}

TEST_F(MmapFileTest, MoveTransfersOwnership) {
  MmapHandle first = OpenOrDie();
  MmapHandle second(std::move(first));
  EXPECT_THAT(first.Close(), StatusIs(absl::StatusCode::kFailedPrecondition));
  {
    auto scope = second.WriteScope(false);
    EXPECT_THAT(second.SafeWrite("a", 1, 0), IsOk());
  }
  EXPECT_THAT(second.Close(), IsOk());
}

TEST_F(MmapFileTest, OnlyWriteScopeSetsHasWrites) {
  MmapHandle handle = OpenOrDie();
  { auto scope = handle.ReadScope(); }
  EXPECT_FALSE(MmapHandleTestPeer::HasWrites(handle));
  { auto scope = handle.WriteScope(false); }
  EXPECT_TRUE(MmapHandleTestPeer::HasWrites(handle));
}

TEST_F(MmapFileTest, OffsetAddrRoundTrip) {
  MmapHandle handle = OpenOrDie();
  auto scope = handle.WriteScope(false);
  absl::StatusOr<uint32_t> at = handle.SafeWrite("abc", 3, 0);
  ASSERT_THAT(at, IsOk());
  absl::StatusOr<char*> addr = handle.Read(*at, 3);
  ASSERT_THAT(addr, IsOk());
  EXPECT_EQ(handle.OffsetToAddr(*at), *addr);
  EXPECT_EQ(handle.AddrToOffset(*addr), *at);
}

TEST_F(MmapFileTest, ReadersShareWritersExclude) {
  MmapHandle handle = OpenOrDie();
  std::atomic<bool> writer_done = false;
  std::thread writer;
  {
    auto read1 = handle.ReadScope();
    // A second reader from another thread does not block.
    std::thread([&] { auto read2 = handle.ReadScope(); }).join();

    writer = std::thread([&] {
      auto scope = handle.WriteScope(false);
      writer_done = true;
    });
    absl::SleepFor(absl::Milliseconds(50));
    EXPECT_FALSE(writer_done);
  }
  writer.join();
  EXPECT_TRUE(writer_done);
}

}  // namespace
}  // namespace poorberg::storage
