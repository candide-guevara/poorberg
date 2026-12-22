# Folder specs

TODO: this is a stub, the specification is not written yet.

The goal of this folder is to apply stock splits to the data model, see `CorpAction.StockSplit`.

IMPORTANT: Also read the SPECIFICATION.md of every ancestor folder, up to the repository root.

## Invariant

All per-share figures stored in the model are adjusted for splits, so that historical figures are
always comparable without replaying splits.

## To specify

* TODO: which tables and fields hold per-share figures that must be rescaled, and whether each one
  follows the splits of a security (ex: prices, distributions, target prices) or of the issuer base
  share (ex: EPS, share counts).
* TODO: splits of securities that are not common equity. For example when an ETF splits, its past
  distributions must be rescaled or its historical yields will be wrong.
* TODO: how `Security.shares_equivalent` is updated. A split of the base share changes it for the
  securities that do not split with it: after a 2-for-1 split, an ADR worth 5 base shares is worth
  10. A split of another share class or of an ADR changes it too.
* TODO: how to keep the data consistent if a rewrite fails midway.
* TODO: how the adjustments are recorded in the notes DB.
