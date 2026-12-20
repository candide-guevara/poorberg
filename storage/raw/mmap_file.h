#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include "absl/base/thread_annotations.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"

namespace poorberg::storage {

// "POORBERG" in ASCII when read as little-endian bytes from the file.
constexpr uint64_t K_MAGIC_NUMBER = 0x47524542524F4F50;
// Offsets are `uint32_t` so the last addressable byte is at `K_MAX_FILE_SIZE - 1`.
constexpr size_t K_MAX_FILE_SIZE = size_t{1} << 32;
// The mapping starts at a multiple of this (an x86-64 huge page) so the kernel can back it with huge pages.
constexpr size_t K_MAPPING_ALIGN = size_t{2} << 20;

// These are the first few bytes of the file so it should be alligned to a cache line when we mmap.
struct MmapFileHeader {
  static constexpr size_t kMaxChunkLen = size_t{16} << 20;
  // Hash for the file content until `write_head` (starting after `sizeof(md5_hash)` of course).
  // Segments tracked by `holes` must be ignored.
  std::array<uint8_t, 16> md5_hash;
  const uint64_t magic_number;
  // Offset from the start of the file at which new blobs can be appended.
  // The files will be capped at 4GB, we do not need a wider integer.
  // By definition `write_head >= sizeof(MmapFileHeader)`.
  uint32_t write_head;
  static constexpr uint16_t kMajorVers = 1;
  const uint16_t major_version;
  static constexpr uint16_t kMinorVers = 1;
  const uint16_t minor_version;
  // BEST EFFORT tracking of unused space (tagged with `MmapHandle.UnsafeClear`).
  // An aray of (start_offset, len) tracking space that can be reused.
  // Note: by definition `start_offset > 0` so any entry where the offset is zero can be ignored.
  // Holes here may be re-used by `SafeWrite` if they can accomodate the data size.
  // If we fill all the slots available then new holes cannot be tracked, that is OK.
  static constexpr size_t kMaxHoles = 500;
  std::array<std::pair<uint32_t, uint32_t>, kMaxHoles> holes;
  // `padding` must be zeroed out.
  const std::array<char, 64> padding;
};
static_assert(sizeof(MmapFileHeader) == 4096,
              "MmapFileHeader size must be alligned");

// A memory mapped file to write blobs and manipulate them with zero-copy.
//
// This object should NOT be copyable since it owns the mmap and uses RAII.
// It is movable (so it can be returned by `Open`) as long as no `Scope` is alive.
// The files can be read by multiple readers but only one writer can be active at any given time.
// The hash will be computed only at closing time if `has_writes_` is set.
//
// Note: to reduce memory overhead, this object does NOT keep track of blob boundaries.
//       that logic belongs the higher layers.
class MmapHandle {
  public:
   // RAII lock over the handle: shared for readers, exclusive for writers.
   // A `Scope` must not outlive the `MmapHandle` it was created from.
   class Scope {
    public:
     Scope(Scope&& other) noexcept;
     Scope(const Scope&) = delete;
     Scope& operator=(const Scope&) = delete;
     Scope& operator=(Scope&&) = delete;
     // Releases the lock, flushes to disk first if requested by `WriteScope`.
     // Panics if the flush fails.
     ~Scope();

    private:
     friend class MmapHandle;
     enum class Mode { kRead, kWrite, kWriteFlush };
     Scope(MmapHandle* handle, Mode mode) : handle_(handle), mode_(mode) {}

     MmapHandle* handle_;
     Mode mode_;
   };

   MmapHandle(MmapHandle&& other) noexcept;
   MmapHandle(const MmapHandle&) = delete;
   MmapHandle& operator=(const MmapHandle&) = delete;
   MmapHandle& operator=(MmapHandle&&) = delete;
   // Calls `Close()` and panics on errors.
   ~MmapHandle();

   Scope ReadScope() ABSL_LOCKS_EXCLUDED(mu_);
   // Sets `has_writes_`.
   Scope WriteScope(bool end_scope_flush) ABSL_LOCKS_EXCLUDED(mu_);

   // Returns OUT_OF_RANGE unless `[at, at+len)` is within the blob region `[sizeof(MmapFileHeader), write_head)`.
   absl::StatusOr<char*> Read(size_t at, size_t len) const ABSL_SHARED_LOCKS_REQUIRED(mu_);

   // Write methods will return the start offset at which the blob was written.
   // If padding was added, this is the offset AFTER the padding.

