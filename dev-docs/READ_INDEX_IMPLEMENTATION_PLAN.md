# Read index implementation plan

26 November 2026, revised after review round 1
([READ_INDEX-RemPlan.md](READ_INDEX-RemPlan.md)), with the round-2
non-blocking corrections applied after acceptance
([READ_INDEX-ReviewVerdict.md](READ_INDEX-ReviewVerdict.md)), and revised after review rounds 3 and 4
([READ_INDEX-RemPlan-2.md](READ_INDEX-RemPlan-2.md),
[READ_INDEX-RemPlan-3.md](READ_INDEX-RemPlan-3.md)). Work plan for the design in
[READ_INDEX_DESIGN.md](READ_INDEX_DESIGN.md). It is a plan, not a report that
anything is implemented.

Target: `main`, alpha. The plan needs no stored-format change as written.
Stored-format changes are allowed, and compatibility with earlier alpha data
is not required (owner, 26 November 2026).

This plan authorises no work by itself. Each phase, phase 0 included, starts
on the owner's go-ahead.

## Implementation status

26 November 2026. The owner gave the go-ahead for every phase, asked for the
index to be a build flag that is on by default, and asked for a commit per
step. Phases 0 to 5 are implemented in `gyldan-engine` and committed. This
section records what was built, what differs from the plan below, and the
phase 6 answers. The plan's tables are kept as written.

### What differs from the plan

| Plan | As built | Why |
|---|---|---|
| A switch that is off by default, with a process-wide override, and step 5.6 to turn it on | The build flag `GYLDAN_ENGINE_READ_INDEX`, on by default. With it off the engine is built without the index. A per-database switch remains for tests and benchmarks. | Owner's decision. |
| An index owner passed into every place a view is constructed (step 1.2) | A stamp carries its layer's index. A view reaches the index through its layers' stamps, so no view construction changed. | A layer without a stamp then has no way to reach an index at all. |
| A layer whose handle, change and storage are set only at construction | The layer stays an aggregate. A stamp attests one handle and change, and a layer altered afterwards no longer matches it and reads directly. | Same guarantee for a renamed change, without changing about five hundred uses of the layer's fields. The stamp does not attest the storage, which no code assigns. |
| Fetches under the lock until step 5.1 | Fetches and history lookups run outside the lock from the first commit. | The restart generation rule was needed either way. |
| Values evicted least recently used; one budget in bytes | Each layer counts cached value versions and touch marks separately. Admission at the value limit evicts one least recently used probationary version and preserves its marks. A hit promotes a version to the protected queue when that queue has a nonzero limit. Over the mark bound, the layer restarts. Derived sets are counted per database and all forgotten at the bound. | Counting entries is exact and cheap; an entry's weight in bytes depends on the values read. |
| No range includes change 0 (an early reading of the root rule) | Only a root layer excludes change 0. A child's first change is an ordinary commit. | The viewer's child handles sit at change 0 and were left unindexed until this was corrected. |
| Step 1.3 exposes the switch and counters through `gyldan-shared-py` | Done, with a change in `gyldan-shared` as well: `Storage::read_index()`. In Python, `database.read_index_statistics()` and `database.set_read_index(bool)`. | The Shared assembly builds its engine privately, so the binding could not reach the index without it. The owner approved the `gyldan-shared` change on 26 November 2026. |

### Proposed defaults for the bound (step 5.3)

For the owner to confirm. Per layer index: 2^20 kept values and 2^22 touch
marks. Per database: 256 derived sets. The unit is entries, not bytes. The gap
above which a layer restarts instead of catching up is 4096 changes.

### Tests

- `tests/read_index_entry_test.cpp`: the versioned entry.
- `tests/read_index_layer_test.cpp`: lineage and stamps, the absorbed range,
  every restart rule, a reader paused between fetch and store across a
  restart, lists fetched across a restart, an absorber that meets a newer
  lineage, the bounds, and schema positions.
