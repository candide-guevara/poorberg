# Folder specs

The goal of this folder is to define the datamodel used to represent financial data. What we call
the "datamodel" (or simply model) is a set of protobuf message definitions and a set of custom
options. This document explains how to turn these source files into a working DB to store financial
data.

IMPORTANT: Also read the SPECIFICATION.md of every ancestor folder, up to the repository root.

## Goals

* The datamodel must be space efficient.
* The datamodel must be optimized for read heavy workloads. Tradeoffs in write performance are OK if
  they can be justified by speeding-up the reads.
* The datamodel must have built-in consistency checks and be normalized to reduce replication.
* The datamodel must be queryable by fast-cheap AI agents (ex claude-sonnet). This means the
  description of the model should be short and its semantics should be simple.

### Limitations

* We are not Bloomberg: perfect data and precise representation of the complexity of an instrument
  are out of reach. Instead we will focus on being 90% correct and introduce simplifications to
  standardize instruments across several dimensions to allow analytics.
  * For complex non-standard semantics the model has an annotation system to add text that can be
    understood by humans and AI agents.
  * We do not want to make the model brittle by overspecifying small details, instead we specify
    what applies ~90% of the cases and leave the rest common sense.

### Best effort

* To save space, decimal values are represented using single precision. We may lose precision for
  big numbers like a company revenue. That is OK.
* Where resolution or precise time does not affect correctness, we translate time to
  timezone-agnostic dates.
* Some figures are nominal and very hard to standardize (ex: the cost of an acquisition). Where
  possible, use the one that matters to a retail investor holding a stock for several years: the
  real cost, including everything that will weigh on future earnings and distributions.

### Conventions

* Ratios are stored as plain numbers, the result of the division: never percentages nor basis points
  (ex: 0.0006 for a 0.06% TER, 0.10 for a 10% growth).
* Amounts are stored in the main unit of their currency, even if the source uses a fraction or a
  multiple of it (ex: 1.25 GBP for 125 pence, 3e9 USD for 3000 millions).
* Costs and payments are stored as positive amounts, even if the source shows them as negative (ex:
  capex, buybacks). Fields that can go both ways keep their sign (ex: cash flow from financing).
* Proto comments explain how the datamodel encodes data, never accounting definitions. Those go in
  `HUMANS.md`, which agents do not need to read.


## Bootstrapping

Each time important modifications are done to the model we must run the bootstrap process.

### Fix the model conceptually

* Fix typos in comments and this document.
* Fix proto syntax errors, missing includes and everything needed for `protoc` to run successfully.
* Are the semantics of the model not clear (not enough comments, bad naming)? Ask me questions to
  improve it.
* Do you think the model is too oversimplified in some aspect? (aka model lacks something
  fundamental about a particular financial asset).
* Are some of the enums defining a non-sensical taxonomy?

IMPORTANT: use common sense, do not be a pedantic prick. Only raise an issue if another AI agent or
human could truly find something ambiguous. That a wrong reading is theoretically possible is not
enough. If following the instructions too strictly leads to an obvious inconsistency and the
solution is evident, then the spec is doing a good job and so is your common sense: there is nothing
to raise.

To run a smoke test of how good the model is at capturing financial facts, try to see how you would
represent real data like:

* Can it represent accurately the reverse triangular merger used to create Alphabet from Google?
* Can it represent accurately the reverse morris trust used by AT&T to divest WarnerMedia, which
  merged with Discovery?
* Can it capture the main details of a standard ETF filing like for VT?
* Can the earnings report from companies in different sectors be represented in the model? Take for
  example a financial company like JPM and a defense company like RHM.


## Generate code

We need to turn a bunch of proto messages into a working DB with a usable API to query and store
financial data. `../storage/raw` contains a low level blob storage system that will handle the
physical storage and retrieval. The low level storage is based around the concept of an `IdTree`
that maps numerical IDs to blobs. Those blobs will be length prefixed protos in wire format. Use
variable length integer encoding for the length.

The following guidelines apply to all sections below:

* Add meaningful comments to the generated code, do not simply copy my pseudo-code verbatim.

Although generating code using AI is not a deterministic process, we do want the generation process
to consistently produce correct, performant code that follows the designer intent. The following
protocol should be followed:

* Generate code for each of the subsections below INDEPENDENTLY. Split generated code in child
  subfolders where it makes sense.
