#include "raw/idtree_table.h"

#include <algorithm>
#include <cstring>
#include <limits>

#include "absl/container/flat_hash_set.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"

namespace poorberg::storage {
namespace {

constexpr size_t kTableHeaderLen = sizeof(MemoryIdTreeTable);
constexpr uint32_t kMaxTreeId = MemoryIdTreeTable::kMaxTreeId;

absl::Status ValidateName(absl::string_view name) {
  if (name.empty() || name.find('\0') != absl::string_view::npos) {
    return absl::InvalidArgumentError(absl::StrCat("invalid table name '", name, "'"));
  }
  return absl::OkStatus();
}

// Serializes a `MemoryIdTreeTable` of `total_len` bytes.
// `metas` and `names` must have the same size.
absl::StatusOr<std::vector<char>> BuildBlob(uint32_t total_len, uint32_t next_tree_id,
                                            const std::vector<IdTreeMetadata>& metas,
                                            const std::vector<absl::string_view>& names) {
  size_t needed = kTableHeaderLen + metas.size() * sizeof(IdTreeMetadata);
  for (absl::string_view name : names) needed += name.size() + 1;
  if (needed > total_len) {
    return absl::FailedPreconditionError(absl::StrCat(metas.size(), " tables need ", needed,
                                                      " bytes, the blob only has ", total_len));
  }

  std::vector<char> blob(total_len, 0);
  const MemoryIdTreeTable header{.total_blob_len = total_len,
                                 .entries = static_cast<uint32_t>(metas.size()),
                                 .next_tree_id = next_tree_id};
  std::memcpy(blob.data(), &header, sizeof(header));
  char* cursor = blob.data() + kTableHeaderLen;
  std::copy(metas.begin(), metas.end(), reinterpret_cast<IdTreeMetadata*>(cursor));
  cursor += metas.size() * sizeof(IdTreeMetadata);
  for (absl::string_view name : names) {
    std::copy(name.begin(), name.end(), cursor);
    cursor += name.size() + 1;
  }
  return blob;
}

IdTreeMetadata NewMetadata(uint16_t id) {
  return IdTreeMetadata{
      .ovrflw_ptr = 0, .node_ptr = 0, .next_id = 1, .id = id, .levels = 0, .flags = 0};
}

}  // namespace

size_t IdTreeTable::IndexOf(uint32_t id) const {
  for (size_t i = 0; i < metadata_view_.size(); ++i) {
    if (metadata_view_[i].id == id) return i;
  }
  LOG(FATAL) << "unknown idtree id " << id;
}

IdTreeMetadata& IdTreeTable::WritableMetadata(uint32_t id) { return metadata_view_[IndexOf(id)]; }

const IdTreeMetadata& IdTreeTable::Metadata(uint32_t id) const {
  return metadata_view_[IndexOf(id)];
}

absl::string_view IdTreeTable::TableName(uint32_t id) const { return names_[IndexOf(id)]; }

const absl::flat_hash_map<absl::string_view, uint32_t>& IdTreeTable::TableNames() const {
  return table_names_;
}

absl::StatusOr<std::vector<char>> IdTreeTable::AddTable(absl::string_view name) const {
  if (absl::Status status = ValidateName(name); !status.ok()) return status;
  if (table_names_.contains(name)) {
    return absl::AlreadyExistsError(absl::StrCat("table '", name, "' already exists"));
  }
  const uint32_t id = metadata_blob_->next_tree_id;
  if (id > kMaxTreeId) {
    return absl::ResourceExhaustedError(absl::StrCat("no idtree id left to add '", name, "'"));
  }

  std::vector<IdTreeMetadata> metas(metadata_view_.begin(), metadata_view_.end());
  std::vector<absl::string_view> names = names_;
  metas.push_back(NewMetadata(id));
  names.push_back(name);
  return BuildBlob(metadata_blob_->total_blob_len, id + 1, metas, names);
}

absl::StatusOr<std::vector<char>> IdTreeTable::DelTable(absl::string_view name) const {
  auto it = table_names_.find(name);
  if (it == table_names_.end()) {
    return absl::NotFoundError(absl::StrCat("table '", name, "' does not exist"));
  }
  const size_t index = IndexOf(it->second);
  std::vector<IdTreeMetadata> metas;
  std::vector<absl::string_view> names;
  for (size_t i = 0; i < names_.size(); ++i) {
    if (i == index) continue;
    metas.push_back(metadata_view_[i]);
    names.push_back(names_[i]);
  }
  return BuildBlob(metadata_blob_->total_blob_len, metadata_blob_->next_tree_id, metas, names);
}

absl::StatusOr<IdTreeTable> ReadIdTreeTableFrom(char* buf) {
  if (reinterpret_cast<uintptr_t>(buf) % alignof(IdTreeMetadata) != 0) {
    return absl::InvalidArgumentError("idtree table blob is not alligned");
  }
  IdTreeTable table;
  table.metadata_blob_ = reinterpret_cast<MemoryIdTreeTable*>(buf);
  const uint32_t total_len = table.metadata_blob_->total_blob_len;
  const uint32_t entries = table.metadata_blob_->entries;
  const uint32_t next_tree_id = table.metadata_blob_->next_tree_id;
  if (total_len == 0 || total_len % MemoryIdTreeTable::kMinSize != 0) {
    return absl::DataLossError(absl::StrCat("invalid idtree table length ", total_len));
  }
  if (next_tree_id == 0 || next_tree_id > kMaxTreeId + 1) {
    return absl::DataLossError(absl::StrCat("invalid next idtree id ", next_tree_id));
  }
  const size_t names_start = kTableHeaderLen + size_t{entries} * sizeof(IdTreeMetadata);
  if (names_start > total_len) {
    return absl::DataLossError(absl::StrCat(entries, " idtree entries do not fit in ", total_len));
  }
  table.metadata_view_ =
      std::span<IdTreeMetadata>(reinterpret_cast<IdTreeMetadata*>(buf + kTableHeaderLen), entries);

  const char* cursor = buf + names_start;
  const char* const end = buf + total_len;
  table.names_.reserve(entries);
  absl::flat_hash_set<uint32_t> ids;
  for (size_t i = 0; i < entries; ++i) {
    const char* terminator = static_cast<const char*>(std::memchr(cursor, '\0', end - cursor));
    if (terminator == nullptr) return absl::DataLossError("unterminated idtree table name");
    absl::string_view name(cursor, terminator - cursor);
    const uint32_t id = table.metadata_view_[i].id;
    if (name.empty()) return absl::DataLossError("empty idtree table name");
    if (id == 0) return absl::DataLossError(absl::StrCat("idtree '", name, "' has id 0"));
    if (id >= next_tree_id) {
      return absl::DataLossError(
          absl::StrCat("idtree '", name, "' has id ", id, " but the next id is ", next_tree_id));
    }
    if (!table.table_names_.emplace(name, id).second) {
      return absl::DataLossError(absl::StrCat("duplicate idtree name '", name, "'"));
    }
    if (!ids.insert(id).second) {
      return absl::DataLossError(absl::StrCat("duplicate idtree id ", id));
    }
    table.names_.push_back(name);
    cursor = terminator + 1;
  }
  return table;
}

absl::StatusOr<std::vector<char>> InitIdTreeTable(size_t len,
                                                  const std::vector<std::string>& names) {
  if (len == 0 || len % MemoryIdTreeTable::kMinSize != 0 ||
      len > std::numeric_limits<uint32_t>::max()) {
    return absl::InvalidArgumentError(absl::StrCat("invalid idtree table length ", len));
  }
  if (names.size() > kMaxTreeId) {
    return absl::InvalidArgumentError(absl::StrCat("too many idtrees: ", names.size()));
  }
  absl::flat_hash_set<absl::string_view> seen;
  std::vector<IdTreeMetadata> metas;
  std::vector<absl::string_view> views;
  for (const std::string& name : names) {
    if (absl::Status status = ValidateName(name); !status.ok()) return status;
    if (!seen.insert(name).second) {
      return absl::InvalidArgumentError(absl::StrCat("duplicate table name '", name, "'"));
    }
    metas.push_back(NewMetadata(metas.size() + 1));
    views.push_back(name);
  }
  return BuildBlob(len, metas.size() + 1, metas, views);
}

}  // namespace poorberg::storage