- `tests/read_index_test.cpp`: an indexed and a direct database fed the same
  transactions and compared after each one: ordinary commits, older versions,
  root bootstrap in both orders, overlay and copy-on-write children, schema
  changes, retained snapshots, open transactions, a second and a third
  database owner over the same storage, and readers on fixed views under a
  writer.
- `tests/read_index_benchmark.cpp`: step 0.1, also run as a test that
  requires every layer of a captured view to be served.
- The existing Engine suite (47 tests) and the `gyldan-shared` suite (62
  tests) pass with the index on. The concurrent case and the rule tests are
  clean under the thread sanitizer.

Removing each kind of touch mark in turn, and misclassifying a schema change,
each made the differential test fail.

The Python methods were exercised against a copy of the viewer catalog with
the rebuilt binding. `tests/test_read_index.py` in `gyldan-shared-py` covers
the same ground and was not run here, because that Python has no `pytest`.

**Not tested as the plan describes:**

- No test forces a non-incremental re-hydration of a database, with or
  without a different row. That needs a storage double the engine tests do not
  have. The lineage rule is tested at the index level with a scripted history.
- No test pauses a catch-up replay inside a re-hydration. The rule that only
  the receiver's thread stamps while rebuilding is implemented and untested.
- `receiving_source`, `pinned_version` and the suffix constructions are not
  tested per layer. They are exercised by the migration suites with the index
  on, and a differential failure there would show as a failing suite.
- A real second process, read-only opens with a concurrent writer, and fork.
  Two owners over one storage in one process stand in for the first.

### Platforms

Built and tested through `gyldan-gci` on 26 November 2026, debug and release.

| Platform | `gyldan-engine` (55 tests) | `gyldan-shared` (62 tests) |
|---|---|---|
| GCC 14.3 on WSL | passed both | debug passed; the run reached the runner's 30-minute limit in the release build |
| Clang 18.1 on WSL | passed both | passed both |
| MSVC 19.44 | passed both | passed both |
| macOS, Apple Clang 21 | passed both | passed both |
| Raspberry Pi, GCC 14.2, XFS volume | debug passed; release built and 54 of 55 passed before the 30-minute limit, with the existing `engine.database` test still running | not run |
| MSVC 19.33 (`win-x86-magenta`) | not run: the host did not answer | not run |

Three things were fixed to get there. MSVC rejected a constant condition in
the index code. Clang 18 against libstdc++ 15 rejected one `insert_or_assign`
call in `migration_publication.h`, which it also rejects in the engine as it
was before the index. The differential test took about 1,100 s in a debug
build and was split into nine registered cases with the built-in concepts'
members sampled. `gyldan-shared-py` was compiled on macOS only.

### Measurements

Outputs are in [read-index-measurements](read-index-measurements).

| Workload | Index off | Index on, first | Index on, repeated |
|---|---|---|---|
| Engine benchmark: 70 concepts, 36 instances each, 3 layers | 21.8 s | 0.73 s | 23 ms |
| Engine benchmark: 4 concepts, 2000 instances each | 64.0 s | 2.0 s | 72 ms |
| Viewer: 24 reads on 3 handles, real binding | 48.8 s | 1.42 s | 0.97 to 1.19 s |
| Viewer: live queries | 498 ms | 15 ms | 9 ms |
| Viewer: Concepts watch | 706 ms | 26 ms | not measured |
| Viewer: tracked selection, first evaluation | 162 ms | 157 ms | 163 ms |

The viewer replies were compared between the two builds for the two read
passes made before any write: 24 of 24 identical in each.

### Deferred until after alpha 4

- **`if constexpr`.** The owner has a rule against it. The index's one use on
  a build constant was removed: the build-selected header now decides whether
  a stamp is issued. Two uses remain in `read_index_derived.h`, both
  `if constexpr (requires { ... })` on a template parameter, the form the
  engine already uses elsewhere. The owner decided on 26 November 2026 that
  these, and the question of `if constexpr` generally, are addressed after
  the alpha 4 release.

