# Project specs

The goal of this project is to create a financial analysis app based on a homegrown datastructure.

## Expected agent behavior

* Every time a feature or other change is made, create a git commit. Commits must describe logical changes. Make sure test pass before commiting.
* The SPECIFICATION.md documents at the repo root and subfolders condense the knowledge needed by agents to work on this project.
* During our conversation, if a new feature is added or an important detail is discussed, this specification document must be updated.
  * However this specification should not become a bible, niche details should be found by reading the code.
  * State rules and invariants, not how they are implemented: never repeat what the code comments already say.
  * If this specification gets to large, rewrite some sections to re-summarize and leave out details.
* When spawning subagents, they must have a fresh context: simply point it to the relevant specs
  and tell it what it must do.

## Coding conventions

* Keep it simple: write the most straightforward code. Advanced constructs (callbacks, templates, extra layers of
  indirection...) and added complexity are only introduced when they have a clear payoff, a few duplicated lines are
  fine.
* No magic values: where reasonable, tests (and code) must use the constants defined in the code instead of duplicating
  their values, so that changing a single constant propagates everywhere. Golden outputs tied to a configuration must
  `static_assert` the configuration they assume.

## Generated binaries

* Disable exception support, we will handle errors using `absl::Status`.
* We will ultimately produce a standalone statically linked binary, always enable LTO.
* Use the clang toolchain and standard libraries.
* Use CMake + Ninja for building code. Build artifacts go wherever `build/` points to.

