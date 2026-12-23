// Compares the random read and read-only scan performance of `RawStorage` against a SQLite table
// `blobs(id INTEGER PRIMARY KEY, data BLOB)`.
//
// SQLite only runs statements prepared once (no query parsing in the measured loops) and reads
// through mmap like `RawStorage` does. All the files live in /dev/shm so we measure in-memory
// performance.
// Blobs are length prefixed and every benchmark consumes them (sums their payload bytes).
// The same blobs are stored in SQLite, which reads the length from its own column instead of the
// prefix.

#include <sqlite3.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/strings/str_cat.h"
#include "benchmark/benchmark.h"
#include "raw/storage.h"

namespace poorberg::storage {
namespace {

struct Layout {
  const char* name;
  size_t entries;
};
// The largest table for each IdTree layout (see `IdTreeTemplate`).
constexpr Layout kLayouts[] = {
    {"overflow_only", IdTree::kOverflowEntries},
    {"2_levels", IdTree::kBlockEntries + IdTree::kOverflowEntries},
    {"3_levels", (IdTree::kNodeEntries + 1) * IdTree::kBlockEntries + IdTree::kOverflowEntries},
    {"4_levels", IdTree::kMaxEntries},
};

// Percentages of keys allocated without a blob, each layout is benchmarked with all of them.
constexpr uint32_t kEmptyPercents[] = {0, 1};

// Blobs are a `BlobLen` length followed by that many `kBlobByte` (the payload).
using BlobLen = uint16_t;
constexpr size_t kPrefixLen = sizeof(BlobLen);
constexpr size_t kMinBlobLen = 8;
constexpr size_t kMaxBlobLen = 512;
constexpr unsigned char kBlobByte = 0xFF;
constexpr uint64_t kSeed = 42;
// A power of 2 so the benchmark loop can wrap around cheaply.
constexpr size_t kRandomIds = size_t{1} << 20;
const char kTreeName[] = "blobs";

// A blob sum cannot overflow 32 bits, which halves the vector widening work compared to 64 bit
// sums.
static_assert(kMaxBlobLen * std::numeric_limits<unsigned char>::max() <=
              std::numeric_limits<uint32_t>::max());
uint64_t Sum(const void* blob, size_t len) {
  const auto* bytes = static_cast<const unsigned char*>(blob);
  uint32_t sum = 0;
  for (size_t i = 0; i < len; ++i) sum += bytes[i];
  return sum;
}

uint64_t SumPrefixed(const char* blob) {
  BlobLen len;
  std::memcpy(&len, blob, kPrefixLen);
  return Sum(blob + kPrefixLen, len);
}

const std::string& DataDir() {
  static const std::string* dir = [] {
    char tmpl[] = "/dev/shm/poorberg_bench_XXXXXX";
    CHECK(mkdtemp(tmpl) != nullptr);
    return new std::string(tmpl);
  }();
  return *dir;
}

void Exec(sqlite3* db, const char* sql) {
  char* error = nullptr;
  if (sqlite3_exec(db, sql, nullptr, nullptr, &error) != SQLITE_OK)
    LOG(FATAL) << sql << ": " << error;
}

sqlite3_stmt* Prepare(sqlite3* db, const char* sql) {
  sqlite3_stmt* stmt = nullptr;
  if (sqlite3_prepare_v3(db, sql, -1, SQLITE_PREPARE_PERSISTENT, &stmt, nullptr) != SQLITE_OK) {
    LOG(FATAL) << sql << ": " << sqlite3_errmsg(db);
  }
  return stmt;
}

// The number of entries and the percentage of them without a blob.
using DatasetKey = std::pair<size_t, uint32_t>;

// The same random blobs written to both storages.
struct Dataset {
  explicit Dataset(const DatasetKey& key)
      : entries(key.first), lens(entries + 1), random_ids(kRandomIds) {
    const uint32_t empty_percent = key.second;
    std::mt19937_64 rng(kSeed);
    std::uniform_int_distribution<size_t> len_dist(kMinBlobLen, kMaxBlobLen);
    for (size_t id = 1; id <= entries; ++id) {
      lens[id] = len_dist(rng);
      total_len += lens[id];
    }
    // Drawn after the lengths so that they are the same for all the percentages.
    std::uniform_int_distribution<uint32_t> percent_dist(0, 99);
    for (size_t id = 1; empty_percent > 0 && id <= entries; ++id) {
      if (percent_dist(rng) >= empty_percent) continue;
      total_len -= lens[id];
      lens[id] = 0;
    }
    std::uniform_int_distribution<uint32_t> id_dist(1, entries);
    for (uint32_t& id : random_ids) id = id_dist(rng);

    const std::string prefix = absl::StrCat(DataDir(), "/", entries, "_", empty_percent);
    poorberg_path = prefix + ".poorberg";
    sqlite_path = prefix + ".sqlite";
    WritePoorberg();
    WriteSqlite();
  }

