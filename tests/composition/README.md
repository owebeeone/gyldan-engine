# Engine storage composition fixture

This fixture uses the actual heap Generations provider, object table, B+ radix
binding, and GrowList/GrowHistory radix slot binding. It does not replace any
of those structures with an in-memory model.

The raw Generations root points at an immutable Base-store anchor containing
the object table's stored state and a canonical model-root object ID. That ID
resolves to a copied model-root object holding the B+ root and directory state,
plus the Grow slot-domain/list/history references. Publication exports the
final object-table state after installing every S-level root. Writer startup
loads state from the acquired transaction's exact predecessor snapshot.

The tests cover persisted root reloads, copied-reference values in the index,
shared Grow slot domains, checked and unchecked providers, retained snapshots,
multiple segment rollovers, rollback of allocation and object-ID cursors, and
a publication-hook refusal that leaves every structure at the prior snapshot.

The Engine project includes the fixture with `add_subdirectory(tests/composition)`.
The directory also configures as a standalone CMake project and loads Engine's
dependency targets. It registers `Engine.storage-composition` and
`Engine.value-limits` with CTest. GoogleTest is used by the separate
structure-model tests.

`include/gyldan/engine/storage.h` exports the reusable `UnitStorage<Base>`
binding used by the model implementation. It provides immutable byte values,
ordered byte-key lookup/lower-bound/prefix scans, and numbered opaque record
history. Its pool, adopted-key forward intern dictionary and fixed-ID reverse
dictionary share the B+ slot domain; the reverse dictionary references the
same canonical key allocation. `InternId` is a unit-local coordinate and must
always be used with its owning unit. It is not a database-wide identity.

The fixture also covers empty/binary keys and values, intern deduplication and
reopen, canonical allocation reuse across snapshots, foreign canonical-key
rejection, and abandoned intern/variable-size allocation reuse. It includes
regressions for canonical null fixed references and the diagnostic address
index's replacement of stale interior allocation starts.

Each Base anchor stores its physical generation and a Base-store reference to
the previous immutable anchor. `View::previous()` retains the provider pin
while reloading the older object-table, index, intern, and history state. It
also traverses publications that record only lifecycle metadata and add no
numbered logical journal record. Old views expose the stored generation, not
the newer pin's generation, and cannot access later index/intern/history data.

`model_suites_test.cpp` also instantiates the exported structure-model suites:
B+ OrderedModel, radix MapAgainstModel, object-table TableAgainstModel and
Grow ListAgainstModel/HistoryAgainstModel. All run on checked and unchecked
Generations heap stores. B+ and Grow use the actual TableStore and radix
bindings, with their final table state persisted in Base-store anchors. The
exported independent oracles are reused, rather than copied into Engine.
GoogleTest and gyldan-testing are test-only dependencies.
