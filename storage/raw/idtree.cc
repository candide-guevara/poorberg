#include "raw/idtree.h"

#include <algorithm>
#include <cstring>
#include <limits>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/status/status_macros.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"

namespace poorberg::storage {
namespace {

// Ids are strictly positive so a zero marks the end of the packed (sorted) prefix of a node.
// `id < key` where a zero key (empty slot) is +infinity. Branchless: zero wraps around to the
// largest value.
bool LessThanKey(uint32_t id, uint32_t key) { return key - 1u >= id; }

// The `std::upper_bound` index of `id` in `LEN` packed ascending keys (aka the number of keys <=
// `id`). A branchless count that the compiler can vectorize: much faster than a binary search on a
// node.
template <size_t LEN>
size_t UpperBoundInNode(const uint32_t* keys, uint32_t id) {
  size_t count = 0;
  for (size_t i = 0; i < LEN; ++i) count += !LessThanKey(id, keys[i]);
  return count;
}

// The `std::upper_bound` index of `id` in `LEN` packed ascending keys made of whole cache lines of
// `LINE_KEYS`. Bisects on the first key of each line (conditional moves), then counts in that line:
// a binary search down to a single key has a longer dependency chain.
template <size_t LEN, size_t LINE_KEYS>
size_t UpperBoundByLine(const uint32_t* keys, uint32_t id) {
  static_assert(LEN % LINE_KEYS == 0);
  size_t base = 0;
  size_t lines = LEN / LINE_KEYS;
  while (lines > 1) {
    const size_t half = lines / 2;
    base = LessThanKey(id, keys[(base + half) * LINE_KEYS]) ? base : base + half;
    lines -= half;
  }
  return base * LINE_KEYS + UpperBoundInNode<LINE_KEYS>(keys + base * LINE_KEYS, id);
}

// Same as `std::upper_bound` with `LessThanKey` on `len > 0` keys, the comparisons become
// conditional moves.
size_t UpperBound(const uint32_t* keys, size_t len, uint32_t id) {
  const uint32_t* base = keys;
  while (len > 1) {
    const size_t half = len / 2;
    base = LessThanKey(id, base[half]) ? base : base + half;
    len -= half;
  }
  return base - keys + !LessThanKey(id, *base);
}
bool IsSet(uint32_t word) { return word != 0; }

size_t PackedCount(const uint32_t* words, size_t len) {
  return std::partition_point(words, words + len, IsSet) - words;
}

// The leaves of a 2 level block and the keys of the level above them.
// For a 3 level tree, `keys` are in the top block and `ids`/`vals` in a chunk.
struct BlockView {
  uint32_t* keys;
  uint32_t* ids;
  uint32_t* vals;
};

size_t AlignUp(size_t value, size_t align) { return (value + align - 1) / align * align; }

// Builds a `PositionIndependentIdTree` buffer: offsets are relative to the start of the buffer.
// The capacity is fixed upfront (an upper bound) so that pointers returned by `Read` stay valid.
// Unlike the `IdTreeStorage` contract, the first write is at offset 0: it is always the overflow
// page which is never referenced by a zero-means-null pointer.
class BufferStorage final : public IdTreeStorage {
 public:
  explicit BufferStorage(size_t capacity) : buf_(capacity, 0) {}

  absl::StatusOr<char*> Read(size_t at, size_t len) const override {
    if (at > used_ || len > used_ - at) return absl::OutOfRangeError(absl::StrCat("read at ", at));
    return const_cast<char*>(buf_.data()) + at;
  }

  char* Base() const override { return const_cast<char*>(buf_.data()); }

  absl::StatusOr<uint32_t> Write(const char* buf, size_t len, size_t align) override {
    const size_t at = AlignUp(used_, align);
    if (at + len > buf_.size()) return absl::InternalError("compaction buffer is too small");
    std::memcpy(buf_.data() + at, buf, len);
    used_ = at + len;
    return at;
  }

  // Drops the unused capacity (alignment padding after the last block).
  std::vector<char> Release() && {
    buf_.resize(used_);
    return std::move(buf_);
  }