  // Returns the blob of `id` (valid until the next call).
  const char* Blob(uint32_t id) const {
    static std::string blob(kPrefixLen + kMaxBlobLen, kBlobByte);
    const BlobLen len = lens[id];
    std::memcpy(blob.data(), &len, kPrefixLen);
    return blob.data();
  }

  void WritePoorberg() const {
    absl::StatusOr<RawStorage> storage = RawStorage::Create(poorberg_path);
    CHECK_OK(storage.status());
    {
      const MmapHandle::Scope scope = storage->WriteScope(false);
      CHECK_OK(UnsafeRawStorage::From(*storage).CreateIdTrees({kTreeName}, true));
      const IdTreeReader tree = *storage->GetByName(kTreeName);
      for (size_t id = 1; id <= entries; ++id) {
        if (lens[id] == 0) {
          CHECK_OK(storage->AllocateKey(tree, id));
          continue;
        }
        absl::StatusOr<uint32_t> written =
            storage->InsertBlob(tree, Blob(id), kPrefixLen + lens[id]);
        CHECK_OK(written.status());
        CHECK_EQ(*written, id);
      }
    }
    CHECK_OK(storage->Close());
  }

  void WriteSqlite() const {
    sqlite3* db = nullptr;
    CHECK_EQ(sqlite3_open_v2(sqlite_path.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                             nullptr),
             SQLITE_OK);
    Exec(db,
         "PRAGMA journal_mode = OFF; PRAGMA synchronous = OFF;"
         "CREATE TABLE blobs(id INTEGER PRIMARY KEY, data BLOB); BEGIN;");
    sqlite3_stmt* insert = Prepare(db, "INSERT INTO blobs(id, data) VALUES (?1, ?2)");
    for (size_t id = 1; id <= entries; ++id) {
      sqlite3_bind_int64(insert, 1, id);
      if (lens[id] == 0) {
        sqlite3_bind_null(insert, 2);
      }
      else {
        sqlite3_bind_blob(insert, 2, Blob(id), kPrefixLen + lens[id], SQLITE_STATIC);
      }
      CHECK_EQ(sqlite3_step(insert), SQLITE_DONE) << sqlite3_errmsg(db);
      sqlite3_reset(insert);
    }
    sqlite3_finalize(insert);
    Exec(db, "COMMIT;");
    CHECK_EQ(sqlite3_close(db), SQLITE_OK);
  }

  const size_t entries;
  // Payload lengths, indexed by id. Zero for the keys without a blob.
  std::vector<BlobLen> lens;
  size_t total_len = 0;
  std::vector<uint32_t> random_ids;
  std::string poorberg_path;
  std::string sqlite_path;
};

// Backends return the sum of the bytes of the blobs they read, `Lock` must be held while reading.
class Poorberg {
 public:
  static constexpr char kName[] = "poorberg";

  explicit Poorberg(const Dataset& data)
      : storage_(OpenOrDie(data.poorberg_path)), tree_(TreeOf(storage_)) {}

