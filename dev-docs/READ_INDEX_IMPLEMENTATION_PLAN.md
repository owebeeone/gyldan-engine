# Read index implementation plan

26 November 2026, revised after review round 1
([READ_INDEX-RemPlan.md](READ_INDEX-RemPlan.md)), with the round-2
non-blocking corrections applied after acceptance
([READ_INDEX-ReviewVerdict.md](READ_INDEX-ReviewVerdict.md)). Work plan for the design in
[READ_INDEX_DESIGN.md](READ_INDEX_DESIGN.md). It is a plan, not a report that
anything is implemented.

Target: `main`, alpha. No stored format changes.

This plan authorises no work by itself. Each phase, phase 0 included, starts
on the owner's go-ahead.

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
| 0.1 | An Engine-level read benchmark in `gyldan-engine/tests`, in C++, on a synthetic database built by the benchmark: about 70 concepts, a three-deep handle stack and a few dozen instances per concept. It times property definitions, property reads, equality queries and concept listings. It uses no viewer code and no user data. | none |
| 0.2 | A differential harness in `gyldan-engine/tests`: run a read with the index on and off and compare results, driven by a list of transactions. Until the index exists it compares the direct path with itself. | none |
| 0.3 | Profile the tracked selection's first evaluation and record in `dev-docs` where its time goes. | none |
| 0.4 | Record in `dev-docs` every operation that publishes a change, whether its touched and created lists are complete, and how a reader can recognise an incomplete publication from the publication itself. Root bootstrap is already known to be incomplete (design, Exactness). If an operation cannot be recognised without a stored-format change, stop and return the question to the owner. | none |

Steps 0.1 to 0.4 are parallel. Step 0.4 gates step 2.2.

## Phase 1: foundations

Milestone: views carry an index owner that does nothing. Behaviour is
unchanged and all suites pass.

| Step | Goal | Needs |
|---|---|---|
| 1.1 | Amend ENG-48, ENG-73 and the clauses the design lists that are in `gyldan-engine`, through the review loop. The one clause in the workspace root's `dev-docs` is a follow-up with its own go-ahead. | D1 |
| 1.2 | Add the index owner to the open database and pass it into every place a view is constructed. Add the "unpublished" mark to a layer whose storage is not the publication of its (handle, change), and preserve it through every construction of a view from another view's layers, the raw constructor included. | none |
| 1.3 | Add the switch (default off), the process-wide override of the default, and the counters, and expose them through `gyldan-shared-py`. | 1.2 |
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
| 2.1 | The layer index and its absorbed range: per-layer lock, restart generation, absorption of touched and created lists from publication history into touch marks, and the rule that a fetched value is kept only if the generation is unchanged and the change is still in range. No index lock is held while the metadata mutex is acquired. A marked layer is never indexed. | 1.1, 1.2, 1.3, 1.4 |
| 2.2 | Restart rules: history unavailable; any failure during absorption; an incomplete publication recognised by the rule from step 0.4; non-incremental re-hydration, signalled by a lineage counter on the unit and never by taking a layer lock under the metadata mutex. The root rule: a root layer's range never includes change 0. Lock contention is not "unavailable". | 2.1, 0.4 |
| 2.3 | Slot entries behind `resolve_slot`. | 2.2 |
| 2.4 | Instance entries behind `instance_origin`. | 2.2 |
| 2.5 | Key-listing entries behind `keys`, carrying tombstones and the unkeyed entry. | 2.2 |
| 2.6 | Differential tests: ordinary commits; views below the range; handles that share a parent; a root read first at change 0 and then at change 1, and in the opposite order; a reader paused between fetch and store while the layer restarts; a view built through each raw-construction site from a prospective view, asserting zero index lookups by counter. | 2.3, 2.4, 2.5, 0.2 |

Steps 2.3, 2.4 and 2.5 are parallel.

## Phase 3: derived facts

Milestone: with the switch on, schema derivations are shared across instances
and survive data-only commits.

| Step | Goal | Needs |
|---|---|---|
| 3.1 | Schema classification of absorbed changes, by the engine's exact concept-identity test, and the schema epoch per layer. | phase 2 |
| 3.2 | Schema state per view, including each layer's restart generation, and the derived set it selects, with the derived set's own lock. A view selects none if any layer is outside its absorbed range or marked unpublished, or it has pending writes or a staged schema. | 3.1 |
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
| 5.1 | Move storage reads and derivations outside the locks. Add a multi-reader stress test, re-run the paused-reader test of step 2.6 against the unlocked path, and add a test that holds a reader inside absorption while another thread forces a non-incremental re-hydration and asserts both complete. | phases 2, 3, 4 |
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