 private:
  std::vector<char> buf_;
  size_t used_ = 0;
};

template <size_t N, size_t OVF>
class Ops {
 public:
  using Tree = IdTreeReaderTemplate<N, OVF>;
  static constexpr size_t kOvf = Tree::kOverflowEntries;
  static constexpr size_t kBlock = Tree::kBlockEntries;
  static constexpr size_t kChunks = N + 1;
  static constexpr size_t k3Entries = kChunks * kBlock;
  static constexpr size_t k4Entries = kBlock * kBlock;
  static constexpr size_t kBlockWords = Tree::kBlockLen / sizeof(uint32_t);

  static_assert(kOvf > 0 && OVF % Tree::kOverflowEntryLen == 0, "invalid overflow page length");
  // Each growth moves the overflow page plus one entry to a fresh block.
  static_assert(kOvf + 1 <= kBlock, "the overflow page must fit in a single block");
  static constexpr size_t kLineKeys = Tree::kBlockAlign / sizeof(uint32_t);
  static_assert(Tree::kMaxEntries < std::numeric_limits<uint32_t>::max(), "ids must fit uint32_t");
  // `next_id` cannot move past it, so it is never a valid id.
  static constexpr uint32_t kNoMoreIds = std::numeric_limits<uint32_t>::max();

  Ops(IdTreeMetadata& meta, IdTreeStorage& storage)
      : m_(meta), s_(storage), base_(storage.Base()) {}

  uint32_t* Locate(uint32_t id) const {
    if (id == 0 || id >= m_.next_id) return nullptr;
    // The overflow page holds the newest ids (it is only used once the tree is full), so a single
    // comparison tells where `id` can be.
    const BlockView ovf = OverflowView();
    if (ovf.ids[0] != 0 && id >= ovf.ids[0]) return FindInOverflow(ovf, id);
    switch (m_.levels) {
      case 0:
        return nullptr;
      case 2:
        return LocateIn2(id);
      case 3:
        return LocateIn3(id);
      case 4:
        return LocateIn4(id);
      default:
        LOG(FATAL) << "invalid idtree levels " << int{m_.levels};
    }
  }

  // Removes the entry whose value is at `val` if it is in the overflow page.
  // Returns false if `val` is not in the overflow page.
  bool RemoveFromOverflow(uint32_t* val) {
    const BlockView ovf = OverflowView();
    if (val < ovf.vals || val >= ovf.vals + kOvf) return false;
    const size_t pos = val - ovf.vals;
    const size_t count = PackedCount(ovf.ids, kOvf);
    std::memmove(ovf.ids + pos, ovf.ids + pos + 1, (count - pos - 1) * sizeof(uint32_t));
    std::memmove(ovf.vals + pos, ovf.vals + pos + 1, (count - pos - 1) * sizeof(uint32_t));
    ovf.ids[count - 1] = 0;
    ovf.vals[count - 1] = 0;
    return true;
  }

  absl::StatusOr<uint32_t> Add(uint32_t val) {
    const uint32_t id = m_.next_id;
    // Removals from the overflow page free slots, so ids can outgrow `kMaxEntries`.
    if (id == kNoMoreIds)
      return absl::ResourceExhaustedError(absl::StrCat("idtree ", m_.id, " has no more ids"));
    ABSL_RETURN_IF_ERROR(Insert(id, val));
    return id;
  }

  absl::Status AddWithKey(uint32_t key, uint32_t val) {
    if (key < m_.next_id || key == kNoMoreIds) {
      return absl::InvalidArgumentError(absl::StrCat("key ", key, " is not in [", m_.next_id, ", ",
                                                     kNoMoreIds, ") for idtree ", m_.id));
    }
    return Insert(key, val);
  }

