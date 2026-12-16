# Folder specs

The goal of this folder is to create the storage engine to persist and query financial data.

IMPORTANT: Refer to SPECIFICATION.md at the root of the repository for expected agent behavior.


## Build

* `make test` builds and runs the unit tests, `make asan` does the same with address + undefined behavior sanitizers (clang).
* Everything goes to `/tmp/poorberg/<flavor>` (symlinked as `build/`). Abseil and gtest are cloned at pinned tags and built
  from source per flavor with the same compiler and flags as our code (abseil's ABI depends on them); only openssl comes
  from the system. The first build of a flavor takes ~1 min, `make distclean` wipes everything.

## MmapHandle (`mmap_file.h`)

* The whole `K_MAX_FILE_SIZE` (4GB) range is mmap'ed once so growing the file (`ftruncate`, doubling) never moves pointers.
* The header hash is the full 16-byte MD5 of the header (minus `md5_hash`) and `[header, write_head)`, skipping holes.
* Holes are kept disjoint and non-adjacent (overlapping/adjacent clears are merged); `SafeWrite` picks the best-fitting hole.
* Exclusive access across processes uses `flock` on `<path>.lock` (the lock file is never deleted).

## IdTreeTable (`idtree_table.h`)

* A non-owning view over the `MemoryIdTreeTable` blob; it does not depend on `MmapHandle` (higher layers locate and write the blob).
* Trees are addressed by the stable `IdTreeMetadata.id` (uint16, > 0); unknown ids panic.
* `AddTable`/`DelTable`/`InitIdTreeTable` return a fresh blob of the same size; callers write it and re-read the table.
  New ids are `max + 1`, so ids of deleted tables may be re-used.
