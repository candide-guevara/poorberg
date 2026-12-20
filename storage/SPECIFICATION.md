# Folder specs

The goal of this folder is to create the storage engine to persist and query financial data.

IMPORTANT: Also read the SPECIFICATION.md of every ancestor folder, up to the repository root.

## Layout

* `raw/`: the low level blob storage, see `raw/SPECIFICATION.md`.
* Includes are rooted at this folder, eg. `#include "raw/storage.h"`.