  // Appends `id`, which must be in `[next_id, kNoMoreIds)`, and moves `next_id` past it.
  absl::Status Insert(uint32_t id, uint32_t val) {
    if (val == 0) return absl::InvalidArgumentError("idtree values must be strictly positive");
    const BlockView ovf = OverflowView();
    const size_t ovf_count = PackedCount(ovf.ids, kOvf);
    const size_t tree_count = TreeCount();
    if (tree_count < Capacity(m_.levels)) {
      ABSL_RETURN_IF_ERROR(AppendToTree(tree_count, id, val));
    }
    else if (ovf_count < kOvf) {
      AppendToOverflow(ovf, ovf_count, id, val);
    }
    else {
      switch (m_.levels) {
        case 0:
          ABSL_RETURN_IF_ERROR(GrowTo2(id, val));
          break;
        case 2:
          ABSL_RETURN_IF_ERROR(GrowTo3(id, val));
          break;
        case 3:
          ABSL_RETURN_IF_ERROR(GrowTo4(id, val));
          break;
        default:
          return absl::ResourceExhaustedError(
              absl::StrCat("idtree ", m_.id, " is full with ", Tree::kMaxEntries, " entries"));
      }
    }
    m_.next_id = id + 1;
    return absl::OkStatus();
  }

  template <typename F>
  void Scan(F&& scanner) const {
    auto emit = [&](uint32_t* ids, uint32_t* vals, size_t count) {
      return count == 0 ||
             scanner(std::span<const uint32_t>(ids, count), std::span<uint32_t>(vals, count));
    };
    switch (m_.levels) {
      case 2: {
        const BlockView b = Block(m_.node_ptr);
        if (!emit(b.ids, b.vals, PackedCount(b.ids, kBlock))) return;
        break;
      }
      case 3: {
        const BlockView top = Block(m_.node_ptr);
        for (size_t j = 0; j < kChunks && top.vals[j] != 0; ++j) {
          const BlockView chunk = Block(top.vals[j]);
          if (!emit(chunk.ids, chunk.vals, PackedCount(chunk.ids, kBlock))) return;
        }
        break;
      }
      case 4: {
        const BlockView top = Block(m_.node_ptr);
        for (size_t s = 0; s < kBlock && top.ids[s] != 0; ++s) {
          const BlockView sub = Block(top.vals[s]);
          if (!emit(sub.ids, sub.vals, PackedCount(sub.ids, kBlock))) return;
        }
        break;
      }
    }
    const BlockView ovf = OverflowView();
    emit(ovf.ids, ovf.vals, PackedCount(ovf.ids, kOvf));
  }

  using Pit = typename Tree::PositionIndependentIdTree;
  using Entry = std::pair<uint32_t, uint32_t>;

  // Lays out `entries` (sorted by id) contiguously using the smallest layout that holds them.
  static Pit Build(const IdTreeMetadata& source, const std::vector<Entry>& entries) {
    const size_t total = entries.size();
    const uint8_t levels = total <= kOvf ? 0 : total <= kBlock ? 2 : total <= k3Entries ? 3 : 4;
    const size_t in_tree = std::min(total, Capacity(levels));
    const size_t lower_blocks = (in_tree + kBlock - 1) / kBlock;
    const size_t blocks = levels == 0 ? 0 : levels == 2 ? 1 : 1 + lower_blocks;
    BufferStorage buffer(AlignUp(OVF, Tree::kBlockAlign) +
                         blocks * AlignUp(Tree::kBlockLen, Tree::kBlockAlign));

    Pit pit;
    pit.meta = source;
    pit.meta.levels = levels;
    pit.meta.node_ptr = 0;
    const std::vector<char> page(OVF, 0);
    pit.meta.ovrflw_ptr = *buffer.Write(page.data(), page.size(), Tree::kBlockAlign);

    Ops ops(pit.meta, buffer);
    if (in_tree > 0) {
      pit.meta.node_ptr = ops.WriteFirstEntry(entries[0].first, entries[0].second);
      for (size_t i = 1; i < in_tree; ++i)
        CHECK_OK(ops.AppendToTree(i, entries[i].first, entries[i].second));
    }
    const BlockView ovf = ops.OverflowView();
    for (size_t i = in_tree; i < total; ++i)
      AppendToOverflow(ovf, i - in_tree, entries[i].first, entries[i].second);

    // Pointers to the chunks / subtrees are in the values of the top block.
    if (levels > 2) {
      for (size_t j = 0; j < lower_blocks; ++j) {
        pit.rewrite_table.push_back(pit.meta.node_ptr + (N + kBlock + j) * sizeof(uint32_t));
      }
    }
    pit.buffer = std::move(buffer).Release();
    return pit;
  }

