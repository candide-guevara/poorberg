# Folder specs

TODO: this is a stub, the specification is not written yet.

The goal of this folder is to apply stock splits to the data model, see `CorpAction.StockSplit`.

IMPORTANT: Also read the SPECIFICATION.md of every ancestor folder, up to the repository root.

## Invariant

All per-share figures stored in the model are adjusted for the splits of the issuer base share, so
that historical figures are always comparable without replaying splits.

## To specify

* Which tables and fields hold per-share figures that must be rescaled when the base share splits.
* How splits of other securities (other share classes, ADRs) update `Security.shares_equivalent` and
  their prices.
* How to keep the data consistent if a rewrite fails midway.
* How the adjustments are recorded in the notes DB.