### Phase 6 answers

- **6.1 Tracked selections.** The index does not help, and a sample shows why
  ([tracked_selection_sample.txt](read-index-measurements/tracked_selection_sample.txt)).
  All of the time is in `Evaluation::changes`, which walks each record's
  instance history. About 70% is `UnitMetadata::history_metadata`, decoding
  each change's stored lists again for every record, and the rest is building
  the history cursor. It makes no model read the index could serve.
  Proposal, not implemented: keep each hydrated publication's decoded lists
  once per process, or answer "which changes touched this instance" from the
  instance's touch marks where the layer index has absorbed them. Either is a
  change to the history reader and needs its own go-ahead. The proposal also
  settles whether the history lookup should return a stamp: it should not
  need to.
- **6.2 Equality queries at volume.** With 2000 instances per concept an
  equality query that tests every instance takes 2.1 ms indexed, about one
  microsecond per candidate, against 836 ms direct. A value index is not
  needed at this volume.
- **6.3 Older versions.** Not extended. A version below a layer's range reads
  directly and is correct. The viewer workload reads no version below its
  range, so nothing shows a need.
- **6.4 Binding-level result cache.** Not kept. The probe's binding cache
  reached about 0.8 s on the same reads, and the engine index alone now
  reaches 0.97 to 1.19 s with none of its invalidation rules.
- **6.5 Viewer re-measured.** In the table above.

What remains of the viewer's read time is the worker's repeated calls, as the
plan says under "Not in this plan".

## Scope

The same list appears in the design.

- **Deliverable:** the process-private read index in `gyldan-engine`, with its
  tests and benchmarks.
- **May be changed:** `gyldan-engine`. `gyldan-shared-py` for step 1.3 only
  (the switch and counters exposed to Python).
- **Reference only:** `gyldan-core`, `gyldan-shared`, `gyldan-query`, the
  storage libraries, and the Gyld viewer repositories (`gyld-gyldan-db`,
  `gyld-gyldan-ui`).

Each phase is a milestone. Each step has one goal and aims at under 500 lines
of change. Steps marked parallel have no dependency on each other.

## The switch

The index is **off by default** through phases 1 to 4. While off it absorbs
nothing and holds nothing, and every read takes today's path. Tests and
benchmarks turn it on explicitly, and until step 5.6 it is for tests and
benchmarks only. A process-wide override of the default (step 1.3) lets an
existing suite run with the index on without being edited. Step 5.6 turns the
default on, and is the owner's decision.

## Decision needed

**D1. ENG-48 and ENG-73.** ENG-48 says Engine keeps no cache of values. The
design lists every clause that states or tests it. Phase 2 needs them amended
to permit a disposable, process-private read index. If the owner declines,
level 1 moves above Engine and this plan is replaced.

D1 gates step 1.1, and step 1.1 gates phase 2. Phase 0 and steps 1.2 to 1.4
do not depend on D1.

**Decided 26 November 2026: amend.** ENG-48, ENG-73 and the clauses in
`gyldan-engine` are amended at the owner's direction. The owner decided the
review loop is not necessary for the amendment, so step 1.1 is complete and
the amendment is unreviewed.

## Phase 0: evidence and harness

Milestone: Engine has its own benchmark and differential harness, and the two
things the design still assumes are measured or recorded.