  std::string DebugString() const {
    std::string out = absl::StrCat("IdTree id=", m_.id, " levels=", int{m_.levels},
                                   " next_id=", m_.next_id, "\n");
    switch (m_.levels) {
      case 2:
        AppendBlock(out, "  ", Block(m_.node_ptr), m_.node_ptr);
        break;
      case 3: {
        const BlockView top = Block(m_.node_ptr);
        absl::StrAppend(&out, "  top@", m_.node_ptr, " level1=", Keys(top.keys, N), "\n");
        for (size_t j = 0; j < kChunks && top.vals[j] != 0; ++j) {
          AppendBlock(out, "    ", ChunkView(top, j), top.vals[j]);
        }
        break;
      }
      case 4: {
        const BlockView top = Block(m_.node_ptr);
        absl::StrAppend(&out, "  top@", m_.node_ptr, " level1=", Keys(top.keys, N), "\n");
        for (size_t s = 0; s < kBlock && top.ids[s] != 0; ++s) {
          absl::StrAppend(&out, "    subtree ", top.ids[s], "+\n");
          AppendBlock(out, "      ", Block(top.vals[s]), top.vals[s]);
        }
        break;
      }
    }
    const BlockView ovf = OverflowView();
    absl::StrAppend(&out, "  overflow@", m_.ovrflw_ptr, " ",
                    Entries(ovf, PackedCount(ovf.ids, kOvf)), "\n");
    return out;
  }

 private:
  // Unchecked: offsets come from the validated metadata or from the tree itself.
  uint32_t* Words(uint32_t offset) const { return reinterpret_cast<uint32_t*>(base_ + offset); }

  BlockView Block(uint32_t offset) const { return ViewOf(Words(offset)); }
  static BlockView ViewOf(uint32_t* words) { return {words, words + N, words + N + kBlock}; }
  BlockView OverflowView() const {
    uint32_t* words = Words(m_.ovrflw_ptr);
    return {nullptr, words, words + kOvf};
  }

  // Returns the slot of the largest id <= `id`, or -1.
  static ptrdiff_t FloorSlot(const BlockView& b, uint32_t id) {
    const size_t node = UpperBoundInNode<N>(b.keys, id);
    const uint32_t* leaf = b.ids + node * N;
    const size_t k = UpperBoundInNode<N>(leaf, id);
    return k == 0 ? -1 : static_cast<ptrdiff_t>(node * N + k - 1);
  }

  static uint32_t* FindInBlock(const BlockView& b, uint32_t id) {
    const ptrdiff_t slot = FloorSlot(b, id);
    return slot >= 0 && b.ids[slot] == id ? &b.vals[slot] : nullptr;
  }

  // Searches the packed sorted ids of the overflow page (zero terminated).
  static uint32_t* FindInOverflow(const BlockView& b, uint32_t id) {
    size_t k;
    // Only small test configurations do not fill whole cache lines (see the `IdTree`
    // static_assert).
    if constexpr (kOvf % kLineKeys == 0) {
      k = UpperBoundByLine<kOvf, kLineKeys>(b.ids, id);
    }
    else {
      k = UpperBound(b.ids, kOvf, id);
    }
    if (k == 0 || b.ids[k - 1] != id) return nullptr;
    return &b.vals[k - 1];
  }

  uint32_t* LocateIn2(uint32_t id) const { return FindInBlock(Block(m_.node_ptr), id); }

  // The chunk under the level2 node `j`, with the level2 keys of the top block.
  BlockView ChunkView(const BlockView& top, size_t j) const {
    const BlockView chunk = Block(top.vals[j]);
    return {top.ids + j * N, chunk.ids, chunk.vals};
  }

