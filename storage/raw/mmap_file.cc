#include "raw/mmap_file.h"

#include <fcntl.h>
#include <openssl/evp.h>
#include <openssl/md5.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <new>
#include <vector>

#include "absl/log/check.h"
#include "absl/status/status_macros.h"
#include "absl/strings/str_cat.h"

namespace poorberg::storage {
namespace {

constexpr size_t kHeaderLen = sizeof(MmapFileHeader);
constexpr size_t kPageSize = 4096;

absl::Status ErrnoStatus(absl::string_view what, absl::string_view path) {
  const int err = errno;
  return absl::ErrnoToStatus(err, absl::StrCat(what, " '", path, "'"));
}

size_t AlignUp(size_t value, size_t align) {
  return align <= 1 ? value : (value + align - 1) & ~(align - 1);
}

// Hashes the header (minus `md5_hash`) and the blob region up to `write_head`, skipping holes.
// Tolerates corrupt (overlapping or out of bounds) hole entries.
absl::StatusOr<std::array<uint8_t, 16>> ComputeHash(const MmapFileHeader& header) {
  const char* base = reinterpret_cast<const char*>(&header);
  std::vector<std::pair<uint32_t, uint32_t>> holes;
  for (const auto& hole : header.holes) {
    if (hole.first != 0 && hole.second != 0) holes.push_back(hole);
  }
  std::sort(holes.begin(), holes.end());

  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
  if (ctx == nullptr || EVP_DigestInit_ex(ctx.get(), EVP_md5(), nullptr) != 1) {
    return absl::InternalError("cannot initialize md5 digest");
  }
  bool ok = EVP_DigestUpdate(ctx.get(), base + sizeof(header.md5_hash),
                             kHeaderLen - sizeof(header.md5_hash)) == 1;
  size_t cursor = kHeaderLen;
  const size_t end = header.write_head;
  for (const auto& [start, len] : holes) {
    if (start > cursor && cursor < end) {
      ok &= EVP_DigestUpdate(ctx.get(), base + cursor, std::min<size_t>(start, end) - cursor) == 1;
    }
    cursor = std::max<size_t>(cursor, size_t{start} + len);
  }
  if (cursor < end) ok &= EVP_DigestUpdate(ctx.get(), base + cursor, end - cursor) == 1;

  std::array<uint8_t, 16> hash;
  static_assert(sizeof(hash) == MD5_DIGEST_LENGTH);
  if (!ok || EVP_DigestFinal_ex(ctx.get(), hash.data(), nullptr) != 1) {
    return absl::InternalError("cannot compute md5 digest");
  }
  return hash;
}

absl::Status ValidateHeader(const MmapFileHeader& header, size_t file_size,
                            absl::string_view path) {
  if (header.magic_number != K_MAGIC_NUMBER) {
    return absl::DataLossError(absl::StrCat("bad magic number in '", path, "'"));
  }
  if (header.major_version != MmapFileHeader::kMajorVers ||
      header.minor_version > MmapFileHeader::kMinorVers) {
    return absl::DataLossError(absl::StrCat("unsupported version ", header.major_version, ".",
                                            header.minor_version, " in '", path, "'"));
  }
  if (header.write_head < kHeaderLen || header.write_head > file_size) {
    return absl::DataLossError(absl::StrCat("bad write_head in '", path, "'"));
  }
  for (const auto& [start, len] : header.holes) {
    if (start == 0) continue;
    if (start < kHeaderLen || size_t{start} + len > header.write_head) {
      return absl::DataLossError(absl::StrCat("bad hole entry in '", path, "'"));
    }
  }
  ABSL_ASSIGN_OR_RETURN(const auto hash, ComputeHash(header));
  if (hash != header.md5_hash) {
    return absl::DataLossError(absl::StrCat("hash mismatch in '", path, "'"));
  }
  return absl::OkStatus();
}

// Closes `fd` when going out of scope unless released.
class FdCloser {
 public:
  explicit FdCloser(int fd) : fd_(fd) {}
  ~FdCloser() {
    if (fd_ >= 0) close(fd_);
  }
  int get() const { return fd_; }
  int release() { return std::exchange(fd_, -1); }

