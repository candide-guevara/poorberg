# Folder specs

The goal of this folder is to create the storage engine to persist and query financial data.

IMPORTANT: Refer to SPECIFICATION.md at the root of the repository for expected agent behavior.


## Build

* `make test` builds and runs the unit tests, `make asan` does the same with address + undefined behavior sanitizers (clang).
* Everything goes to `/tmp/poorberg/<flavor>` (symlinked as `build/`). Abseil and gtest are cloned at pinned tags and built
  from source per flavor with the same compiler and flags as our code (abseil's ABI depends on them); only openssl and
  sqlite come from the system. The first build of a flavor takes ~1 min, `make distclean` wipes everything.
* `make bench` (release) runs `storage_bench.cc` (google benchmark): random reads and read-only scans of `RawStorage`
  vs a SQLite `blobs(id INTEGER PRIMARY KEY, data BLOB)` table, for the largest table of each IdTree layout.
  SQLite runs prepared statements inside one read transaction (the counterpart of `ReadScope`; autocommit costs
  ~10x on point reads) with mmap (like us, the default page cache is not a fair comparison). Data lives in /dev/shm.

## MmapHandle (`mmap_file.h`)

* The whole `K_MAX_FILE_SIZE` (4GB) range is mmap'ed once so growing the file (`ftruncate`, doubling) never moves pointers.
  The mapping starts at a multiple of `K_MAPPING_ALIGN` (2MB) and is advised `MADV_HUGEPAGE` (best effort) so the
  kernel can back it with huge pages where the file system supports them.
* The header hash is the full 16-byte MD5 of the header (minus `md5_hash`) and `[header, write_head)`, skipping holes.
* Holes are kept disjoint and non-adjacent (overlapping/adjacent clears are merged); `SafeWrite` picks the best-fitting hole.
* Exclusive access across processes uses `flock` on `<path>.lock` (the lock file is never deleted).

## IdTreeTable (`idtree_table.h`)

* A non-owning view over the `MemoryIdTreeTable` blob; it does not depend on `MmapHandle` (higher layers locate and write the blob).
* Trees are addressed by the stable `IdTreeMetadata.id` (uint16, > 0); unknown ids panic.
* `AddTable`/`DelTable`/`InitIdTreeTable` return a fresh blob of the same size; callers write it and re-read the table.
* **Invariant: tree ids are stable.** A tree keeps its id across any number of table additions, removals and
  compactions, and the id of a deleted tree is never given to another one.

## IdTree (`idtree.h`)

* `IdTreeReaderTemplate` (`IdTreeReader`) holds the read operations (`Get`, `Scan`, `Compact`, `DebugString`) and
  `Create`, which allocates the overflow page of a brand new tree (its only write). `IdTreeTemplate` (`IdTree`) adds
  the modifying ones (`UnsafeScan`, `Add`, `Update`, `Remove`); it must not add data members: `IdTree::From` static
  casts a reader. `CreateIdTrees` allocates the overflow pages before writing the table, so every tree in a table has
  one (`RawStorage` panics otherwise) and its read paths never write.
* Talks to storage only through the `IdTreeStorage` virtual interface (adapters should be `final`; release builds use LTO
  so the calls can be devirtualized). `Create` validates the overflow page and top block with `Read`, then nodes are
  accessed unchecked from `Base()` (corrupted pointers inside a tree are undefined behavior). `ReadBlob` does not
  range check blob offsets either.
* Blocks have n level1 keys and n+1 leaf nodes (n*(n+1) entries). `levels` is 0 (overflow page only), 2, 3 or 4.
  3 levels: top block values point to lazily allocated chunks. 4 levels: chunks are reused as 2-level subtrees and the
  old 3-level top block becomes garbage (left for compaction).
* Entries are packed in ascending id order. Only `Remove` deletes ids (`Update` rejects a zero value); removed ids
  keep their slot with value 0 (`Update` on them is NOT_FOUND), except in the overflow page where the following entries
  are shifted so the slot is re-used. Ids can therefore outgrow `kMaxEntries` (a slot count); `Add` fails with
  RESOURCE_EXHAUSTED once `next_id` reaches `UINT32_MAX`.
* `Add` builds new blocks off-line and only switches `IdTreeMetadata` once all writes succeeded: on error the tree is unchanged.
* `Compact` drops removed ids and lays the tree out contiguously (overflow page, top block, chunks/subtrees) in the
  smallest layout that fits, keeping `next_id`. The buffer must be written at a multiple of `kBlockAlign`;
  `WriteData` relocates the chunk/subtree pointers listed in `rewrite_table`, `WriteMetadata` relocates
  `ovrflw_ptr`/`node_ptr` and keeps the destination `id`.

## RawStorage (`storage.h`)

* A `MmapHandle` plus its `IdTreeTable`. The `MemoryIdTreeTable` is always the first blob (right after `MmapFileHeader`);
  a new file has none until `UnsafeRawStorage::CreateIdTrees(names, true)` writes one with 2x the needed space.
* Trees are accessed through the `IdTreeReader` returned by `GetByName` (`ReadBlob`/`Scan`/`WriteBlob` take one,
  `IdTree::From` gives the modifying operations). Readers are invalidated by moving the `RawStorage` and by
  `CreateIdTrees`/`DeleteIdTrees` (which takes names).
* Callers hold `ReadScope`/`WriteScope` around calls. `UnsafeRawStorage::From` views any `RawStorage` as unsafe
  (a static cast, so `UnsafeRawStorage` must not add data members).
* Table changes (`CreateIdTrees`, `DeleteIdTrees`) are chained in memory and rewritten in place with `UnsafeWrite`,
  so they are all-or-nothing. Deleted trees' nodes are left for compaction.
* Blobs are written unaligned; a failed `WriteBlob` clears the written space. `Scan` passes nullptr for removed ids.

## Compaction (`compaction.h`)

* A friend of `RawStorage`. `Create` opens (and locks) the source; `Run` writes `<path>.compact`, renames it over
  `<path>` while still holding the source lock, then closes the source (single use on success).
* The table blob is copied verbatim (same size, tree ids and names); every tree is `Compact`ed and written at
  `kBlockAlign` first so all the nodes are packed together (the storage is read heavy), then `UnsafeScan` moves the
  blobs tree by tree in id order (length from `BlobLen`, shared blobs copied once).
* On error the temp copy is removed, the source is untouched and `Run` can be retried.