  uint32_t* LocateIn3(uint32_t id) const {
    const BlockView top = Block(m_.node_ptr);
    const size_t j = UpperBoundInNode<N>(top.keys, id);
    if (top.vals[j] == 0) return nullptr;
    return FindInBlock(ChunkView(top, j), id);
  }

  uint32_t* LocateIn4(uint32_t id) const {
    const BlockView top = Block(m_.node_ptr);
    const ptrdiff_t slot = FloorSlot(top, id);
    if (slot < 0) return nullptr;
    return FindInBlock(Block(top.vals[slot]), id);
  }

  static size_t Capacity(uint8_t levels) {
    return levels == 0 ? 0 : levels == 2 ? kBlock : levels == 3 ? k3Entries : k4Entries;
  }

  // Creates the tree structure for `m_.levels` holding a single entry, returns the top block
  // offset.
  uint32_t WriteFirstEntry(uint32_t id, uint32_t val) {
    if (m_.levels == 2) return *WriteNewBlock(id, val);
    const uint32_t top_offset = *WriteBlock(std::vector<uint32_t>(kBlockWords, 0));
    const uint32_t lower = *WriteNewBlock(id, val);
    const BlockView top = Block(top_offset);
    if (m_.levels == 3) {
      top.vals[0] = lower;
    }
    else {
      AppendToBlock(top, 0, id, lower);
    }
    return top_offset;
  }

  size_t TreeCount() const {
    switch (m_.levels) {
      case 2:
        return PackedCount(Block(m_.node_ptr).ids, kBlock);
      case 3: {
        const BlockView top = Block(m_.node_ptr);
        const size_t chunks = PackedCount(top.vals, kChunks);
        return (chunks - 1) * kBlock + PackedCount(Block(top.vals[chunks - 1]).ids, kBlock);
      }
      case 4: {
        const BlockView top = Block(m_.node_ptr);
        const size_t subs = PackedCount(top.ids, kBlock);
        return (subs - 1) * kBlock + PackedCount(Block(top.vals[subs - 1]).ids, kBlock);
      }
    }
    return 0;
  }

  // Appends at `pos` in a 2 level block, the level1 key is written LAST.
  static void AppendToBlock(const BlockView& b, size_t pos, uint32_t id, uint32_t val) {
    b.vals[pos] = val;
    b.ids[pos] = id;
    if (pos % N == 0 && pos > 0) b.keys[pos / N - 1] = id;
  }

  static void AppendToOverflow(const BlockView& ovf, size_t pos, uint32_t id, uint32_t val) {
    ovf.vals[pos] = val;
    ovf.ids[pos] = id;
  }

  absl::StatusOr<uint32_t> WriteBlock(const std::vector<uint32_t>& block) {
    return s_.Write(reinterpret_cast<const char*>(block.data()), Tree::kBlockLen,
                    Tree::kBlockAlign);
  }

  // Writes a new block containing a single entry at position 0.
  absl::StatusOr<uint32_t> WriteNewBlock(uint32_t id, uint32_t val) {
    std::vector<uint32_t> block(kBlockWords, 0);
    AppendToBlock(ViewOf(block.data()), 0, id, val);
    return WriteBlock(block);
  }

  absl::Status AppendToTree(size_t pos, uint32_t id, uint32_t val) {
    const BlockView top = Block(m_.node_ptr);
    const size_t outer = pos / kBlock;
    const size_t inner = pos % kBlock;
    switch (m_.levels) {
      case 2:
        AppendToBlock(top, pos, id, val);
        break;
      case 3:
        if (inner != 0) {
          AppendToBlock(ChunkView(top, outer), inner, id, val);
        }
        else {
          // The chunk padding (keys) stays zeroed.
          ABSL_ASSIGN_OR_RETURN(const uint32_t chunk, WriteNewBlock(id, val));
          // The chunk pointer must be in place before the key that leads to it.
          top.vals[outer] = chunk;
          top.keys[outer - 1] = id;
        }
        break;
      case 4:
        if (inner != 0) {
          AppendToBlock(Block(top.vals[outer]), inner, id, val);
        }
        else {
          ABSL_ASSIGN_OR_RETURN(const uint32_t sub, WriteNewBlock(id, val));
          AppendToBlock(top, outer, id, sub);
        }
        break;
    }
    return absl::OkStatus();
  }