* For each subsection, spawn a fresh subagent and ask it to generate the code and unittests.
* Spawn a fresh subagent to review the generated code and make sure it is correct and follows
  intent. Let the reviewer and author agent iterate until they converge. Create a commit to
  checkpoint progress.
* Spawn a fresh subagent to audit the code, look for MEANINGFUL performance benches and implement
  them. Benches must be targeted to measure the subsection being worked on, avoid any external
  dependency when reasonable. The subagent may decide there are no meaningful metrics to create
  benches for, that is OK. In that case skip the following steps about optimizing, otherwise create
  a commit to checkpoint progress.
* Spawn a fresh subagent to audit the code, look for low hanging perf optimizations, implement them
  and measure their impact against the subsection benches. Create a commit to checkpoint progress.
* Spawn a fresh subagent to audit the code and author a short SPECIFICATION.md doc for the folder to
  be consumed by humans and AI agents working on the code. Create a commit to checkpoint progress.

Use common sense and adapt the protocol when iterating with already existing code.

### From proto messages to IdTrees

Some messages are tagged with custom options like this:

```
message Foo {
  option (msg_meta) = { type: TABLE, location: MAIN };
  uint32 id = 1;
  uint32 bar = 2;
}
```

This means that the low level storage will contain an IdTree named `FooTable` whose blobs will be
serialized instances of `Foo`. The `location` decides which DB holds the IdTree: `MAIN` for the data
DB and `NOTES` for the notes DB. A message tagged `PER_TABLE` yields one IdTree per `MAIN` table
instead, named after it: `FieldNote` yields `FooNotes`.

Under `../storage/db`, we will create an API to manipulate all the IdTrees:

```
class ModelStorage {
 public:
  absl::Status ReadFoo(uint32_t id, Foo* out) const;
  void ScanFoo(FooScanner scanner) const;
...
 private:
  RawStorage data_raw_; // lower layer from `../storage/raw`
  RawStorage note_raw_; // lower layer from `../storage/raw`
...
};
class WriteModelStorage {
 public:
  absl::StatusOr<uint32_t> InsertFoo(const Foo& foo);
  absl::Status UpsertFoo(uint32_t key, const Foo& foo);
...
```

#### Splitting read and write APIs

For readability (aka to make the intent evident in the code) we split the API into read and write
methods that will live in different header files. This must be a zero cost abstraction meaning that
casting is free: `WriteModelStorage& From(ModelStorage&) { return static_cast...; }`.

Another added benefit is to shorten the amount of code an agent needs to know to read data. This
will be handy when asking cheaper AI models to generate queries from prompts.

#### About ID fields when reading/writing

All blobs to be stored in an IdTree have `id` as their first field. `id` is useful only by code
manipulating the data, in the DB the ID is stored in the IdTree so it does not need to be stored
twice. This means that methods in `ModelStorage` should clear it before persisting the blob and set
it after reading it.

#### Tables keyed by the ID of another table

IMPORTANT: the low level storage only accepts new keys in increasing order, but the rows of some
tables arrive in any order. For example `CorpAction` is keyed by company: company 9 may get its
first corporate action before company 5. This affects the tables whose `id` is tagged `FOREIGN_KEY`
and all the notes tables.

`WriteModelStorage` must hide this from its callers by allocating keys ahead of time (see
`AllocateKey` in `../storage/raw/storage.h`):

* Adding a row allocates its key in every table keyed by it, and in the notes tables of all of them.
  For example adding a `Company` allocates its key in `CorpActionTable`, `EarningsTable`...
* When a table is added to an existing DB, allocate the keys of the rows already there.
* A key without a blob does not exist for the callers: reads return `NOT_FOUND` and scans skip it.
* Only `UpsertFoo` is generated for tables whose `id` is a `FOREIGN_KEY`, not `InsertFoo`: the
  caller always knows the key.

#### Special model metadata

The `DataModel` message proto is a special single row table, the `ModelStorage` API methods
generated will be different.

```
// ModelStorage
DataModel ReadMetadata() const;
// WriteModelStorage
absl::Status SetUpdateTime(absl::Time);
```

Since the model data and generated code manipulating such data may not originate from the same git
commit, when opening the datamodel files the generated code must make sure it is compatible.

### Validation before writing

