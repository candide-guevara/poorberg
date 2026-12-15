# Folder specs

The goal of this folder is to define the datamodel used to represent financial data.

IMPORTANT: Refer to SPECIFICATION.md at the root of the repository for expected agent behavior.

## Goals and limitations

* The model must be as compact as possible.
* The model must have built-in consistency checks and be normalized to reduce replication.
* The model must be queriable by fast-cheap AI agents (ex claude-haiku).
  This means the semantics should be simple enough it can translate english into concrete queries.
* We are not Bloomberg: perfect data and precise representation of the complexity of an instrument are out of reach.
  Instead we will focus on being 99% correct and introduce simplifications to standardize instruments
  across several dimensions to allow analytics.
  * For complex non-standard semantics the model has an annotation system to add text that can be understood
    by humans and AI agents.

## Best effort

* To save space decimal values are represented using single precision.
  We may loose precision for big numbers like a company revenue. That is OK.
* Where resolution or precise time does not affect correctness we translate time to timezone-agnostic dates.

## Check model soundness

* fix typos and proto syntax errors.
* did i make a mistake? bad taxonomy, model lacks something fundamental about a particular financial asset, ...
* smoke test of the model: can it represent accurately the reverse triangular merger used to create Alphabet from Google?