| Step | Goal | Needs |
|---|---|---|
| 0.1 | An Engine-level read benchmark in `gyldan-engine/tests`, in C++, on a synthetic database built by the benchmark: about 70 concepts, a three-deep handle stack and a few dozen instances per concept. It times property definitions, property reads, equality queries and concept listings, and once the index exists it asserts that the layers of an ordinary captured view are served from it. It uses no viewer code and no user data. | none |
| 0.2 | A differential harness in `gyldan-engine/tests`: run a read with the index on and off and compare results, driven by a list of transactions. Until the index exists it compares the direct path with itself. | none |
| 0.3 | Profile the tracked selection's first evaluation and record in `dev-docs` where its time goes. | none |
| 0.4 | Record in `dev-docs` every operation that publishes a change, whether its touched and created lists are complete, and how a reader can recognise an incomplete publication from the publication itself. Root bootstrap is already known to be incomplete (design, Exactness). If an operation cannot be recognised from what is stored today, record the stored-format change that makes it recognisable; step 2.2 makes that change. A change outside `gyldan-engine` needs its own go-ahead. Also record whether any storage provider can replace a live unit's history with one whose rows or first retained publication differ from it. | none |

Steps 0.1 to 0.4 are parallel. Step 0.4 gates step 2.2.

## Phase 1: foundations

Milestone: views carry an index owner that does nothing. Behaviour is
unchanged and all suites pass.

| Step | Goal | Needs |
|---|---|---|
| 1.1 | Amend ENG-48, ENG-73 and the clauses the design lists that are in `gyldan-engine`, through the review loop. The one clause in the workspace root's `dev-docs` is a follow-up with its own go-ahead. | D1 |
| 1.2 | Add the index owner to the open database and pass it into every place a view is constructed. Add the per-handle lineage counter (atomic, only increasing, held by the index owner) and the publication stamp on a layer. The stamp is absent by default and is given only at the sites in the design's table, through the one constructor those sites use. A layer's handle, change and storage are set only at construction; renaming goes through one helper that returns an unstamped layer, which `prospective_publication` uses. Stored ancestor layers are never re-stamped. No stamp is issued while the rebuilding flag is set except on the replay receiver's thread, and the flag is read inside the metadata critical section that looks the publication up; make the flag atomic. The counter is incremented before the history is replaced. Neither the counter nor the stamps depend on the switch. | none |
| 1.3 | Add the switch (default off), the process-wide override of the default, and the counters, including hits and bypasses per layer and bypasses by reason, and expose them through `gyldan-shared-py`. | 1.2 |
| 1.4 | Add the versioned-entry type: touch marks, values by segment, segment selection. Unit tests only. | none |

Steps 1.2 and 1.4 are parallel.

## Phase 2: the layer index

Milestone: with the switch on, slot, instance and key-listing reads are served
from the index, safely under concurrent readers.

The probe measured the layer index alone at about 4.3 s on the viewer
workload, against about 44 s unmodified (design, Evidence). The acceptance
figure for this phase is set on the step 0.1 benchmark when that exists.