   // Writes `buf`, may add zeroed-out padding to make sure the buffer is written to the specified allignment.
   // `align` must be a power of 2 no larger than the page size (0 means no alignment).
   // `buf` may be written to a hole or the appended at then, callers must NOT assume data will always be appended.
   // Returns FAILED_PRECONDITION if blob is larger than `MmapFileHeader.kMaxChunkLen`.
   // Returns FAILED_PRECONDITION if writing past K_MAX_FILE_SIZE.
   //
   // This method is "safe" because existing pointers are still valid, no data was moved.
   // Implementations should record the write in `MmapFileHeader` as the LAST step of the process.
   absl::StatusOr<uint32_t> SafeWrite(const char* buf, size_t len, size_t align) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

   // Write in place.
   // There is NO safety here: the write can overflow to other blobs.
   // Higler layers MUST make sure pointers to the overwritten region are invalidated.
   // Returns OUT_OF_RANGE if writing outside of the blob region.
   absl::StatusOr<uint32_t> UnsafeWrite(const char* buf, size_t at, size_t len) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

   // Marks a segment of the file as free so it may be re-used.
   // Zeroes out the cleared segment.
   // Higler layers MUST make sure pointers to the cleared region are invalidated.
   // Returns OUT_OF_RANGE if clearing outside of the blob region.
   absl::Status UnsafeClear(size_t at, size_t len) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

   // If `has_writes_` is set:
   // * Writes `MmapFileHeader.md5_hash`.
   // * Flushes to disk.
   //
   // Sets `header` to nullptr so this object is unusable after the call.
   // Releases `fd_lock_`;
   // Returns FAILED_PRECONDITION if already closed.
   absl::Status Close() ABSL_LOCKS_EXCLUDED(mu_);

   char* OffsetToAddr(uint32_t offset) const { return base() + offset; }
   uint32_t AddrToOffset(const char* addr) const { return addr - base(); }

  private:
   friend absl::StatusOr<MmapHandle> Open(absl::string_view path);
   friend class MmapHandleTestPeer;

   struct Unmapper {
     void operator()(MmapFileHeader* header) const;
   };

   MmapHandle(int fd_lock, int fd_mmap, std::string fs_path, MmapFileHeader* header, size_t file_size);

   char* base() const { return reinterpret_cast<char*>(header_.get()); }
   absl::Status CheckOpen() const;
   absl::Status CheckBlobRange(size_t at, size_t len) const;
   // Grows the file (not the mapping) so that it is at least `min_size` bytes.
   absl::Status EnsureFileSize(size_t min_size) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
   absl::Status Flush() const;
   // Returns the offset where a blob was placed inside a hole, or 0 if no hole fits.
   uint32_t WriteToHole(const char* buf, size_t len, size_t align) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
   void AddHole(uint32_t at, uint32_t len) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

   // Logically const: not marked `const` only so the move constructor can steal them.
   // While the object is open and owns its resources these never change; they are
   // only reset (fds to -1) when ownership ends, by `Close()` or by being moved from.
   int fd_lock_;
   int fd_mmap_;
   std::string fs_path_;
   // Mutable so `Read` can be const while holding the lock through a `Scope`.
   mutable absl::Mutex mu_;
   bool has_writes_ ABSL_GUARDED_BY(mu_);
   size_t file_size_ ABSL_GUARDED_BY(mu_);
   // Points to the start of a `K_MAX_FILE_SIZE` virtual memory mapping of the file.
   std::unique_ptr<MmapFileHeader, Unmapper> header_ ABSL_GUARDED_BY(mu_);
};

// zero copy: mmap the file and returns a pointer to the struct in memory.
// If the file does not exist, create it with a size of `MmapFileHeader.kMaxChunkLen`.
// Makes sure the file is the correct:
// * magic number matches
// * version is supported
// * content matches hash
// Returns DATA_LOSS if any of those checks fail.
//
// To prevent several binaries try to use the file at the same time, we create a lock file.
// See `MmapHandle.fd_lock_`. Returns UNAVAILABLE if the file is already locked.
//
// New data can be appended to the end of the file, reserve a virtual memory region of K_MAX_FILE_SIZE first
// so we can grow the file without invalidating pointers to the mmap'ed region.
// The region is aligned to `K_MAPPING_ALIGN` and advised `MADV_HUGEPAGE` (best effort): huge pages are only used
// where the kernel supports them for the file system (eg tmpfs mounted with `huge=advise`, ext4 from Linux 6.16).
//
// TIP: Most tests should manipulate files in `/dev/shm` to bypass disk IO.
absl::StatusOr<MmapHandle> Open(absl::string_view path);

}  // namespace poorberg::storage
