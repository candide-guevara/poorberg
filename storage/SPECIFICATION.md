# Folder specs

The goal of this folder is to create the storage engine to persist and query financial data.

IMPORTANT: Refer to SPECIFICATION.md at the root of the repository for expected agent behavior.


## Build

`make` builds into `/tmp/poorberg` (symlinked as `build/`), `make test` runs the unit tests (needs abseil, gtest/gmock and openssl via pkg-config).

## MmapHandle (`mmap_file.h`)

* The whole `K_MAX_FILE_SIZE` (4GB) range is mmap'ed once so growing the file (`ftruncate`, doubling) never moves pointers.
* The header hash is the full 16-byte MD5 of the header (minus `md5_hash`) and `[header, write_head)`, skipping holes.
* Holes are kept disjoint and non-adjacent (overlapping/adjacent clears are merged); `SafeWrite` picks the best-fitting hole.
* Exclusive access across processes uses `flock` on `<path>.lock` (the lock file is never deleted).