| Step | Goal | Needs |
|---|---|---|
| 2.1 | The layer index and its absorbed range: per-layer lock, restart generation, absorption of touched and created lists from publication history into touch marks, and the rule that a fetched value is kept only if the generation is unchanged and the change is still in range. Eligibility: a layer is indexed only if its stamp equals the index's lineage; a newer stamp restarts the index; an older or absent stamp reads directly. No index lock is held while the metadata mutex is acquired, and view construction takes no index lock. History and the lineage counter are read in one metadata critical section, together with the rebuilding flag, and fetched lists are installed only if the flag was clear, the generation is unchanged and that lineage equals the index's and the layer's stamp. A restart generation only increases, including across switching off and on. | 1.1, 1.2, 1.3, 1.4 |
| 2.2 | Restart rules: history unavailable; any failure during absorption; an incomplete publication recognised by the rule from step 0.4; a stamp newer than the index's lineage after a non-incremental re-hydration, which increments the lineage counter where it replaces the history and takes no index lock; an absorber that reads a lineage newer than the index's restarts the index with an empty range and does not seed it. Absorption installs nothing while the rebuilding flag is set. The root rule: a root layer's range never includes change 0. Lock contention is not "unavailable". | 2.1, 0.4 |
| 2.3 | Slot entries behind `resolve_slot`. | 2.2 |
| 2.4 | Instance entries behind `instance_origin`. | 2.2 |
| 2.5 | Key-listing entries behind `keys`, carrying tombstones and the unkeyed entry. | 2.2 |
| 2.6 | Differential tests: ordinary commits; views below the range; handles that share a parent; a root read first at change 0 and then at change 1, and in the opposite order; a reader paused between fetch and store while the layer restarts; a view built by `receiving_source` from a prospective view over a fixture at least three layers deep with an anchor at least two layers shorter than the frontier, asserting by per-layer counters zero lookups and no absorbed range for the unstamped front layer, zero lookups on the pinned tail, and hits for the stamped middle layer; a suffix-constructed view, asserting its layers are served; a fresh view at a prospective change after that change is published, asserting it is served; a layer built from parts in the test with a change one above its storage, asserting zero lookups; a transaction view with a staged schema, asserting a published layer is served and the front layer of `class_schema()` is not; a forced non-incremental re-hydration with a different row at the same handle and change, read through a retained view and a fresh view in both orders, asserting each equals the direct path and the restart counter increments; after that re-hydration and before any fresh view is read, many lookups through a retained view above the range, asserting absorption enters the metadata mutex at most once and each read equals the direct path; a copy-on-write child created before its parent's forced re-hydration, read by a fresh capture and by `at` an earlier change after a fresh parent view has filled the parent's index, asserting each equals the direct path with zero hits on the parent layer; a database reopened from storage, asserting a copy-on-write child's ancestor layers and a historical view's base layers are served; a stamped layer renamed through the helper, asserting it is unstamped with zero lookups. The tests force the re-hydration with a storage double in `gyldan-engine/tests` that controls its own generation numbers. This step also adds to the step 0.1 benchmark the assertion that an ordinary captured view is served. | 2.3, 2.4, 2.5, 0.2 |

Steps 2.3, 2.4 and 2.5 are parallel.

## Phase 3: derived facts

Milestone: with the switch on, schema derivations are shared across instances
and survive data-only commits.

| Step | Goal | Needs |
|---|---|---|
| 3.1 | Schema classification of absorbed changes, by the engine's exact concept-identity test, and the schema epoch per layer. | phase 2 |
| 3.2 | Schema state per view, including each layer's restart generation, and the derived set it selects, with the derived set's own lock. A view selects none if any layer is not eligible or is outside its absorbed range, or it has pending writes or a staged schema. Eligibility is checked under each layer's lock when the schema state is computed. | 3.1 |
| 3.3 | Ancestry and definition references. | 3.2 |
| 3.4 | Property definitions and single-property lookup. If computing a concept's definition list fails, nothing is kept and a single-property lookup takes the direct path. Record whether keeping definitions singly is worth its cost (design, open question 6). | 3.2 |
| 3.5 | Concept identity by name. | 3.2 |
| 3.6 | Differential tests: new concept, new property, changed definition, changed inheritance; a copy-on-write child whose parent's schema changed after its birth, read after the parent's index was seeded at its head; `parent.at(birth)`; the same with a restart forced between reads; a single-property read on a concept with a damaged sibling definition. | 3.3, 3.4, 3.5, 0.2 |

Steps 3.3, 3.4 and 3.5 are parallel.

## Phase 4: concept members

Milestone: with the switch on, listing a concept's instances does not scan
storage. This phase needs phase 2 only and can run alongside phase 3.

| Step | Goal | Needs |
|---|---|---|
| 4.1 | During absorption, read each created instance's row from that publication to learn its concept, and mark the concept-members entry. | phase 2 |
| 4.2 | Concept-members entries, in the layer's creation order, behind the per-layer listing used by `instances_of` and queries. Pending creations still follow the committed layers. | 4.1 |
| 4.3 | Differential tests over creations in the handle, in a parent and in a child, checking order. | 4.2, 0.2 |

The probe measured phases 3 and 4 together: about 1.2 s on the viewer
workload. Neither was measured alone. The viewer figure is re-established only
by step 6.5; phase acceptance uses the step 0.1 benchmark.

