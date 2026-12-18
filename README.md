# gyldan-engine

The header-only C++23 implementation of the Gyldan Core database model:
schema-as-data, transactions, layered views, scan queries, history, validated
merges and resolved journal replay. Memory and Shared supply different storage
and lifecycle collaborators to the same implementation.

`BasicDatabase<Factory>` supplies Core storage sessions. The factory provides
one indexed `Storage` per independently written unit. `UnitStorage<Base>` binds
the real Generations, object-table, B+ tree and Grow structures; there is no
second whole-database map implementation. See the
[provider capabilities](dev-docs/PROVIDER_CAPABILITIES.md) for the factory,
journal, adoption and streaming-replay boundaries.

When a direct child's UUID is known, `parent.child_by_id(id)` checks the
parent's current child registry and admits just the selected child and
its required ancestry. The result has the same session, migration runner
and access rules as a child returned by `children()`.

For a ready heap assembly, use [gyldan-memory](../gyldan-memory/README.md).
Engine itself has no Files, Catalog, native Journal or Mapped dependency.
Native durability and recovery qualification belong to Shared and its providers.

With sibling dependency repositories available:

```sh
cmake --preset debug
cmake --build --preset debug --parallel 2
ctest --preset debug
```

The `release-unchecked` preset runs the same tests with the test-only
`GYLDAN_TEST_UNCHECKED` option, which selects unchecked default storage
policies for faster routine runs; see the gyldan-store README.

`release` and non-Windows `sanitize` presets are also provided. Tests include
real storage composition, model/schema/query/history/merge behavior, transaction
faults and replay, plus source rules, independent public-header compilation and
source/installed consumers. Memory's presets additionally run Engine with Core
provider conformance. GCI distributes these builds using private machine config.

## Read index

Engine keeps a read index in process memory for each open database. It
remembers what reads of published state found, per handle, and the schema
facts derived from them, so repeated reads do not return to storage. A commit
adds to it and does not invalidate it. It is never stored, and a read answered
from it returns what the same read of the store returns (ENG-48).

The CMake option `GYLDAN_ENGINE_READ_INDEX` is `ON` by default. Configure with
`-DGYLDAN_ENGINE_READ_INDEX=OFF` to build Engine, and everything that uses it,
without the index. `BasicDatabase::read_index()` gives an open database's
index: `set(Switch::off)` and `set(Switch::on)` for tests and benchmarks,
`statistics()` for its counters, and `limits()` for its bounds.

`tests/read_index_benchmark.cpp` times the same reads with the index on and
off: run `gyldan_engine_read_index_benchmark` with no argument, or with
`<concepts> <instances> <passes>`. See the
[design](dev-docs/READ_INDEX_DESIGN.md), the
[plan and implementation status](dev-docs/READ_INDEX_IMPLEMENTATION_PLAN.md)
and [which publications the index trusts](dev-docs/READ_INDEX_PUBLICATIONS.md).

Installed consumers use `find_package(gyldan-engine CONFIG REQUIRED)` and link
`gyldan::engine`. Production use does not require GoogleTest or gyldan-testing.
See [requirements](dev-docs/REQUIREMENTS.md), [design](dev-docs/DESIGN.md) and
[agreed decisions](dev-docs/ENGINE_MEMORY_DECISIONS.md).
