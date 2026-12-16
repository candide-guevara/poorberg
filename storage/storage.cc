#include "storage.h"

#include <algorithm>
#include <utility>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/status/status_macros.h"
#include "absl/strings/str_cat.h"

namespace poorberg::storage {
namespace {

constexpr size_t kTableOffset = sizeof(MmapFileHeader);
// A new `MemoryIdTreeTable` is this many times larger than needed so tables can be added later.
constexpr size_t kTableGrowth = 2;

size_t AlignUp(size_t value, size_t align) { return (value + align - 1) / align * align; }

bool HasTree(const IdTreeTable& table, uint32_t tree_id) {
  return std::ranges::any_of(table.TableNames(), [tree_id](const auto& entry) { return entry.second == tree_id; });
}

absl::Status TreeNotFound(uint32_t tree_id) {
  return absl::NotFoundError(absl::StrCat("idtree ", tree_id, " not found"));
}

}  // namespace

absl::StatusOr<char*> RawStorage::TreeStorage::Read(size_t at, size_t len) const { return handle_->Read(at, len); }

absl::StatusOr<uint32_t> RawStorage::TreeStorage::Write(const char* buf, size_t len, size_t align) {
  return handle_->SafeWrite(buf, len, align);
}

RawStorage::RawStorage(MmapHandle handle, std::optional<IdTreeTable> tree_table)
    : handle_(std::move(handle)), tree_table_(std::move(tree_table)), tree_storage_(&handle_) {}

RawStorage::RawStorage(RawStorage&& other) noexcept
    : handle_(std::move(other.handle_)), tree_table_(std::move(other.tree_table_)), tree_storage_(&handle_) {
  other.tree_table_.reset();
}

RawStorage::~RawStorage() = default;

absl::StatusOr<RawStorage> RawStorage::Create(absl::string_view path) {
  ABSL_ASSIGN_OR_RETURN(MmapHandle handle, Open(path));
  std::optional<IdTreeTable> tree_table;
  {
    MmapHandle::Scope scope = handle.ReadScope();
    ABSL_ASSIGN_OR_RETURN(tree_table, ReadTreeTable(handle));
  }
  return RawStorage(std::move(handle), std::move(tree_table));
}

absl::Status RawStorage::Close() {
  tree_table_.reset();
  return handle_.Close();
}

absl::StatusOr<std::optional<IdTreeTable>> RawStorage::ReadTreeTable(const MmapHandle& handle) {
  absl::StatusOr<char*> header = handle.Read(kTableOffset, sizeof(MemoryIdTreeTable));
  if (absl::IsOutOfRange(header.status())) return std::nullopt;
  ABSL_RETURN_IF_ERROR(header.status());
  const uint32_t len = reinterpret_cast<const MemoryIdTreeTable*>(*header)->total_blob_len;
  absl::StatusOr<char*> blob = handle.Read(kTableOffset, len);
  if (!blob.ok()) {
    return absl::DataLossError(absl::StrCat("the idtree table does not fit in the file: ", blob.status().message()));
  }
  return ReadIdTreeTableFrom(*blob);
}

absl::StatusOr<IdTree> RawStorage::Tree(uint32_t tree_id) const {
  if (!tree_table_.has_value() || !HasTree(*tree_table_, tree_id)) return TreeNotFound(tree_id);
  IdTreeMetadata& meta = tree_table_->WritableMetadata(tree_id);
  if (meta.ovrflw_ptr == 0) {
    return absl::FailedPreconditionError(absl::StrCat("idtree ", tree_id, " has no overflow page"));
  }
  return IdTree::Create(meta, tree_storage_);
}

absl::StatusOr<uint32_t> RawStorage::GetByName(absl::string_view name) const {
  if (tree_table_.has_value()) {
    const auto it = tree_table_->TableNames().find(name);
    if (it != tree_table_->TableNames().end()) return it->second;
  }
  return absl::NotFoundError(absl::StrCat("no idtree named '", name, "'"));
}

absl::StatusOr<char*> RawStorage::ReadBlob(uint32_t tree_id, uint32_t id) const {
  ABSL_ASSIGN_OR_RETURN(const IdTree tree, Tree(tree_id));
  const uint32_t offset = tree.Get(id);
  if (offset == 0) return absl::NotFoundError(absl::StrCat("id ", id, " not found in idtree ", tree_id));
  return handle_.Read(offset, 0);
}

void RawStorage::Scan(uint32_t tree_id, Scanner scanner) const {
  const absl::StatusOr<IdTree> tree = Tree(tree_id);
  CHECK_OK(tree.status());
  std::vector<char*> blobs;
  tree->Scan([&](std::span<const uint32_t> ids, std::span<const uint32_t> vals) {
    blobs.resize(vals.size());
    std::ranges::transform(vals, blobs.begin(),
                           [this](uint32_t val) { return val == 0 ? nullptr : handle_.OffsetToAddr(val); });
    return scanner(ids, blobs);
  });
}

absl::StatusOr<uint32_t> RawStorage::WriteBlob(uint32_t tree_id, const char* buf, size_t len) {
  if (len == 0) return absl::InvalidArgumentError("blobs cannot be empty");
  ABSL_ASSIGN_OR_RETURN(IdTree tree, Tree(tree_id));
  ABSL_ASSIGN_OR_RETURN(const uint32_t offset, handle_.SafeWrite(buf, len, 0));
  absl::StatusOr<uint32_t> id = tree.Add(offset);
  if (!id.ok()) {
    const absl::Status cleared = handle_.UnsafeClear(offset, len);
    LOG_IF(ERROR, !cleared.ok()) << "cannot clear the blob of a failed write: " << cleared;
  }
  return id;
}

absl::Status UnsafeRawStorage::CreateIdTrees(const std::vector<std::string>& names, bool new_file) {
  if (new_file != !tree_table_.has_value()) {
    return absl::FailedPreconditionError(new_file ? "the file already has an idtree table"
                                                  : "the file has no idtree table");
  }
  if (new_file) {
    size_t needed = sizeof(MemoryIdTreeTable) + names.size() * sizeof(IdTreeMetadata);
    for (const std::string& name : names) needed += name.size() + 1;
    ABSL_ASSIGN_OR_RETURN(const std::vector<char> blob,
                          InitIdTreeTable(AlignUp(kTableGrowth * needed, MemoryIdTreeTable::kMinSize), names));
    ABSL_ASSIGN_OR_RETURN(const uint32_t offset, handle_.SafeWrite(blob.data(), blob.size(), alignof(IdTreeMetadata)));
    if (offset != kTableOffset) {
      ABSL_RETURN_IF_ERROR(handle_.UnsafeClear(offset, blob.size()));
      return absl::InternalError(absl::StrCat("the idtree table was written at ", offset, " instead of ", kTableOffset));
    }
    ABSL_ASSIGN_OR_RETURN(tree_table_, ReadTreeTable(handle_));
  } else if (!names.empty()) {
    IdTreeTable current = *tree_table_;
    std::vector<char> blob;
    for (const std::string& name : names) {
      ABSL_ASSIGN_OR_RETURN(std::vector<char> next, current.AddTable(name));
      blob = std::move(next);
      ABSL_ASSIGN_OR_RETURN(current, ReadIdTreeTableFrom(blob.data()));
    }
    ABSL_RETURN_IF_ERROR(WriteTreeTable(blob));
  }
  return AllocateOverflowPages();
}

absl::Status UnsafeRawStorage::DeleteIdTrees(const std::vector<uint32_t>& ids) {
  if (ids.empty()) return absl::OkStatus();
  if (!tree_table_.has_value()) return TreeNotFound(ids.front());
  IdTreeTable current = *tree_table_;
  std::vector<char> blob;
  for (uint32_t id : ids) {
    if (!HasTree(current, id)) return TreeNotFound(id);
    ABSL_ASSIGN_OR_RETURN(std::vector<char> next, current.DelTable(current.TableName(id)));
    blob = std::move(next);
    ABSL_ASSIGN_OR_RETURN(current, ReadIdTreeTableFrom(blob.data()));
  }
  return WriteTreeTable(blob);
}

absl::StatusOr<IdTree> UnsafeRawStorage::GetIdTree(uint32_t tree_id) const { return Tree(tree_id); }

absl::Status UnsafeRawStorage::WriteTreeTable(const std::vector<char>& blob) {
  ABSL_RETURN_IF_ERROR(handle_.UnsafeWrite(blob.data(), kTableOffset, blob.size()).status());
  ABSL_ASSIGN_OR_RETURN(tree_table_, ReadTreeTable(handle_));
  if (!tree_table_.has_value()) return absl::DataLossError("the idtree table cannot be read back");
  return absl::OkStatus();
}

absl::Status UnsafeRawStorage::AllocateOverflowPages() {
  for (const auto& [name, id] : tree_table_->TableNames()) {
    IdTreeMetadata& meta = tree_table_->WritableMetadata(id);
    if (meta.ovrflw_ptr == 0) {
      ABSL_RETURN_IF_ERROR(IdTree::Create(meta, tree_storage_).status());
    }
  }
  return absl::OkStatus();
}

}  // namespace poorberg::storage