 private:
  int fd_;
};

// Maps the whole `K_MAX_FILE_SIZE` region of `fd` at a multiple of `K_MAPPING_ALIGN`: reserves a
// larger address range (no memory is allocated), maps the file over its aligned part and releases
// the rest.
void* MapAligned(int fd) {
  const size_t reserved_len = K_MAX_FILE_SIZE + K_MAPPING_ALIGN;
  void* reserved =
      mmap(nullptr, reserved_len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (reserved == MAP_FAILED) return MAP_FAILED;
  char* const start = static_cast<char*>(reserved);
  char* const aligned =
      reinterpret_cast<char*>(AlignUp(reinterpret_cast<uintptr_t>(start), K_MAPPING_ALIGN));
  void* addr =
      mmap(aligned, K_MAX_FILE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
  if (addr == MAP_FAILED) {
    const int error = errno;
    munmap(reserved, reserved_len);
    errno = error;
    return MAP_FAILED;
  }
  char* const end = aligned + K_MAX_FILE_SIZE;
  if (aligned > start) munmap(start, aligned - start);
  if (start + reserved_len > end) munmap(end, start + reserved_len - end);
  // Only a hint: fails with EINVAL on kernels without transparent huge pages.
  madvise(addr, K_MAX_FILE_SIZE, MADV_HUGEPAGE);
  return addr;
}

}  // namespace

void MmapHandle::Unmapper::operator()(MmapFileHeader* header) const {
  munmap(header, K_MAX_FILE_SIZE);
}

MmapHandle::Scope::Scope(Scope&& other) noexcept
    : handle_(std::exchange(other.handle_, nullptr)), mode_(other.mode_) {}

MmapHandle::Scope::~Scope() {
  if (handle_ == nullptr) return;
  if (mode_ == Mode::kRead) {
    handle_->mu_.unlock_shared();
    return;
  }
  if (mode_ == Mode::kWriteFlush) CHECK_OK(handle_->Flush());
  handle_->mu_.unlock();
}

MmapHandle::MmapHandle(int fd_lock, int fd_mmap, std::string fs_path, MmapFileHeader* header,
                       size_t file_size)
    : fd_lock_(fd_lock),
      fd_mmap_(fd_mmap),
      fs_path_(std::move(fs_path)),
      has_writes_(false),
      file_size_(file_size),
      header_(header) {}

MmapHandle::MmapHandle(MmapHandle&& other) noexcept
    : fd_lock_(std::exchange(other.fd_lock_, -1)),
      fd_mmap_(std::exchange(other.fd_mmap_, -1)),
      fs_path_(std::move(other.fs_path_)),
      has_writes_(other.has_writes_),
      file_size_(other.file_size_),
      header_(std::move(other.header_)) {}

MmapHandle::~MmapHandle() {
  if (header_ != nullptr) CHECK_OK(Close());
}

MmapHandle::Scope MmapHandle::ReadScope() {
  mu_.lock_shared();
  return Scope(this, Scope::Mode::kRead);
}

MmapHandle::Scope MmapHandle::WriteScope(bool end_scope_flush) {
  mu_.lock();
  has_writes_ = true;
  return Scope(this, end_scope_flush ? Scope::Mode::kWriteFlush : Scope::Mode::kWrite);
}

absl::Status MmapHandle::CheckOpen() const {
  if (header_ == nullptr) return absl::FailedPreconditionError("handle is closed");
  return absl::OkStatus();
}

absl::Status MmapHandle::CheckBlobRange(size_t at, size_t len) const {
  ABSL_RETURN_IF_ERROR(CheckOpen());
  if (at < kHeaderLen || at > header_->write_head || len > header_->write_head - at) {
    return absl::OutOfRangeError(absl::StrCat("range [", at, ", ", at, "+", len,
                                              ") is outside of the blob region [", kHeaderLen, ", ",
                                              header_->write_head, ")"));
  }
  return absl::OkStatus();
}

absl::StatusOr<char*> MmapHandle::Read(size_t at, size_t len) const {
  ABSL_RETURN_IF_ERROR(CheckBlobRange(at, len));
  return base() + at;
}

absl::Status MmapHandle::EnsureFileSize(size_t min_size) {
  if (min_size <= file_size_) return absl::OkStatus();
  const size_t new_size = std::min(std::max(file_size_ * 2, min_size), K_MAX_FILE_SIZE);
  if (ftruncate(fd_mmap_, new_size) != 0) return ErrnoStatus("cannot grow", fs_path_);
  file_size_ = new_size;
  return absl::OkStatus();
}

absl::Status MmapHandle::Flush() const {
  if (msync(base(), file_size_, MS_SYNC) != 0) return ErrnoStatus("cannot msync", fs_path_);
  return absl::OkStatus();
}

uint32_t MmapHandle::WriteToHole(const char* buf, size_t len, size_t align) {
  // Best fit: the smallest hole that can hold the aligned blob.
  std::pair<uint32_t, uint32_t>* best = nullptr;
  for (auto& hole : header_->holes) {
    if (hole.first == 0) continue;
    if (AlignUp(hole.first, align) + len > size_t{hole.first} + hole.second) continue;
    if (best == nullptr || hole.second < best->second) best = &hole;
  }
  if (best == nullptr) return 0;

  const auto [hole_start, hole_len] = std::exchange(*best, {0, 0});
  const size_t hole_end = size_t{hole_start} + hole_len;
  const size_t start = AlignUp(hole_start, align);
  // Holes are zeroed out so the padding is already zero.
  std::memcpy(base() + start, buf, len);
  AddHole(start + len, hole_end - start - len);
  AddHole(hole_start, start - hole_start);
  return start;
}

void MmapHandle::AddHole(uint32_t at, uint32_t len) {
  if (len == 0) return;
  size_t start = at;
  size_t end = size_t{at} + len;
  // Holes are kept disjoint and non-adjacent so a region can never be handed out twice.
  for (bool merged = true; merged;) {
    merged = false;
    for (auto& hole : header_->holes) {
      if (hole.first == 0) continue;
      const size_t hole_end = size_t{hole.first} + hole.second;
      if (hole.first > end || hole_end < start) continue;
      start = std::min<size_t>(start, hole.first);
      end = std::max(end, hole_end);
      hole = {0, 0};
      merged = true;
    }
  }
  for (auto& hole : header_->holes) {
    if (hole.first == 0) {
      hole = {static_cast<uint32_t>(start), static_cast<uint32_t>(end - start)};
      return;
    }
  }
  // No free slot: the hole is not tracked, that is OK.
}

absl::StatusOr<uint32_t> MmapHandle::SafeWrite(const char* buf, size_t len, size_t align) {
  ABSL_RETURN_IF_ERROR(CheckOpen());
  if (len > MmapFileHeader::kMaxChunkLen) {
    return absl::FailedPreconditionError(
        absl::StrCat("blob of ", len, " bytes is larger than ", MmapFileHeader::kMaxChunkLen));
  }
  if (align > kPageSize || (align & (align - 1)) != 0) {
    return absl::InvalidArgumentError(absl::StrCat("invalid alignment ", align));
  }

  if (len > 0) {
    if (uint32_t at = WriteToHole(buf, len, align); at != 0) return at;
  }

  const size_t write_head = header_->write_head;
  const size_t start = AlignUp(write_head, align);
  const size_t end = start + len;
  // `write_head` must remain representable as uint32_t.
  if (end >= K_MAX_FILE_SIZE) {
    return absl::FailedPreconditionError(
        absl::StrCat("writing ", len, " bytes at ", start, " goes past the max file size"));
  }
  ABSL_RETURN_IF_ERROR(EnsureFileSize(end));
  std::memset(base() + write_head, 0, start - write_head);
  std::memcpy(base() + start, buf, len);
  header_->write_head = end;
  return start;
}

absl::StatusOr<uint32_t> MmapHandle::UnsafeWrite(const char* buf, size_t at, size_t len) {
  ABSL_RETURN_IF_ERROR(CheckBlobRange(at, len));
  std::memcpy(base() + at, buf, len);
  return at;
}

absl::Status MmapHandle::UnsafeClear(size_t at, size_t len) {
  ABSL_RETURN_IF_ERROR(CheckBlobRange(at, len));
  std::memset(base() + at, 0, len);
  AddHole(at, len);
  return absl::OkStatus();
}

absl::Status MmapHandle::Close() {
  absl::MutexLock lock(mu_);
  ABSL_RETURN_IF_ERROR(CheckOpen());
  if (has_writes_) {
    ABSL_ASSIGN_OR_RETURN(header_->md5_hash, ComputeHash(*header_));
    ABSL_RETURN_IF_ERROR(Flush());
  }
  header_.reset();
  absl::Status status;
  if (close(fd_mmap_) != 0) status = ErrnoStatus("cannot close", fs_path_);
  // Closing the descriptor releases the flock.
  if (close(fd_lock_) != 0 && status.ok()) status = ErrnoStatus("cannot close lock for", fs_path_);
  fd_mmap_ = fd_lock_ = -1;
  return status;
}

absl::StatusOr<MmapHandle> Open(absl::string_view path) {
  const std::string fs_path(path);
  const std::string lock_path = absl::StrCat(fs_path, ".lock");

  FdCloser fd_lock(open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644));
  if (fd_lock.get() < 0) return ErrnoStatus("cannot open lock", lock_path);
  if (flock(fd_lock.get(), LOCK_EX | LOCK_NB) != 0) {
    if (errno == EWOULDBLOCK) {
      return absl::UnavailableError(absl::StrCat("'", fs_path, "' is locked by another user"));
    }
    return ErrnoStatus("cannot lock", lock_path);
  }

  FdCloser fd_mmap(open(fs_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644));
  if (fd_mmap.get() < 0) return ErrnoStatus("cannot open", fs_path);
  struct stat st;
  if (fstat(fd_mmap.get(), &st) != 0) return ErrnoStatus("cannot stat", fs_path);
  size_t file_size = st.st_size;
  const bool is_new = file_size == 0;
  if (is_new) {
    file_size = MmapFileHeader::kMaxChunkLen;
    if (ftruncate(fd_mmap.get(), file_size) != 0) return ErrnoStatus("cannot size", fs_path);
  }
  else if (file_size < kHeaderLen || file_size > K_MAX_FILE_SIZE) {
    return absl::DataLossError(absl::StrCat("'", fs_path, "' has an invalid size ", file_size));
  }

  // Map the whole virtual region upfront so growing the file never moves the mapping.
  // Pages past the end of the file are never touched since accesses are bounded by `write_head`.
  void* addr = MapAligned(fd_mmap.get());
  if (addr == MAP_FAILED) return ErrnoStatus("cannot mmap", fs_path);
  std::unique_ptr<MmapFileHeader, MmapHandle::Unmapper> header(static_cast<MmapFileHeader*>(addr));

  if (is_new) {
    new (addr) MmapFileHeader{
        .md5_hash = {},
        .magic_number = K_MAGIC_NUMBER,
        .write_head = kHeaderLen,
        .major_version = MmapFileHeader::kMajorVers,
        .minor_version = MmapFileHeader::kMinorVers,
        .holes = {},
        .padding = {},
    };
    ABSL_ASSIGN_OR_RETURN(header->md5_hash, ComputeHash(*header));
    if (msync(addr, kHeaderLen, MS_SYNC) != 0) return ErrnoStatus("cannot msync", fs_path);
  }
  else {
    ABSL_RETURN_IF_ERROR(ValidateHeader(*header, file_size, fs_path));
  }

  return MmapHandle(fd_lock.release(), fd_mmap.release(), fs_path, header.release(), file_size);
}

}  // namespace poorberg::storage
