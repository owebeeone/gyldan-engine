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

Installed consumers use `find_package(gyldan-engine CONFIG REQUIRED)` and link
`gyldan::engine`. Production use does not require GoogleTest or gyldan-testing.
See [requirements](dev-docs/REQUIREMENTS.md), [design](dev-docs/DESIGN.md) and
[agreed decisions](dev-docs/ENGINE_MEMORY_DECISIONS.md).
