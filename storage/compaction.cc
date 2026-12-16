#include "compaction.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <utility>
#include <vector>

#include "absl/log/check.h"
#include "absl/status/status_macros.h"
#include "absl/strings/str_cat.h"

namespace poorberg::storage {

absl::StatusOr<Compaction> Compaction::Create(BlobLen* len, absl::string_view path) {
  CHECK(len != nullptr);
  ABSL_ASSIGN_OR_RETURN(RawStorage source, RawStorage::Create(path));
  return Compaction(len, std::string(path), std::move(source));
}

absl::Status Compaction::Run() {
  if (done_) return absl::FailedPreconditionError(absl::StrCat(path_, " was already compacted"));
  const std::string dest_path = absl::StrCat(path_, K_COMPACTION_SUFFIX);
  // Holding the lock of `path_` guarantees that nobody else uses a stale copy.
  std::error_code ignored;
  std::filesystem::remove(dest_path, ignored);

  absl::Status status = WriteCompacted(dest_path);
  if (status.ok() && std::rename(dest_path.c_str(), path_.c_str()) != 0) {
    status = absl::ErrnoToStatus(errno, absl::StrCat("cannot rename ", dest_path, " to ", path_));
  }
  if (!status.ok()) std::filesystem::remove(dest_path, ignored);
  std::filesystem::remove(absl::StrCat(dest_path, ".lock"), ignored);
  ABSL_RETURN_IF_ERROR(status);

  done_ = true;
  return source_.Close();
}

absl::Status Compaction::WriteCompacted(const std::string& dest_path) {
  ABSL_ASSIGN_OR_RETURN(RawStorage dest, RawStorage::Create(dest_path));
  const absl::Status status = Copy(dest);
  const absl::Status closed = dest.Close();
  ABSL_RETURN_IF_ERROR(status);
  return closed;
}

absl::Status Compaction::Copy(RawStorage& dest) {
  const MmapHandle::Scope read_scope = source_.ReadScope();
  const MmapHandle::Scope write_scope = dest.WriteScope(false);
  if (!source_.tree_table_.has_value()) return absl::OkStatus();

  // The table is copied as-is (same size, ids and names), the tree pointers are rewritten by `CopyTree`.
  ABSL_ASSIGN_OR_RETURN(char* table, source_.handle_.Read(RawStorage::kTreeTableOffset, sizeof(MemoryIdTreeTable)));
  const uint32_t table_len = reinterpret_cast<const MemoryIdTreeTable*>(table)->total_blob_len;
  ABSL_ASSIGN_OR_RETURN(table, source_.handle_.Read(RawStorage::kTreeTableOffset, table_len));
  ABSL_ASSIGN_OR_RETURN(const uint32_t at, dest.handle_.SafeWrite(table, table_len, alignof(IdTreeMetadata)));
  if (at != RawStorage::kTreeTableOffset) {
    return absl::InternalError(
        absl::StrCat("the idtree table was written at ", at, " instead of ", RawStorage::kTreeTableOffset));
  }
  ABSL_ASSIGN_OR_RETURN(dest.tree_table_, RawStorage::ReadTreeTable(dest.handle_));
  if (!dest.tree_table_.has_value()) return absl::DataLossError("the copied idtree table cannot be read back");

  std::vector<uint32_t> tree_ids;
  for (const auto& [name, id] : source_.tree_table_->TableNames()) tree_ids.push_back(id);
  std::ranges::sort(tree_ids);
  // Trees without an overflow page are empty, their metadata is copied as-is.
  std::erase_if(tree_ids, [this](uint32_t id) { return source_.tree_table_->Metadata(id).ovrflw_ptr == 0; });
  // All the trees are written before the blobs so that the nodes are packed together (many reads, few writes).
  for (uint32_t tree_id : tree_ids) ABSL_RETURN_IF_ERROR(CopyTree(tree_id, dest));
  MovedBlobs moved;
  for (uint32_t tree_id : tree_ids) ABSL_RETURN_IF_ERROR(MoveBlobs(tree_id, dest, moved));
  return absl::OkStatus();
}

absl::Status Compaction::CopyTree(uint32_t tree_id, RawStorage& dest) {
  ABSL_ASSIGN_OR_RETURN(const IdTree tree, source_.Tree(tree_id));
  ABSL_ASSIGN_OR_RETURN(const IdTree::PositionIndependentIdTree compacted, tree.Compact());
  const std::vector<char>& buffer = compacted.buffer;
  ABSL_ASSIGN_OR_RETURN(const uint32_t at, dest.handle_.SafeWrite(buffer.data(), buffer.size(), IdTree::kBlockAlign));
  ABSL_ASSIGN_OR_RETURN(char* written, dest.handle_.Read(at, buffer.size()));
  ABSL_RETURN_IF_ERROR(compacted.WriteData(written, at));
  return compacted.WriteMetadata(dest.tree_table_->WritableMetadata(tree_id), at);
}

absl::Status Compaction::MoveBlobs(uint32_t tree_id, RawStorage& dest, MovedBlobs& moved) {
  ABSL_ASSIGN_OR_RETURN(const IdTree copy, dest.Tree(tree_id));
  absl::Status status;
  copy.UnsafeScan([&](std::span<const uint32_t>, std::span<uint32_t> vals) {
    for (uint32_t& val : vals) {
      if (val == 0) continue;
      absl::StatusOr<uint32_t> moved_to = MoveBlob(tree_id, val, dest, moved);
      if (!moved_to.ok()) {
        status = moved_to.status();
        return false;
      }
      val = *moved_to;
    }
    return true;
  });
  return status;
}

absl::StatusOr<uint32_t> Compaction::MoveBlob(uint32_t tree_id, uint32_t offset, RawStorage& dest,
                                              MovedBlobs& moved) {
  if (const auto it = moved.find(offset); it != moved.end()) return it->second;
  ABSL_ASSIGN_OR_RETURN(char* blob, source_.handle_.Read(offset, 0));
  ABSL_ASSIGN_OR_RETURN(const size_t len, len_->Len(tree_id, blob));
  if (len == 0 || !source_.handle_.Read(offset, len).ok()) {
    return absl::DataLossError(absl::StrCat("blob at ", offset, " of idtree ", tree_id, " has an invalid length ", len));
  }
  ABSL_ASSIGN_OR_RETURN(const uint32_t moved_to, dest.handle_.SafeWrite(blob, len, 0));
  moved.emplace(offset, moved_to);
  return moved_to;
}

}  // namespace poorberg::storage