  // Overflow page full and no tree yet: move everything to a new 2 level block.
  absl::Status GrowTo2(uint32_t id, uint32_t val) {
    const BlockView ovf = OverflowView();
    std::vector<uint32_t> block(kBlockWords, 0);
    const BlockView view = ViewOf(block.data());
    for (size_t i = 0; i < kOvf; ++i) AppendToBlock(view, i, ovf.ids[i], ovf.vals[i]);
    AppendToBlock(view, kOvf, id, val);
    ABSL_ASSIGN_OR_RETURN(const uint32_t offset, WriteBlock(block));
    m_.node_ptr = offset;
    m_.levels = 2;
    ClearOverflow(ovf);
    return absl::OkStatus();
  }

  // The 2 level block becomes chunk 0, its level1 keys move to the level2 node 0 of a new top
  // block. The overflow page moves to chunk 1.
  absl::Status GrowTo3(uint32_t id, uint32_t val) {
    const BlockView ovf = OverflowView();
    const BlockView old = Block(m_.node_ptr);

    std::vector<uint32_t> top_words(kBlockWords, 0);
    const BlockView top = ViewOf(top_words.data());
    std::copy(old.keys, old.keys + N, top.ids);
    top.vals[0] = m_.node_ptr;

    std::vector<uint32_t> chunk_words(kBlockWords, 0);
    const BlockView chunk = ViewOf(chunk_words.data());
    const BlockView chunk1{top.ids + N, chunk.ids, chunk.vals};
    for (size_t i = 0; i < kOvf; ++i) AppendToBlock(chunk1, i, ovf.ids[i], ovf.vals[i]);
    AppendToBlock(chunk1, kOvf, id, val);
    ABSL_ASSIGN_OR_RETURN(top.vals[1], WriteBlock(chunk_words));
    top.keys[0] = chunk1.ids[0];
    ABSL_ASSIGN_OR_RETURN(const uint32_t top_offset, WriteBlock(top_words));

    m_.node_ptr = top_offset;
    m_.levels = 3;
    std::memset(old.keys, 0, N * sizeof(uint32_t));
    ClearOverflow(ovf);
    return absl::OkStatus();
  }

  // Each chunk becomes a 2 level subtree (its padding receives its level2 keys from the top block).
  // A new top block points to the subtrees, the overflow page moves to a new subtree.
  absl::Status GrowTo4(uint32_t id, uint32_t val) {
    const BlockView ovf = OverflowView();
    const BlockView old_top = Block(m_.node_ptr);

    std::vector<uint32_t> sub_words(kBlockWords, 0);
    const BlockView sub = ViewOf(sub_words.data());
    for (size_t i = 0; i < kOvf; ++i) AppendToBlock(sub, i, ovf.ids[i], ovf.vals[i]);
    AppendToBlock(sub, kOvf, id, val);
    ABSL_ASSIGN_OR_RETURN(const uint32_t sub_offset, WriteBlock(sub_words));

    std::vector<uint32_t> top_words(kBlockWords, 0);
    const BlockView top = ViewOf(top_words.data());
    for (size_t j = 0; j < kChunks; ++j) {
      AppendToBlock(top, j, Block(old_top.vals[j]).ids[0], old_top.vals[j]);
    }
    AppendToBlock(top, kChunks, sub.ids[0], sub_offset);
    ABSL_ASSIGN_OR_RETURN(const uint32_t top_offset, WriteBlock(top_words));

    // The padding is unused by a 3 level tree, it is safe to fill it before switching.
    for (size_t j = 0; j < kChunks; ++j) {
      std::copy(old_top.ids + j * N, old_top.ids + (j + 1) * N, Block(old_top.vals[j]).keys);
    }
    m_.node_ptr = top_offset;
    m_.levels = 4;
    ClearOverflow(ovf);
    return absl::OkStatus();
  }