## Phase 5: hardening and the default

Milestone: the owner can turn the index on by default.

| Step | Goal | Needs |
|---|---|---|
| 5.1 | Move storage reads and derivations outside the locks. Add a multi-reader stress test, re-run the paused-reader test of step 2.6 against the unlocked path, and add a test that holds a reader between its history fetch and its retake, forces a non-incremental re-hydration, lets a second reader restart the layer at the same change, and releases the first. It asserts that both complete, that the first reader's lists were not installed, that fresh reads equal the direct path, and that a view captured after the re-hydration does not hit a derived set stored before it. Add a test that holds a reader after it releases the layer lock and before its history fetch, forces the re-hydration with no second reader, and releases it: nothing is installed, the index has restarted empty, and the read equals the direct path. Add a test that pauses a catch-up replay inside a forced non-incremental re-hydration, between replacing the history and replacing the latest publication, while a second thread calls `at` on a fixed handle of that unit and forces a last-admitted capture: both front layers are unstamped, a reader beyond the range installs nothing, and after the rebuild a fresh view equals the direct path. Run the stress test under a thread sanitiser, including a catch-up replay that refreshes a parent while a reader holds a retained view of it. | phases 2, 3, 4 |
| 5.2 | Lookup keys that do not allocate. | phase 2 |
| 5.3 | Memory bound covering values, touch marks and derived sets, with eviction of values and a layer restart when marks exceed the budget or a gap exceeds a stated size. Propose the default and its unit to the owner. | phases 2, 3 |
| 5.4 | Differential tests in `gyldan-engine` over merges, migrations and copy-on-write handles, using the record from step 0.4. A second process committing, read-only opens with a concurrent writer, and fork are simulated with a second database owner over the same storage. Testing them in the Shared assembly itself is outside this scope and needs its own go-ahead. | phases 2, 3, 4 |
| 5.5 | Run the existing Engine and Shared suites with the index on through the process-wide override, without editing them, and the storage study's read benchmarks. | phases 2, 3, 4 |
| 5.6 | Turn the default on. | 5.1 to 5.5, owner decision |

Steps 5.1, 5.2 and 5.3 are parallel. Steps 5.4 and 5.5 are parallel.

## Phase 6: follow-ups

Milestone: each remaining open question in the design has a recorded answer.
Every step is independent and each needs the owner's go-ahead.

| Step | Goal |
|---|---|
| 6.1 | Tracked selections: from the step 0.3 profile, write a proposal for whether and how the index should serve them. |
| 6.2 | High-volume probe of equality queries, to decide whether a value index is needed. |
| 6.3 | Extend the absorbed range downward for older versions, if step 2.6 shows they matter. |
| 6.4 | Decide whether a binding-level result cache is worth keeping. |
| 6.5 | Re-measure the Gyld viewer workload against the implemented index. This needs the viewer repositories and a catalog, which are outside this plan's scope. |

## Dependencies

```text
D1 ─► 1.1 ─┐
1.2 ─► 1.3 ┼─► 2.1 ─► 2.2 ─► 2.3, 2.4, 2.5 ─► 2.6
1.4 ───────┘          ▲                        ▲
0.4 ──────────────────┘                        │
0.2 ───────────────────────────────────────────┴─► 3.6, 4.3, 5.4

phase 2 ─► 3.1 ─► 3.2 ─► 3.3, 3.4, 3.5 ─► 3.6
phase 2 ─► 4.1 ─► 4.2 ─► 4.3
phases 2, 3, 4 ─► 5.1, 5.4, 5.5
phase 2 ─► 5.2
phases 2, 3 ─► 5.3
5.1 to 5.5 ─► 5.6
0.3 ─► 6.1
```

## Not in this plan

- The viewer worker's repeated calls in `gyld-gyldan-db`. They are what remains
  of the viewer's read time once Engine is indexed, and need a separate plan.
- Declared or persisted property indexes (ENG-62, ENG-63).
