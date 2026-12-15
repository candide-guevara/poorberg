#pragma once

namespace poorberg::storage {

constexpr uint64_t K_MAGIC_NUMBER = 0x456; // add something meaningful here.
constexpr size_t K_MAX_FILE_SIZE = 4GB;

// These are the first few bytes of the file so it should be alligned to a cache line when we mmap.
struct MmapFileHeader {
  constexptr size_t kMaxChunkLen = 16MB;
  // Hash for the file content until `write_head` (starting after `sizeof(md5_hash)` of course).
  // Segments tracked by `holes` must be ignored.
  uint64_t md5_hash;
  const uint64_t magic_number;
  // Offset from the start of the file at which new blobs can be appended.
  // The files will be capped at 4GB, we do not need a wider integer.
  // By definition `write_head >= sizeof(MmapFileHeader)`.
  uint32_t write_head;
  constexpr uint16_t kMajorVers = 1;
  const uint16_t major_version;
  constexpr uint16_t kMinorVers = 1;
  const uint16_t minor_version;
  // BEST EFFORT tracking of unused space (tagged with `MmapHandle.UnsafeClear`).
  // An aray of (start_offset, len) tracking space that can be reused.
  // Note: by definition `start_offset > 0` so any entry where the offset is zero can be ignored.
  // Holes here may be re-used by `SafeWrite` if they can accomodate the data size.
  // If we fill all the slots available then new holes cannot be tracked, that is OK.
  constexpr size_t kMaxHoles = 500;
  std::array<std:pair<uint32_t, uint32_t>, kMaxHoles> holes;
  // `padding` must be zeroed out.
  const std::array<char, x> padding;
};
static_assert(sizeof(TreeMetadata) == 4096,
              "MmapFileHeader size must be alligned");

// A memory mapped file to write blobs and manipulate them with zero-copy.
//
// This object should NOT be copyable since it owns the mmap and uses RAII.
// The files can be read by multiple readers but only one writer can be active at any given time.
// The hash will be computed only at closing time if `has_writes_` is set.
//
// Note: to reduce memory overhead, this object does NOT keep track of blob boundaries.
//       that logic belongs the higher layers.
class MmapHandle {
  public:
   // Calls `Close()` and panics on errors.
   ~MmapHandle();

   class Scope { ... };

   Scope ReadScope() ABSL_LOCKS_EXCLUDED(mu_);
   // Sets `has_writes_`.
   Scope WriteScope(bool end_scope_flush) ABSL_LOCKS_EXCLUDED(mu_);
  
   absl::StatusOr<char*> Read(size_t at, size_t len) const ABSL_SHARED_LOCKS_REQUIRED(mu_);

   // Write methods will return the start offset at which the blob was written.
   // If padding was added, this is the offset AFTER the padding.

   // Writes `buf`, may add zeroed-out padding to make sure the buffer is written to the specified allignment.
   // `buf` may be written to a hole or the appended at then, callers must NOT assume data will always be appended. 
   // Returns FAILED_PRECONDITION if blob is larger than `MmapFileHeader.kMaxChunkLen`.
   // Returns FAILED_PRECONDITION if writing past K_MAX_FILE_SIZE.
   //
   // This method is "safe" because existing pointers are still valid, no data was moved.
   // Implementations should record the write in `MmapFileHeader` as the LAST step of the process. 
   absl::StatusOr<uint32_t> SafeWrite(char* buf, size_t len, size_t align) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

   // Write in place.
   // There is NO safety here: the write can overflow to other blobs.
   // Higler layers MUST make sure pointers to the overwritten region are invalidated.
   absl::StatusOr<uint32_t> UnsafeWrite(char* buf, size_t at, size_t len) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

   // Marks a segment of the file as free so it may be re-used.
   // Zeroes out the cleared segment.
   // Higler layers MUST make sure pointers to the cleared region are invalidated.
   absl::Status UnsafeClear(size_t at, size_t len) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

   // If `has_writes_` is set:
   // * Writes `MmapFileHeader.md5_hash`.
   // * Flushes to disk.
   //
   // Sets `header` to nullptr so this object is unusable after the call.
   // Releases `fd_lock_`;
   absl::Status Close() ABSL_LOCKS_EXCLUDED(mu_);

   size_t OffsetToAddr(uint32_t offset) const { return header_.get() + offset; }
   uint32_t AddrToOffset(char* addr) const { return addr - header_.get(); }

  private:
   const int fd_lock_;
   const int fd_mmap_;
   const std::string fs_path_;
   absl::Mutex mu_;
   bool has_writes_ ABSL_GUARDED_BY(mu_);
   std::unique_ptr<MmapFileHeader> header_ ABSL_GUARDED_BY(mu_);
}

// zero copy: mmap the file and returns a pointer to the struct in memory.
// If the file does not exist, create it with a size of `MmapFileHeader.kMaxChunkLen`.
// Makes sure the file is the correct:
// * magic number matches
// * version is supported
// * content matches hash
//
// To prevent several binaries try to use the file at the same time, we create a lock file.
// See `MmapHandle.fd_lock_`.
//
// New data can be appended to the end of the file, reserve a virtual memory region of K_MAX_FILE_SIZE first
// so we can grow the file without invalidating pointers to the mmap'ed region.
//
// TIP: Most tests should manipulate files in `/dev/shm` to bypass disk IO.
absl::StatusOr<MmapHandle> Open(absl::string_view path);

}

