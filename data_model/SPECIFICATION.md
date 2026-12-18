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