  static void ClearOverflow(const BlockView& ovf) {
    // Ids first so that the page is consistent (empty) at all times.
    std::memset(ovf.ids, 0, kOvf * sizeof(uint32_t));
    std::memset(ovf.vals, 0, kOvf * sizeof(uint32_t));
  }

  static std::string Keys(const uint32_t* keys, size_t len) {
    return absl::StrCat("[", absl::StrJoin(keys, keys + PackedCount(keys, len), " "), "]");
  }

  static std::string Entries(const BlockView& b, size_t count) {
    std::string out = "{";
    for (size_t i = 0; i < count; ++i)
      absl::StrAppend(&out, i == 0 ? "" : " ", b.ids[i], ":", b.vals[i]);
    return out + "}";
  }

  static void AppendBlock(std::string& out, absl::string_view indent, const BlockView& b,
                          uint32_t offset) {
    const size_t count = PackedCount(b.ids, kBlock);
    absl::StrAppend(&out, indent, "block@", offset, " keys=", Keys(b.keys, N), "\n");
    for (size_t node = 0; node * N < count; ++node) {
      const BlockView leaf{nullptr, b.ids + node * N, b.vals + node * N};
      absl::StrAppend(&out, indent, "  ", Entries(leaf, std::min(N, count - node * N)), "\n");
    }
  }

