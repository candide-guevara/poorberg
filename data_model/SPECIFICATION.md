# Folder specs

The goal of this folder is to define the datamodel used to represent financial data.
What we call the "datamodel" (or simply model) is a set of protobuf message definitions and a set of custom options.
This document explains how to turn this source files into a working DB to store financial data.

IMPORTANT: Refer to SPECIFICATION.md at the root of the repository for expected agent behavior.

## Goals

* The datamodel must be space efficient.
* The datamodel must be optimized for read heavy workloads.
  Tradeoffs in write performance ar OK if they can be justified by speeding-up the reads.
* The datamodel must have built-in consistency checks and be normalized to reduce replication.
* The datamodel must be queriable by fast-cheap AI agents (ex claude-sonnet).
  This means the description of the model should be short and its semantics should be simple.

### Limitations

* We are not Bloomberg: perfect data and precise representation of the complexity of an instrument are out of reach.
  Instead we will focus on being 99% correct and introduce simplifications to standardize instruments
  across several dimensions to allow analytics.
  * For complex non-standard semantics the model has an annotation system to add text that can be understood
    by humans and AI agents.

### Best effort

* To save space, decimal values are represented using single precision.
  We may loose precision for big numbers like a company revenue. That is OK.
* Where resolution or precise time does not affect correctness, we translate time to timezone-agnostic dates.


## Bootstrapping

Each time important modifications are done to the model we must run the bootstrap process.

### Fix the model conceptually

* Fix typos in comments and this document.
* Fix proto syntax errors, missing includes and everything need for `protoc` to run successfully.
* Are the semantics of the model not clear (not enough comments, bad naming)? Ask me questions to improve it.
* Do you think the model is too oversimplfied in some aspect? (aka model lacks something fundamental about a particular financial asset).
* Are some of the enums defining a non-sensical taxonomy?

To run a smoke test of how good the model is at capturing financial facts, try to see how you would represent real data like:

* Can it represent accurately the reverse triangular merger used to create Alphabet from Google?
* Can it represent accurately the reverse morris trust used by Lockheed Martin to divest the business that merged with Leidos?
* Can it capture the main details of a standard ETF filling like for VT?
* Can the earnings report from companies in different sectors be represented in the model? Take for example
  a financial company like JPM and a defense company like RHM.


## Generate code

We need to turn a bunch of proto messages into a working DB with a usable API to query and store financial data.
`../storage/raw` contains a low level blob storage system that will handle the physical storage and retrieval.
The low level storage is based around teh concept of an `IdTree` that maps numerical IDs to blobs.
Those blobs will be length prefixed protos in wire format. Use variable length integer encoding for the length.

The following guidelines apply to all sections below:

* Add meaningful comments to the generated code, do not simply copy my pseudo-code verbatim.

Although generating code using AI is not a deterministic process, we do want the generation process to
consistenly produce correct, performant code that follows the designer intent. The following protocol
should be followed:

* Generate code for each of the subsections below INDENPENDENTLY. Split generated code in child
  subfolders where it makes sense.
* For each subsection, spawn a fresh subagent and ask it to generate the code and unittests.
* Spawn a fresh subagent to review to code generated and make sure it is correct and follows intent.
  Let the reviewer and author agent iterate until they converge. Create a commit to checkpoint progress.
* Spawn a fresh subagent to audit the code, look for MEANINGFUL performance benches and
  implement them. Benches must be targetted to measure the subsection being worked on, avoid any
  external dependency when reasonable. The subagent may decide there are no meaningful metrics
  to create benches for, that is OK. In that case skip the following steps about optimizing,
  otherwise create a commit to checkpoint progress.
* Spawn a fresh subagent to audit the code, look for low hanging perf optimizations,
  implement them and measure their impact against the subsection benches. Create a commit to
  checkpoint progress.
* Spawn a fresh subagent to audit the code and author a short SPECIFICATION.md doc for the
  folder to be consumed by humans and AI agents working on the code. Create a commit to
  checkpoint progress.

Use common sense and adapt the protocol when iterating with already existing code.

### From proto messages to IdTrees

Some messages are tagged with custom options like this:

```
message Foo {
  option (db_meta) = { type: TABLE };
  uint32 id = 1;
  uint32 bar = 2;
}
```

This means that the low level storage will contain an IdTree named `FooTable` whose
blobs will be serialized instances of `Foo`. Under `../storage/db`, we will create
an API to manipulate all the Idtrees:

```
class ModelStorage {
 public:
  absl::Status ReadFoo(uint32_t id, Foo* out) const;
  void ScanFoo(FooScanner scanner) const;
  absl::StatusOr<uint32_t> InsertFoo(const Foo& foo);
  absl::Status UpsertFoo(uint32_t key, const Foo& foo);
...
 private:
  RawStorage raw_; // lower layer from `../storage/raw`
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

Another added benefit is to shorten the amount of code an agent needs to know to read data.
This will be handy when asking cheaper AI models to generate queries from prompts.

#### About ID fields when reading/writing

All blobs to be stored in an IdTree have `id` as their first field.
`id` is useful only by code manipulating the data, in the DB the ID is stored in the IdTree so
it does not need to be stored twice. This means that methods in `ModelStorage` should clear it
when before persisting the blob and set it after reading it.

#### Special model metadata

The `DataModel` message proto is a special single row table, the `ModelStorage` API methods
generated will be different.

```
DataModel ReadMetadata() const;
DataModel SetUpdateTime(absl::Time) const;
```

Since the model data and generated code manipulating such data may not originate from the same git commit,
when opening the datamodel files the generated code must make sure it is compatible.

### Validation before writing

Messages in the data model have been annotated with custom options that define additional
constraints on some fields. See `meta.proto`. Code should implement validation logic to
enforce the constraints before any blob is persisted. Validation logic will be structured
in 2 different passes: message content (constraints that can be checked only by looking at
the proto message) and relational (constraints of the message with respect to what is
already in the DB). Validation logic will be in a separate compilation unit.

#### Validating message content constraints

For each blob to persist, generate a `absl::Status ValidateFooContent(const Foo&)` helper function.

#### Validating relational constraints

For each blob to persist, generate a `absl::Status ValidateFooRelational(const Foo&, const ReadIf&)` helper function.
`ReadIf` will be an interface shim to introduced to decouple the validation code from the storage code.
The prod implementation will simply be a death simple wrapper around `ModelStorage`.



### Accessing comments and notes

Look at `notes.proto`, it describes a distinct DB for storing notes about fields
when the semantics are too complex for the message proto to capture, to link
data to sources, ...

The API layer will bridge the gap between the 2 databases and present them
conceptually as one. However core functionality MUST be available without access
to the notes DB.

Note: When using `protoc` make sure comments are saved in the generated code.

#### Helpers

Introduce the following helper functions make extracting notes and comment easy.

* `absl::StatusOr`

#### Helper to print definitions with comments
#### Helper to get notes from paths
#### Helper to print messages with comments
#### Comments

### Higher level read primitives
#### Building indexes

// A proto field to be indexed. The index is NOT persisted but created on the fly
// when the file is opened. Example:
// message Foo {
//   option (db_meta) = { type: TABLE };
//   uint32 id = 1 [(db_meta) = { type: UNIQUE_PRIMARY_ID }];
//   string col = 2 [(db_meta) = { type: INDEX }];
// }
// The resulting FooTable will have an index mapping `col` to row ids.
// This may entail "hoisting" fields on nested messages. Example:
// message Bar {
//   option (db_meta) = { type: TABLE };
//   uint32 id = 1 [(db_meta) = { type: UNIQUE_PRIMARY_ID }];
//   message Baz { string col = 1 [(db_meta) = { type: INDEX }]; }
//   Baz baz = 2;
// }
// Hoisting is allowed on repeated fields, in such case only the first element is hoisted.
// `INDEX` is only valid in table messages or their nested children.
// The proto field must be scalar. Strings will be truncated at 255 bytes.
// TIP: `INDEX` should be among the first fields of a message, that way the index can be built
// by deserialising only the head of the message.
INDEX = 5;

### Extending `protoc`

#### Validating no circular dependencies

Before generating code from the datamodel protobuf messages, make sure the constraints defined
in custom options does not create a circular dependency like:

```
message Foo {
  option (db_meta) = { type: TABLE };
  uint32 id = 1 [(db_meta) = { type: FOREIGN_KEY, foreign_table: "Bar" }];
}
message Bar {
  option (db_meta) = { type: TABLE };
  uint32 id = 1 [(db_meta) = { type: FOREIGN_KEY, foreign_table: "Foo" }];
}
```

Fo course this applies to the transitive closure for foreign key and applies to all fields tagged,
not only `id` fields.

### C API shim

### Embedding python

### Loading data into the DB