  MmapHandle::Scope Lock() { return storage_.ReadScope(); }

  uint64_t Read(uint32_t id) const {
    const absl::StatusOr<char*> blob = storage_.ReadBlob(tree_, id);
    return blob.ok() ? SumPrefixed(*blob) : 0;
  }

  uint64_t Scan() const {
    uint64_t sum = 0;
    storage_.Scan(tree_, [&](std::span<const uint32_t> ids, std::span<char* const> blobs) {
      for (size_t i = 0; i < ids.size(); ++i) {
        if (blobs[i] != nullptr) sum += SumPrefixed(blobs[i]);
      }
      return true;
    });
    return sum;
  }

 private:
  static RawStorage OpenOrDie(const std::string& path) {
    absl::StatusOr<RawStorage> storage = RawStorage::Create(path);
    CHECK_OK(storage.status());
    return std::move(*storage);
  }

  static IdTreeReader TreeOf(RawStorage& storage) {
    const MmapHandle::Scope scope = storage.ReadScope();
    return *storage.GetByName(kTreeName);
  }

  RawStorage storage_;
  // Only valid while `storage_` is not moved: this object is never moved.
  const IdTreeReader tree_;
};

class Sqlite {
 public:
  static constexpr char kName[] = "sqlite_mmap";

  explicit Sqlite(const Dataset& data) {
    CHECK_EQ(sqlite3_open_v2(data.sqlite_path.c_str(), &db_,
                             SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, nullptr),
             SQLITE_OK);
    Exec(db_, absl::StrCat("PRAGMA mmap_size = ", std::filesystem::file_size(data.sqlite_path), ";")
                  .c_str());
    get_ = Prepare(db_, "SELECT data FROM blobs WHERE id = ?1");
    scan_ = Prepare(db_, "SELECT data FROM blobs ORDER BY id");
  }
  // The counterpart of `RawStorage::ReadScope`: a read transaction so that statements do not
  // take the file lock and check the file for changes each time (autocommit).
  class Transaction {
   public:
    explicit Transaction(sqlite3* db) : db_(db) { Exec(db_, "BEGIN;"); }
    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;
    ~Transaction() { Exec(db_, "COMMIT;"); }

   private:
    sqlite3* const db_;
  };
  Transaction Lock() { return Transaction(db_); }

  Sqlite(const Sqlite&) = delete;
  Sqlite& operator=(const Sqlite&) = delete;
  ~Sqlite() {
    sqlite3_finalize(get_);
    sqlite3_finalize(scan_);
    sqlite3_close(db_);
  }

  uint64_t Read(uint32_t id) {
    sqlite3_bind_int64(get_, 1, id);
    if (sqlite3_step(get_) != SQLITE_ROW) LOG(FATAL) << "id " << id << ": " << sqlite3_errmsg(db_);
    const uint64_t sum = SumPayload(get_);
    sqlite3_reset(get_);
    return sum;
  }

  uint64_t Scan() {
    uint64_t sum = 0;
    int rc;
    while ((rc = sqlite3_step(scan_)) == SQLITE_ROW) {
      sum += SumPayload(scan_);
    }
    if (rc != SQLITE_DONE) LOG(FATAL) << "scan: " << sqlite3_errmsg(db_);
    sqlite3_reset(scan_);
    return sum;
  }

 private:
  static uint64_t SumPayload(sqlite3_stmt* stmt) {
    const char* blob = static_cast<const char*>(sqlite3_column_blob(stmt, 0));
    if (blob == nullptr) return 0;
    return Sum(blob + kPrefixLen, sqlite3_column_bytes(stmt, 0) - kPrefixLen);
  }