  IdTreeMetadata& m_;
  IdTreeStorage& s_;
  char* const base_;
};

}  // namespace

template <size_t N, size_t OVF>
absl::StatusOr<IdTreeReaderTemplate<N, OVF>> IdTreeReaderTemplate<N, OVF>::Create(
    IdTreeMetadata& meta, IdTreeStorage& storage) {
  if (meta.levels != 0 && meta.levels != 2 && meta.levels != 3 && meta.levels != 4) {
    return absl::DataLossError(
        absl::StrCat("idtree ", meta.id, " has invalid levels ", int{meta.levels}));
  }
  if (meta.next_id == 0 || (meta.levels != 0 && meta.node_ptr == 0)) {
    return absl::DataLossError(absl::StrCat("idtree ", meta.id, " has inconsistent metadata"));
  }
  if (meta.ovrflw_ptr == 0) {
    if (meta.levels != 0 || meta.next_id != 1) {
      return absl::DataLossError(absl::StrCat("idtree ", meta.id, " has no overflow page"));
    }
    const std::vector<char> page(kOverflowPageLen, 0);
    ABSL_ASSIGN_OR_RETURN(meta.ovrflw_ptr, storage.Write(page.data(), page.size(), kBlockAlign));
  }
  ABSL_RETURN_IF_ERROR(storage.Read(meta.ovrflw_ptr, kOverflowPageLen).status());
  if (meta.levels != 0) {
    ABSL_RETURN_IF_ERROR(storage.Read(meta.node_ptr, kBlockLen).status());
  }
  return IdTreeReaderTemplate(meta, storage);
}

template <size_t N, size_t OVF>
uint32_t IdTreeReaderTemplate<N, OVF>::Get(uint32_t id) const {
  const uint32_t* val = Ops<N, OVF>(meta_, *storage_).Locate(id);
  return val != nullptr ? *val : 0;
}

template <size_t N, size_t OVF>
void IdTreeReaderTemplate<N, OVF>::Scan(Scanner scanner) const {
  Ops<N, OVF>(meta_, *storage_).Scan(scanner);
}

template <size_t N, size_t OVF>
void IdTreeTemplate<N, OVF>::UnsafeScan(WriteScanner scanner) const {
  Ops<N, OVF>(this->meta_, *this->storage_).Scan(scanner);
}

template <size_t N, size_t OVF>
absl::StatusOr<uint32_t> IdTreeTemplate<N, OVF>::Add(uint32_t val) {
  return Ops<N, OVF>(this->meta_, *this->storage_).Add(val);
}

template <size_t N, size_t OVF>
absl::Status IdTreeTemplate<N, OVF>::AddWithKey(uint32_t key, uint32_t val) {
  return Ops<N, OVF>(this->meta_, *this->storage_).AddWithKey(key, val);
}

template <size_t N, size_t OVF>
absl::Status IdTreeTemplate<N, OVF>::Update(uint32_t id, uint32_t new_val) {
  if (new_val == 0) return absl::InvalidArgumentError("idtree values must be strictly positive");
  Ops<N, OVF> ops(this->meta_, *this->storage_);
  uint32_t* val = ops.Locate(id);
  if (val == nullptr || *val == 0) {
    return absl::NotFoundError(absl::StrCat("id ", id, " not found in idtree ", this->meta_.id));
  }
  *val = new_val;
  return absl::OkStatus();
}

template <size_t N, size_t OVF>
absl::Status IdTreeTemplate<N, OVF>::Remove(uint32_t id) {
  Ops<N, OVF> ops(this->meta_, *this->storage_);
  uint32_t* val = ops.Locate(id);
  if (val == nullptr || *val == 0) {
    return absl::NotFoundError(absl::StrCat("id ", id, " not found in idtree ", this->meta_.id));
  }
  if (!ops.RemoveFromOverflow(val)) *val = 0;
  return absl::OkStatus();
}

template <size_t N, size_t OVF>
std::string IdTreeReaderTemplate<N, OVF>::DebugString() const {
  return Ops<N, OVF>(meta_, *storage_).DebugString();
}

template <size_t N, size_t OVF>
absl::StatusOr<typename IdTreeReaderTemplate<N, OVF>::PositionIndependentIdTree>
IdTreeReaderTemplate<N, OVF>::Compact() const {
  std::vector<std::pair<uint32_t, uint32_t>> entries;
  Ops<N, OVF>(meta_, *storage_)
      .Scan([&](std::span<const uint32_t> ids, std::span<const uint32_t> vals) {
        for (size_t i = 0; i < ids.size(); ++i) {
          if (vals[i] != 0) entries.emplace_back(ids[i], vals[i]);
        }
        return true;
      });
  return Ops<N, OVF>::Build(meta_, entries);
}

namespace {

absl::Status CheckDestination(uint32_t offset, size_t len, size_t align) {
  if (offset % align != 0) {
    return absl::InvalidArgumentError(
        absl::StrCat("offset ", offset, " is not alligned to ", align));
  }
  if (offset + len > size_t{std::numeric_limits<uint32_t>::max()} + 1) {
    return absl::OutOfRangeError(
        absl::StrCat(len, " bytes at offset ", offset, " do not fit in a file"));
  }
  return absl::OkStatus();
}

}  // namespace

template <size_t N, size_t OVF>
absl::Status IdTreeReaderTemplate<N, OVF>::PositionIndependentIdTree::WriteMetadata(
    IdTreeMetadata& dest, uint32_t offset) const {
  ABSL_RETURN_IF_ERROR(CheckDestination(offset, buffer.size(), kBlockAlign));
  dest.ovrflw_ptr = meta.ovrflw_ptr + offset;
  dest.node_ptr = meta.levels == 0 ? 0 : meta.node_ptr + offset;
  dest.next_id = meta.next_id;
  dest.levels = meta.levels;
  dest.flags = meta.flags;
  return absl::OkStatus();
}

template <size_t N, size_t OVF>
absl::Status IdTreeReaderTemplate<N, OVF>::PositionIndependentIdTree::WriteData(
    char* start_buf, uint32_t offset) const {
  ABSL_RETURN_IF_ERROR(CheckDestination(offset, buffer.size(), kBlockAlign));
  if (reinterpret_cast<uintptr_t>(start_buf) % alignof(uint32_t) != 0) {
    return absl::InvalidArgumentError("destination buffer is not alligned");
  }
  std::memcpy(start_buf, buffer.data(), buffer.size());
  for (uint32_t at : rewrite_table) *reinterpret_cast<uint32_t*>(start_buf + at) += offset;
  return absl::OkStatus();
}

template class IdTreeReaderTemplate<32, 4096>;
template class IdTreeTemplate<32, 4096>;
template class IdTreeReaderTemplate<3, 8>;
template class IdTreeTemplate<3, 8>;

}  // namespace poorberg::storage
