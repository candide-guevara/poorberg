# Folder specs

The goal of this folder is to create the storage engine to persist and query financial data.

IMPORTANT: Refer to SPECIFICATION.md at the root of the repository for expected agent behavior.


## Build

* `make test` runs the unit tests, `make asan` runs them with sanitizers, `make bench` compares `RawStorage` with
  SQLite. See the `Makefile` header for the other targets.
* Builds go to `/tmp/poorberg/<flavor>` (symlinked as `build/`). Dependencies are built from source per flavor, so the
  first build of a flavor takes ~1 min.
* Tests and benchmarks keep their files in /dev/shm.

## Layout

* `raw/`: the low level blob storage described below.
* The `Makefile` builds every subfolder. Includes are rooted at this folder, eg. `#include "raw/storage.h"`.

## MmapHandle (`raw/mmap_file.h`)

* A file of blobs mapped in memory for zero-copy reads. Growing the file never moves pointers; only the `Unsafe*`
  methods invalidate them.
* Many readers or a single writer, across processes too.
* The content is hashed and checked when the file is opened.

## IdTreeTable (`raw/idtree_table.h`)

* The metadata and names of every IdTree, stored as the first blob of the file. It never grows past the size it was
  created with.
* **Invariant: tree ids are stable.** A tree keeps its id across any number of table additions, removals and
  compactions, and the id of a deleted tree is never given to another one.

## IdTree (`raw/idtree.h`)

* Maps blob ids to file offsets. The memory layout is the file layout, and it changes with the tree's size (from
  the overflow page alone up to 4 levels).
* Blob ids are assigned in ascending order, possibly with gaps, and never re-used. A removed id reads as not found.
* Changes are all-or-nothing, and reads never write.
* A tree is validated when it is opened. Corruption found later is undefined behavior.

## RawStorage (`raw/storage.h`)

* A `MmapHandle` plus its `IdTreeTable`: named trees of blobs.
* Callers must hold a scope around every call. `UnsafeRawStorage` groups the operations that invalidate pointers.
* Table changes are all-or-nothing. The space of deleted trees and blobs is only reclaimed by compaction.

## Compaction (`raw/compaction.h`)

* Rewrites the file without its unused space, then atomically replaces the original. On error the original is
  untouched.
* Keeps tree ids, names and blob ids. Tree nodes are packed together ahead of the blobs, since the storage is read heavy.
