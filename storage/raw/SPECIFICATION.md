# Folder specs

The goal of this folder is to create the low level blob storage: named trees of blobs persisted in a
single file.

IMPORTANT: Also read the SPECIFICATION.md of every ancestor folder, up to the repository root.

## MmapHandle (`mmap_file.h`)

* A file of blobs mapped in memory for zero-copy reads. Growing the file never moves pointers; only
  the `Unsafe*` methods invalidate them.
* Many readers or a single writer, across processes too.
* The content is hashed and checked when the file is opened.

## IdTreeTable (`idtree_table.h`)

* The metadata and names of every IdTree, stored as the first blob of the file. It never grows past
  the size it was created with.
* **Invariant: tree ids are stable.** A tree keeps its id across any number of table additions,
  removals and compactions, and the id of a deleted tree is never given to another one.

## IdTree (`idtree.h`)

* Maps blob ids to file offsets. The memory layout is the file layout, and it changes with the
  tree's size (from the overflow page alone up to 4 levels).
* Blob ids are assigned in ascending order, possibly with gaps, and never assigned twice.
* **Invariant: ids are never removed, only their values.** An id without a value reads as not found,
  still counts towards the maximum size of the tree, and can be given a value again.
* Changes are all-or-nothing, and reads never write.
* A tree is validated when it is opened. Corruption found later is undefined behavior.

## RawStorage (`storage.h`)

* A `MmapHandle` plus its `IdTreeTable`: named trees of blobs.
* Callers must hold a scope around every call. `UnsafeRawStorage` groups the operations that
  invalidate pointers.
* Table changes are all-or-nothing. The space of deleted trees and blobs is only reclaimed by
  compaction.
* A key can be allocated before its blob exists, the blob is then set by an update.
* Updating a blob never leaves its id pointing to cleared space, even if interrupted.

## Compaction (`compaction.h`)

* Rewrites the file without its unused space, then atomically replaces the original. On error the
  original is untouched.
* Keeps tree ids, names and blob ids, even those without a blob. Tree nodes are packed together
  ahead of the blobs, since the storage is read heavy.