Messages in the data model have been annotated with custom options that define additional
constraints on some fields. See `meta.proto`. Code should implement validation logic to enforce the
constraints before any blob is persisted. Validation logic will be structured in 2 different passes:
message content (constraints that can be checked only by looking at the proto message) and
relational (constraints of the message with respect to what is already in the DB). Validation logic
will be in a separate compilation unit.

#### Validating message content constraints

For each blob to persist, generate an `absl::Status ValidateFooContent(const Foo&)` helper function.

#### Validating relational constraints

For each blob to persist, generate an `absl::Status ValidateFooRelational(const Foo&, const
ReadIf&)` helper function. `ReadIf` will be an interface shim introduced to decouple the validation
code from the storage code. The prod implementation will simply be a dead simple wrapper around
`ModelStorage`.

#### Keeping fields ordered

AFAIK fields in a proto message wire format can appear in any order instead of always following the
order of increasing field ID. Validators must make sure fields are ordered. This is important as
some optimizations will depend on it.

### Accessing comments and notes

Look at `notes.proto`, it describes a distinct DB for storing notes about fields when the semantics
are too complex for the message proto to capture, to link data to sources, ...

The API layer will bridge the gap between the 2 databases and present them conceptually as one.
However core functionality MUST be available without access to the notes DB.

Note: When using `protoc` make sure comments are saved in the generated code.

#### Helper functions

Introduce the following helper functions to make extracting comments easy.

* `absl::StatusOr<std::string> PrintDescWithComments(absl::string_view msg_name, bool
  include_nested)` to print a proto message definition with its comments. `msg_name` can point to a
  nested message (aka `Foo.Bar`). We tolerate using the IdTree name (aka `FooTable` is equivalent to
  `Foo`). Also add an overload that accepts the `Descriptor`.
* `absl::StatusOr<std::string> GetFieldComments(absl::string_view name)` to print the comments
  attached to a field (aka `Foo.Bar.baz` or `FooTable.Bar.baz`). Also add an overload that accepts
  the `FieldDescriptor`.

#### Helper methods

Introduce a helper class wrapping an unowned `ModelStorage*` that provides the methods:

* `absl::StatusOr<std::string> PrintProtoWithNotes(uint32 id, absl::string_view msg_name, bool
  include_nested)` to print a proto message instance with its notes. `msg_name` can point to a
  nested message. The returned string will use the prototxt format (aka
  https://protobuf.dev/reference/protobuf/textformat-spec/) and notes will be rendered as leading
  comments. Like this:

```
# Type: <see FieldNote.Type>
# Msg : bla bla
# Url : http:/...
# <iterate if more than 1 note is attached...>
foo {
  # Type: <see FieldNote.Type>
  # Msg : bla bla
  # Url : http:/...
  # <iterate if more than 1 note is attached...>
  bar: 123
}
```

* `absl::StatusOr<PodNotes> GetFieldNotes(uint32 id, absl::string_view name)` to print the notes
  attached to a field (aka `Foo.bar[3].baz` or `FooTable.bar[3].baz`). `PodNotes` will be derived
  from the `FooNotes` and `Strings` IdTrees like this:

```
using PodNotes = std::vector<PodNote>;
// zero copy: we point directly to the buffer.
struct PodNote {
  FieldNote::Type type;
  absl::string_view msg;
  absl::string_view url;
};
```

### Higher level read primitives

We want to enable higher level read primitives to allow accessing data using finance concepts like
tickers.

#### Linking tickers, securities, companies

Create a vector containing `TickerIndexValue` elements for all non-delisted tickers in the DB. This
is zero copy: strings just point into the mmap'ed file.

```
struct TickerIndexValue {
  uint32_t ticker_id;
  absl::string_view ticker_name;
  uint32_t company_id;
  absl::string_view company_name;
  uint32_t security_id;
  absl::string_view security_isin;
  uint32_t exchange_id;
  absl::string_view exchange_name;
};
```

#### Building indexes

Indexes are never stored physically in the DB, instead they are built on the fly.

We can make very compact indexes by relying on the fact that strings in the mmap'ed file are stable
until all reader scopes are destroyed. This means we can avoid any string copy and simply point to
the buffer. One exception is indexing short strings with a fixed length (this property is guaranteed
by the validators). In this case we can copy a string less than 16 bytes long instead of using
`absl::string_view`.

Implement a class `ModelIndexes` to build and query indexes. It will be a member of `ModelStorage`.
It will build the following indexes:

* A bidirectional map from currency code to currency ID.
* A multimap from active isin codes to pointers into the corresponding `TickerIndexValue`.
* A multimap from non-delisted ticker codes to pointers into the corresponding `TickerIndexValue`.
* An ordered list of pairs: active company names, pointer into the corresponding `TickerIndexValue`.
  * This is a list so prefix searches can use binary search and regex searches are just brute force
    linear scans.

#### Fast index building

Most of the time fields to be indexed are among the first fields in a proto message. Where it makes
sense, generate special proto wire format deserializers that will just yield what is needed for
indexing instead of parsing the whole blob.

#### Highwatermarks API

When updating the datamodel, we may need to keep track of some numbers. For example, corporate
actions use an ID field to link events between them across companies. This ID is not a key in any
IdTree so uniqueness constraints are not enforced. `HighwaterMarks` is a single row table that can
be updated in place. Provide the following API:

```
class HighwatermarkHelper {
public:
  // Where "X" is a field in the `HighwaterMarks` table.
  // It reads the current value for "X".
  // Updates the row in place bumping "X" by 1.
  // Returns the value read.
  absl::StatusOr<uint32_t> ReadAndIncrementX();
private:
  WriteModelStorage* unowned_storage_;
};
```

#### Currency conversion

The datamodel contains average FX rates over periods of time in order to answer questions like:
"what was the revenue of GOOG in 2025 in CHF?". In that example we should look at the pair USD-CHF
and take the average FX rate for 2025 (or approximate the best we can). We will introduce an API to
hide the details of FX.

```
class FXHelper {
public:
  // Return the average rate between `from` and `to` for the period ending at `t`
  // of length `period`.
  // This is a best effort approximation derived from available data.
  // Also introduce an overload using currency IDs.
  absl::StatusOr<float> FxRateAt(absl::Time t,
                               absl::string_view from,
                               absl::string_view to,
                               Period period);
private:
  ModelStorage* unowned_storage_;
};
```

### Extending `protoc`

Given that we know the buffers containing wire format protos will remain stable, we can extend
`protoc` for our read-heavy workloads.

#### Zero heap allocation for strings

Newer versions of protobuf allow to generate code for strings exposing `absl::string_view` instead
of `std::string`. AFAIK we can create a `protoc` extension to tweak the deserializer code not to
copy strings but point inside the wire format buffer.

To be on the safe side, the generated message classes should not contain the standard string field
mutating methods. Instead we will force memory lifetime management into the caller by only emitting
methods to swap string fields:

```
// Return the old string contained in the message.
// It is up to the caller to make sure the buffers pointed by the return value and `new_str`
// have the correct lifetime and are deleted appropriately.
absl::string_view swap_myfield(absl::string_view new_str);
```

Of course, when serializing to wire format, we will copy the strings to the buffer.

#### Validating no circular dependencies

Once `protoc` has generated code we can use it to get access to the constraints defined in custom
options. Write a simple helper binary to check there are no circular dependencies like:

```
message Foo {
  option (msg_meta) = { type: TABLE, location: MAIN };
  uint32 id = 1 [(db_meta) = { type: FOREIGN_KEY, foreign_table: "Bar" }];
}
message Bar {
  option (msg_meta) = { type: TABLE, location: MAIN };
  uint32 id = 1 [(db_meta) = { type: FOREIGN_KEY, foreign_table: "Foo" }];
}
```

Of course this applies to the transitive closure for foreign key and applies to all fields tagged,
not only `id` fields. The only exception is a table referencing itself (ex:
`Company.Details.parent_id`).

If the helper binary returns errors, stop and prompt the human.

### Higher level write primitives

The `WriteModelStorage` API should unify data and notes to write both together. Update the methods
to accept a `std::optional` `FieldNote` and `std::vector<Strings>`.

Always start by persisting data, then the strings and finally the field notes. That way an error
midway should leave both DBs in a consistent state.

#### Linking data, notes and strings

A field note points to a row in the data DB (`FieldNote.id`) and to rows in `Strings`
(`Note.string_id`). All the keys are allocated before the messages using them are written (see
"Tables keyed by the ID of another table" section above):

* `WriteModelStorage` provides a method to allocate new `Strings` keys. The caller uses them to fill
  both `Strings.id` and `Note.string_id` before calling the write methods.
* The key of a field note must be allocated when its data row is added, even if there are no notes
  to write.

The validators must check the constraints across both DBs:

* `FieldNote.id` is a row in the data table the notes table is named after. It may be the row being
  written by the same call.
* Each `Note.string_id` is either in the `Strings` passed to the same call or already in the DB.

#### Note validation

Since a note refers to a message instance using field IDs and repeated elements indexes, there is
the risk of both DBs falling out of sync.

Introduce the following helper function to make writing notes safe.

* `absl::Status ValidateNotes(const Message& data, const FieldNote& note)` to check that `note`
  points to actual fields inside `data`.

In the "upsert" methods of `WriteModelStorage` we need to add additional checks in case of updating
an existing key.

* If the call does not contain `FieldNote` then check the existing note matches the new value.
* If the call does not contain `FieldNote` and the data has repeated fields then compare the old and
  new data to determine whether some notes may not be valid anymore since they use an old index.

If these checks fail then abort the write. Do them at the beginning before anything is written.

#### Compaction

`WriteModelStorage` should expose a compaction API (see `../storage/raw/compaction.h`) that
processes both data and notes.

It will run a vanilla compaction on the data. Then scan all field notes making sure they are in the
data DB, if not then it can clear the field note entry in the IdTree and blob. Finally, run a
compaction in the note DB.

### C API shim

C++ is a pain to interop with, for this reason we introduce an "extern C" shim API exposing high
level storage APIs and proto messages. The shim should be a zero-cost abstraction that LTO can
optimize away. The transformation from C++ to C should be quite straightforward, here is an example:

```
// absl::Status ModelStorage::ReadFoo(uint32_t id, Foo* out)
// will be exposed as follows. For error handling we use the return
// value and an extra output parameter.
// When the C++ method returns an error the C equivalent will return false
// and set `out_err`. The caller is responsible to allocate `CStatus`.
bool ModelStorage_ReadFoo(void* self, uint32_t id, void* out_pb, CStatus* out_err)

struct CStatus {
  int code;
  // Truncate larger messages.
  char msg[256];
};
```

TIP: If C code generation can be made deterministic by implementing a `protoc` extension, use this
option instead of the AI agent emitting the C code for every proto message definition.

### Embedding python

We need an interface to the datamodel that AI agents can use efficiently and is flexible for general
use. We introduce a `ScriptableModelStorage` class that presents an API that accepts python scripts
to query and manipulate data.

The python scripts should not be able to write to the model. Of course this is very hard to enforce,
the script can just manipulate files using the posix file API, protection is best effort.

All proto messages deserialized while executing the script will use a single protobuf arena, when
the execution ends we can clear the arena in 1 go.

```
class ScriptableModelStorage {
public:
  // The result of the script can be stored to a file we do not provide any facility to
  // keep this mechanism flexible.
  // Consider using `/dev/shm` if the result from the script is just a few MBs.
  absl::Status Execute(absl::string_view py_script);
...
};
```

#### Cpython interpreter

AFAIK we can embed a statically linked python interpreter.

#### Python interop with C++

We previously introduced a C shim API so that we can create a module wrapping `ModelStorage` to be
imported by the script.

#### Python interop with protobuf

The important part here is to implement zero-copy, zero-serialization/deserialization
interoperability where reasonable.

For this reason, instead of using `protoc` to generate python code, we will use the C shim API to
manipulate data on the C++ side and just present python with an opaque pointer. We will generate a
python module to wrap the C API for all proto message definitions. It will expose only read methods.

TIP: If python code generation can be made deterministic by implementing a `protoc` extension, use
this option instead of the AI agent emitting the python code for every proto message definition.

#### Enabling cheapo AI models

We need to make it as easy as possible for cheap AI models to generate python scripts implementing
complex queries to the datamodel. Write `AGENTS_README.md`, a one-stop shop for these AI models to
understand how to operate the datamodel: they should not need to read any other document. This
includes the datamodel storage API, the proto message API and the conventions (see "Conventions"
section above).

To verify `AGENTS_README.md` is actionable, spawn a sonnet model and ask it to generate scripts to
fulfill the following queries:

* What was the revenue of alphabet in Q32025?
* Give the low and high price in 2025 for Merck Germany in EUR and USD.
* Give me the top 3 ETFs by total assets that contain NVDA in their top 10 holdings.

Of course at this point the DB is empty so we cannot actually run the scripts. An AI agent using a
more advanced model will have to read the scripts and determine whether they correctly answer the
query.