  sqlite3* db_ = nullptr;
  sqlite3_stmt* get_ = nullptr;
  sqlite3_stmt* scan_ = nullptr;
};

// Datasets and backends are created once (outside of the measurements) and shared by all the
// benchmarks.
absl::flat_hash_map<DatasetKey, std::unique_ptr<Dataset>>& Datasets() {
  static auto* datasets = new absl::flat_hash_map<DatasetKey, std::unique_ptr<Dataset>>();
  return *datasets;
}

const Dataset& GetDataset(const DatasetKey& key) {
  std::unique_ptr<Dataset>& data = Datasets()[key];
  if (data == nullptr) data = std::make_unique<Dataset>(key);
  return *data;
}

template <typename Backend>
absl::flat_hash_map<DatasetKey, std::unique_ptr<Backend>>& Backends() {
  static auto* backends = new absl::flat_hash_map<DatasetKey, std::unique_ptr<Backend>>();
  return *backends;
}

// Also checks that the backend reads back the expected blobs.
template <typename Backend>
Backend& GetBackend(const DatasetKey& key) {
  std::unique_ptr<Backend>& backend = Backends<Backend>()[key];
  if (backend == nullptr) {
    const Dataset& data = GetDataset(key);
    backend = std::make_unique<Backend>(data);
    const auto lock = backend->Lock();
    for (size_t id = 1; id <= data.entries; ++id)
      CHECK_EQ(backend->Read(id), uint64_t{data.lens[id]} * kBlobByte);
    CHECK_EQ(backend->Scan(), uint64_t{data.total_len} * kBlobByte);
  }
  return *backend;
}

template <typename Backend>
void BM_RandomRead(benchmark::State& state, const DatasetKey& key) {
  const Dataset& data = GetDataset(key);
  Backend& backend = GetBackend<Backend>(key);
  const auto lock = backend.Lock();
  size_t i = 0;
  uint64_t sum = 0;
  for (auto _ : state) {
    sum += backend.Read(data.random_ids[i++ & (kRandomIds - 1)]);
    benchmark::DoNotOptimize(sum);
  }
  state.SetItemsProcessed(state.iterations());
  state.SetBytesProcessed(sum / kBlobByte);
}

template <typename Backend>
void BM_Scan(benchmark::State& state, const DatasetKey& key) {
  const Dataset& data = GetDataset(key);
  Backend& backend = GetBackend<Backend>(key);
  const auto lock = backend.Lock();
  for (auto _ : state) benchmark::DoNotOptimize(backend.Scan());
  state.SetItemsProcessed(state.iterations() * data.entries);
  state.SetBytesProcessed(state.iterations() * data.total_len);
}

template <typename Backend>
void Register(const Layout& layout, uint32_t empty_percent) {
  const std::string empty = empty_percent == 0 ? "" : absl::StrCat("/empty:", empty_percent, "%");
  const std::string suffix =
      absl::StrCat("/", layout.name, ":", layout.entries, empty, "/", Backend::kName);
  const DatasetKey key(layout.entries, empty_percent);
  benchmark::RegisterBenchmark(absl::StrCat("RandomRead", suffix), BM_RandomRead<Backend>, key);
  benchmark::RegisterBenchmark(absl::StrCat("Scan", suffix), BM_Scan<Backend>, key);
}

}  // namespace
}  // namespace poorberg::storage

int main(int argc, char** argv) {
  using namespace poorberg::storage;
  benchmark::Initialize(&argc, argv);
  if (benchmark::ReportUnrecognizedArguments(argc, argv)) return 1;
  benchmark::AddCustomContext("sqlite", sqlite3_libversion());
  benchmark::AddCustomContext("blob_len", absl::StrCat("[", kMinBlobLen, ", ", kMaxBlobLen, "]"));
  for (const Layout& layout : kLayouts) {
    for (uint32_t empty_percent : kEmptyPercents) {
      Register<Poorberg>(layout, empty_percent);
      Register<Sqlite>(layout, empty_percent);
    }
  }
  benchmark::RunSpecifiedBenchmarks();
  benchmark::Shutdown();

  Backends<Poorberg>().clear();
  Backends<Sqlite>().clear();
  Datasets().clear();
  std::filesystem::remove_all(DataDir());
  return 0;
}
