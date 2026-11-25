# Read index design

26 November 2026, revised after review round 1
([READ_INDEX-RemPlan.md](READ_INDEX-RemPlan.md)), with the round-2
non-blocking corrections applied after acceptance
([READ_INDEX-ReviewVerdict.md](READ_INDEX-ReviewVerdict.md)). Design for a
process-private, on-demand read index inside Engine. It is a proposal, not a
report that anything is implemented. The phased work is in
[READ_INDEX_IMPLEMENTATION_PLAN.md](READ_INDEX_IMPLEMENTATION_PLAN.md).

Target: `main`, alpha. Nothing stored changes, so the workspace release
compatibility policy is not engaged.

## Purpose

A committed read in a long-lived process should not repeat work the process
has already done. The index removes that repetition without changing stored
data or the result of any read.

The index is held in process memory only. It is filled as entries are first
read, and each new transaction extends it. A commit invalidates nothing. A
layer's index starts again only in the cases listed under
[Restarting a layer](#restarting-a-layer).

### Where the requirement comes from

The owner asked why the Gyld on Gyldan viewer's ordinary reads take seconds on
an in-memory database, and proposed an in-process index that contains entries
across all transactions, is built on demand, and is added to when new
transactions arrive. Measurements on the viewer's catalog located the cost in
Engine's read path and showed that the proposal removes it.

### Scope

The same list appears in the plan.

- **Deliverable:** the process-private read index in `gyldan-engine`, with its
  tests and benchmarks.
- **May be changed:** `gyldan-engine`. `gyldan-shared-py` only to expose the
  switch and counters to Python.
- **Reference only:** `gyldan-core`, `gyldan-shared`, `gyldan-query`, the
  storage libraries, and the Gyld viewer repositories (`gyld-gyldan-db`,
  `gyld-gyldan-ui`).

Out of scope, and unchanged by this design:

- the stored format, journals and records;
- shared-memory, persisted or declared indexes (ENG-62, ENG-63 stay deferred);
- result caches a binding or an application may keep above Engine;
- the viewer worker's repeated calls in `gyld-gyldan-db`, a separate fix.

## Evidence

The figures come from a probe built from scratch copies of the Engine headers
and the Python binding, run on copies of the viewer catalog (67 concepts,
seven handles, a few dozen records). No repository was changed. The probe is
not production code and is not in any repository.

Each row below names the file its figures come from. The files are in the
session scratchpad
`/private/tmp/claude-501/-Volumes-projects-limbo-gyldan-wz/c73b7cf3-e263-44b0-a815-97e20a9f7a9e/scratchpad/`,
which is not durable.

| File | Runner | What it ran |
|---|---|---|
| `core_ops.out` | `core_ops.py` | Unmodified build; native time per operation for nine single reads |
| `binding_schema_only.out` | `native_probe_run.py off,schema` | 21 reads; descriptor-graph cache in the binding |
| `binding_all.out` | `native_probe_run.py off,all` | 21 reads; full result cache in the binding |
| `binding_txn_live.out` | `txn_live_probe.py` | 24 reads; full result cache in the binding |
| `engine_probe.out` | `engine_probe.py` | 24 reads; layer index attached to handle views only |
| `loop.out` | `loop_suite.py 1 0` | 24 reads; layer index on every view; one mode, no comparison |
| `engine_probe2.out` | `engine_probe.py` | 24 reads; layer index, derived facts and concept members together |

### Where the time goes today

From `core_ops.out`, for one folders read on a workstream handle (4.04 s,
1,136 native calls):

| Native call | Calls | Each |
|---|---|---|
| Property reading | 198 | 9.05 ms |
| Equality query | 46 | 20.81 ms |
| Schema descriptor graph | 82 | 9.48 ms |

Native calls are 79% of the time in one of the nine reads and 98% to 99% in
the other eight.

The cause is repeated derivation. Every read re-resolves the instance's
concept and walks the concept's ancestry and property definitions through
storage, and does so again for each referenced instance. The workspace's
`STORAGE_EFFICIENCY_STUDY.md` measured the same thing at volume: about 29
storage lookups per property reading of a two-property concept (its line 220).

### What was measured

Viewer reads across the mounted handle, a workstream and a child of a
workstream. Times are for the whole set.

| Configuration | File | First load | Repeat | After a commit |
|---|---|---|---|---|
| Unmodified, 24 reads | `engine_probe2.out` | 44.5 s | 43.6 s | 46.3 to 50.0 s |
| Descriptor-graph cache in the binding, 21 reads | `binding_schema_only.out` | 17.7 s | 15.2 s | 15.3 to 15.4 s |
| Full result cache in the binding, 21 reads | `binding_all.out` | 9.6 s | 0.76 s | 0.97 to 0.99 s |
| Full result cache in the binding, 24 reads | `binding_txn_live.out` | 9.5 s | 0.81 s | 1.0 to 2.3 s |
| Layer index on handle views only, 24 reads | `engine_probe.out` | 8.2 s | 8.2 s | 8.6 to 9.2 s |
| Layer index on every view, 24 reads | `loop.out` | 4.6 s | 4.3 s | not run |
| Layer index, derived facts and concept members, 24 reads | `engine_probe2.out` | 1.25 s | 1.09 s | 1.19 to 1.35 s |

The 21-read runs take 42.4 to 43.2 s unmodified.

Other paths, from `engine_probe2.out`, unmodified against the last
configuration:

| Path | Unmodified | Indexed |
|---|---|---|
| Queries rerun on a live handle | 531 to 555 ms | 10.2 to 10.7 ms |
| Concepts watch snapshot | 694 ms | 23 ms |
| Concepts watch advance after a commit | 37 ms | 13 ms |
| Tracked selection, first evaluation | 163 ms | 159 ms |

### What was compared

- **Viewer reads and live-handle queries** were run with the index on and off
  in one process and the replies compared. They were equal on all fifteen
  rows of `engine_probe2.out` sections A and B, each compared in two modes,
  and in every phase of the three binding runs.
- **The Concepts watch and the tracked selection** were timed in each mode but
  their results were not compared.
- **`loop.out`** ran one mode and compared nothing.

### What the measurements show

1. **A descriptor cache alone is not enough, and neither is a slot index
   alone.** The binding's descriptor-graph cache gave 2.8 times. The layer
   index alone gave about 10 times. The layer index with derived facts and
   concept members gave about 40 times, and the first load costs about the
   same as a repeat. Derived facts inside Engine were not measured without the
   layer index, and derived facts and concept members were not measured
   separately.
2. **A commit costs little.** The five commits that added no handle each
   caused 29 to 215 new storage fetches and at most two derived
   recomputations. No layer index was restarted.
3. **A new handle costs one derived set.** The run's last row follows a
   `handle.create`. It shows 411 fetches and 75 derived computations. The
   likely cause is that the new handle is a new layer stack, so a new schema
   state whose derived set is computed once. No counter in the retained files
   separates states, so this is an inference.
4. **Coverage matters.** With the index attached only where a handle produces
   its view, live-handle queries improved 28 to 30 times but the viewer reads
   only 5.4 times. The counters showed 9.7 million lookups on views that had
   no index. The likely source is the views Engine builds itself, without a
   handle producing them, for captured reads and query evaluation; the
   counter does not say which.

The tracked selection's first evaluation did not improve. Its cost has not
been profiled.

## Structure

Two levels, both owned by the open database.

### Level 1: the layer index

One per handle (layer). It records what that layer's own model rows say:

| Entry | Key | Value |
|---|---|---|
| Slot | instance, property, key | value, tombstone, or absent in this layer |
| Instance | instance | concept, or absent in this layer |
| Key listing | instance, property | the layer's own entries for that property, including tombstones and the unkeyed entry |
| Concept members | concept | instances of exactly that concept created in this layer, in creation order (ENG-44) |

Each entry keeps:

- its **touch marks**: the ascending changes of this layer that rewrote it;
- its **values by segment**: one value for each interval between consecutive
  touch marks that has been read.

A lookup at change *n* selects the segment that *n* falls in. If that segment
has a value, it is returned. Otherwise the value is read from the layer's
storage at *n* and kept for the whole segment.

### Level 2: derived facts

One set per schema state (defined below), shared by every view in that state:

- concept ancestry;
- definition references and property definitions per concept;
- concept identity by name.

Derived facts are computed through level 1, so a miss is cheap as well.

### How a view uses the index

A view is a stack of (handle, change) layers, nearest first, as today.

- `resolve_slot`, `instance_origin` and `keys` consult pending writes first,
  as now, and then ask each layer's index using that layer's change.
- The per-concept listing asks each layer's index and then appends pending
  creations, as now (`model_view.h:488-494`).
- Pending writes are never indexed.

**A layer is indexed only if its storage is the publication of its (handle,
change).** The rule is on the layer, not on how the view was made. A layer
that names a change its storage does not hold carries an "unpublished" mark,
and every construction of a view from another view's layers preserves that
mark. A view with a marked layer does not use the index for that layer and
selects no derived set.

Examples of views with such a layer:

- a prospective-publication view, which names a change that is not published
  while reading the previous change's storage (`model_view.h:248-266`);
- any view built from one: through `committed()`, `class_schema()`, a copy, or
  the raw constructor (`migration_resolution.h:44`, `104-106`, `239`;
  `database.h:2060`, `2578`);
- a staged-schema view.

One indexed read through such a layer would file old storage under a new
change number for every later reader, so this is a correctness rule, not an
optimisation. No current call reaches the raw-constructor sites with a
prospective front layer; the rule is stated on the layer so that it does not
depend on that staying true.

A workstream, its parent and the ontology share one index per layer. A view of
an older version inside the absorbed range selects older segments of the same
entries.

## Absorbing transactions

Each layer index records the contiguous range of changes it has absorbed.

- The first view of a layer sets the range to that view's change.
- A view beyond the range extends it. For each new change, the index takes the
  publication's lists of touched slots and created instances and appends touch
  marks to the affected entries. It reads no slot values.
- For each created instance it reads that instance's row from the
  publication's storage to learn its concept, because the created list holds
  identities only (`database.h:84`, `unit_metadata.h:76`). The concept-members
  entry for that concept receives a touch mark.
- Touch marks are recorded for every touched entry, read or not. An entry that
  is first read later must still select the correct segment.
- A view below the range reads storage directly and selects no derived set.

### Restarting a layer

A restart drops the layer's entries and marks, sets the range to the requested
change, and increments the layer's **restart generation**. It happens when:

1. a change's history cannot be obtained;
2. a publication is recognised as having incomplete change lists (see
   Exactness);
3. a unit's history is replaced from storage by a non-incremental re-hydration
   (`database.h:228-320`);
4. the layer's touch marks exceed the memory budget;
5. the gap between the range and the requested change exceeds a stated size.

Any failure while absorbing, such as unreadable lists or a damaged created
row, restarts the layer. It is never raised to the reader.

**Lock order.** An index lock is never held while acquiring the database's
metadata mutex. Absorption releases the layer lock, obtains the history, and
retakes the lock; if the range moved meanwhile it starts again. A contended
metadata mutex is not "history cannot be obtained": the lookup waits without
holding an index lock, or the read takes the direct path for that call.

Re-hydration (case 3) runs with the metadata mutex held (`database.h:349`,
`399`), so it must not take a layer lock. It increments a lineage counter on
the unit instead, and the layer index compares that counter on its next lookup
and restarts itself.

## Schema state

A derived fact depends only on concept and property-definition instances.
Engine recognises those by exact concept identity (`schema.h:50`, `62`).

- Each absorbed change is classified once. It is **schema-touching** if it
  touched or created an instance whose concept is the built-in concept or the
  built-in property concept, or an instance whose concept cannot be resolved.
- A layer's **schema epoch** is defined only for a change *n* inside the
  absorbed range: its latest schema-touching change at or below *n*, or the
  start of the range if there is none.
- A view's **schema state** is the ordered tuple, over its layers, of handle,
  restart generation and epoch.

A view selects a derived set only if all of these hold:

- every one of its layers is inside that layer's absorbed range;
- it has no pending writes and no staged schema;
- it is not one of the views that never use the index.

Otherwise it computes derived facts directly.

A commit that changes only data leaves every schema state unchanged, so derived
facts survive it. A schema change gives the affected views a new state, and
older views inside the range keep theirs. A new handle is a new state.

## Exactness

The index returns what the direct path returns if two properties hold.

**Property 1: a layer's model rows at a (handle, change) do not change.** Slot,
instance and creation rows are the model rows. Child registration and close
publish new storage generations at an existing change number (ENG-35, ENG-82;
`database.h:279-283`), but they write only metadata and publication rows.

**Property 2: change lists are complete.** If a model row of a layer differs
between consecutive changes, the later change's touched or created list names
it.

Under these, a value read anywhere in a segment holds for the whole segment,
and there is no invalidation rule to get wrong.

Property 2 is not true of every publication, and must be established for each
publishing operation. Plan step 0.4 records the result. The operations are:
root creation and bootstrap, ordinary commits, merges to a parent, migrations,
child registration (overlay and copy-on-write), close, catch-up replay,
rebuild and recovery.

**Known exception: root bootstrap.** Root change 1 creates every built-in
instance and publishes empty lists, by requirement (the last sentence of
ENG-122; `database.h:3144-3152`, and the replay path at `4302-4305`). The
root's change-0 state is retained and can be viewed. The rule:

- a root layer's absorbed range never includes change 0;
- a root view at change 0 reads directly and selects no derived set.

**Recognising an incomplete publication.** Absorption pulls history; the
publishing operation may have run in another process and cannot tell this
process's index anything. So an incomplete publication must be recognisable
from the publication itself. Step 0.4 defines the rule for every operation it
finds incomplete. On recognising one, absorption restarts the layer. If step
0.4 finds an operation that cannot be recognised without a stored-format
change, the design has no answer for it and the question returns to the
owner.

**A derived lookup never fails where the direct path succeeds.** The direct
single-property lookup decodes only the named definition (`schema.h:419-430`),
so it succeeds when a sibling definition is damaged. Level 2 keeps a concept's
whole definition list. If computing that list fails, nothing is kept and the
call takes the direct single-definition path.

Only successful results are kept, and an absent slot, instance or name is a
successful result. Errors always come from the direct path. Session, guard and
migration-materialisation checks sit at the handle level, above the view
(`database.h:655-679`, `1384-1387`, `2337-2342`), so the index skips none of
them.

One error path does change: a value served from the index is not read from
storage again, so storage damage that appears after a value was first read is
not detected on later reads of it (ENG-14). This is the same position as the
storage study's decision D1, below.

## Ownership, concurrency and memory

- **Ownership.** The open database owns the layer indexes and derived sets and
  passes them into view construction. They are released when it closes. The
  probe used a process-wide registry keyed by database identity; the design
  does not.
- **Threads.** Which calls may be made on one database from several threads is
  an open Core decision (`gyldan-core/dev-docs/REQUIREMENTS.md:1213-1216`,
  engine `DESIGN.md:788`). The index is designed for concurrent readers so
  that it does not constrain that decision.
- **Locks.** Each layer index and each derived set has its own lock. Storage
  reads and derivations run outside the lock. The lock order is given under
  Restarting a layer.
- **Storing after an unlocked fetch.** A fetched value is kept only if the
  layer's restart generation is unchanged since the lookup and the reader's
  change is still inside the range. Otherwise it is returned to the caller and
  not kept. A derived fact is kept only if every layer generation in its
  schema state is unchanged. Without a restart this is safe as it stands:
  marks are appended only above the absorbed high, which is at or above any
  reader's change, so a late store never lands in a split segment.
- **Memory.** One budget per database covers values, touch marks and derived
  sets. Values are evicted least recently used first; evicting a value cannot
  make a result wrong. Touch marks grow with every slot written while the
  process runs, three marked entries per touched slot. When a layer's marks
  exceed their share, the layer restarts. Derived sets are evicted whole,
  least recently used first. The storage study proposes 64 MiB of caches per
  process (its decision D7); the default here is set in plan step 5.3.
- **Catching up.** Absorbing K changes reads K change lists on the reading
  thread. ENG-70 says the cost of reading the newest state does not grow with
  the number of changes. A gap above a stated size therefore restarts the
  layer.
- **Keys.** Lookups must not allocate. Whether key building is a significant
  share of the remaining time was seen in a profile that was not retained;
  plan step 5.2 measures it.
- **Control.** A switch, and counters for hits, fetches, absorbed changes,
  restarts and bypasses. The switch is off by default until the plan's step
  5.6, and until then it is for tests and benchmarks only. While off, the
  index absorbs nothing and holds nothing; switching it off drops every
  layer's entries. A process-wide override of the default exists so that an
  existing suite can be run with the index on without being edited.

## Assemblies and processes

The index sits in Engine, so it serves the Memory and Shared assemblies and
every binding.

- **A second process committing (Shared).** Its commits reach this process as
  new publications when the handle refreshes. Absorption reads their lists
  from stored metadata, as for local commits. This path was not tested.
- **Read-only opens** use the index in the same way.
- **Fork.** The index is process-private state with its own locks. It falls
  under the existing fork rules (REQUIREMENTS.md lines 204 and 928): a child
  process does not use the parent's index.

## Requirements to amend or reconcile

**Clauses that state or test ENG-48.** The owner accepted D1 on 26 November
2026 and the clauses in `gyldan-engine` are amended. Line numbers are those
after the amendment:

| Clause | Disposition |
|---|---|
| `REQUIREMENTS.md:272-283`, ENG-48, which said the engine "keeps no cache of values: keeping values that were read belongs to the layer above" | amended to permit a disposable, process-private read index over published state |
| `REQUIREMENTS.md:1094`, formerly "Keeping values that were read ... the layer above" | amended to match |
| `REQUIREMENTS.md:1050-1056`, the ENG-48 test by counting store requests | restated for the switch off, with the indexed expectation added |
| `DESIGN.md:234-237` and the validation row at `DESIGN.md:699` | amended to match |
| `schema.h:1-4`, formerly "these algorithms neither cache schema nor materialize default values" | reworded |
| workspace root `dev-docs/requirements-coverage.md:1665` | unchanged: the row quotes only the first line of ENG-48, which the amendment did not alter, and the file is an audit dated 19 November 2026 |

The workspace `MIGRATION_IMPLEMENTATION_PLAN.md:613` also cites ENG-48 and
should be read against the amendment.

**Other requirements the index bears on:**

| Requirement | Bearing |
|---|---|
| ENG-73 | Describes what the engine keeps privately per transaction. Amended with ENG-48 (`REQUIREMENTS.md:446-454`): what it keeps of published state may stay in the read index across transactions, and a transaction's own writes never enter it. Part of D1. |
| ENG-10 | Reading is "pure functions over one published state". Absorption makes a read consult other publications' change lists. The result is still a function of the one state; the wording should say so. |
| ENG-14 | "Checked as it is read." A served value is not re-read. See Exactness. |
| ENG-44 | Creation order. The concept-members entry keeps it. |
| ENG-70 | Read cost independent of the number of changes. See Catching up. |
| ENG-122 | Requires the bootstrap omission. Unchanged; the index works around it. |
| ENG-62, ENG-63 | Remain deferred. The concept-members entry is a listing memo, not a property index, and nothing of it is in a record. |

`DESIGN.md:139-142` already permits process-private schema caches derived from
ordinary instance and slot histories. Level 2 is such a cache.

### Decision D1

The owner decides whether Engine may hold the index.

**If ENG-48 is amended:** level 1 and level 2 are both in Engine. This is the
configuration measured at 1.09 to 1.35 s.

**If ENG-48 stands:** level 1 moves above Engine, into each assembly or
binding. That arrangement was not measured. The views Engine builds for
queries and captured reads would be outside it, and finding 4 shows what that
costs for the viewer reads. The tracked selection is not an argument either
way: its first evaluation did not improve with the index inside Engine.

**What amending accepts.** The storage study's section 5 sets conditions for
caches. The index departs from four of them:

| Study condition | The index | What protects it |
|---|---|---|
| Reuse within one view | Reuses across views | Property 1 and property 2 |
| Do not cache values (it lists ENG-48 values under what not to do) | Keeps values | Values come only from published storage at a published change |
| Never fill from unpublished state | Same rule | The views that never use the index; this is the single guard |
| Validity keyed by handle, change and storage generation | Keyed by handle and change | Generations at one change differ only in metadata rows (property 1) |

It also depends on the study's own decision D1: that out-of-band modification
of an already-validated published file is outside the error contract.

## Relation to the storage study

| Study item | Disposition |
|---|---|
| 1.6 Schema-definition cache | Superseded by level 2 if this design is accepted. Level 2 keys by schema epoch where 1.6 keys by each layer's handle, change and generation, and it keeps whole definition lists where 1.6 keeps separate entries. A damaged sibling still does not fail a single-property read (Exactness); whether to keep definitions singly is open question 6. |
| 1.9 Query candidate path | Kept. It is independent and still applies to each candidate test. |
| 1.11 Structural read memo | Kept. It speeds the storage fetch a miss still makes. |
| 3.7 Process-private equality index | Not included. Open question 2 decides whether it is needed. |
| D1 Out-of-band modification | Depended on. |
| D5 Equality index placement | Not decided here. |
| D6 Amend ENG-48 and ENG-73 through the review loop | Followed: plan step 1.1. |
| D7 Cache budget per process | The index's budget counts toward it. |

## Verification

- **Differential.** Every read with the index on and off, after each kind of
  transaction, with identical results required. The existing Engine and Shared
  suites run in both modes.
- **Targeted cases.** A root read first at change 0 and then at change 1, and
  the reverse; views below the range; a copy-on-write child whose parent's
  schema changed after its birth; schema changes; merges; migrations; a reader
  paused between fetch and store while its layer restarts; concurrent readers;
  a second process committing; read-only opens; fork.
- **Benchmarks.** An Engine-level benchmark in `gyldan-engine` on a synthetic
  database, then the storage study's high-volume reads. Re-measuring the
  viewer workload is a separate, later step, so the viewer figures above are
  not re-established by the Engine benchmark.
- **Where the cross-process cases run.** Engine's own tests run in one process
  on heap storage. A second process committing, read-only opens with a
  concurrent writer, and fork are simulated in Engine with a second database
  owner over the same storage where that is possible. Testing them in the
  Shared assembly needs a change outside this scope and its own go-ahead.

## Open questions

1. **Tracked selections.** Why the first evaluation does not improve. Profile
   before claiming anything for them.
2. **Equality queries at volume.** The probe lists a concept's members from
   the index and still tests each candidate. Whether a value index is needed
   is a question for a high-volume probe.
3. **Older versions.** Extend the absorbed range downward, or keep reading
   storage directly below it.
4. **Binding-level result cache.** With the Engine index in place it took the
   viewer workload from 1.09 s to 0.80 s on a repeat. Decide whether it is
   worth having.
5. **Memory budget.** The default, and whether it is counted in entries or
   bytes.
6. **Damaged definitions.** The outcome is decided under Exactness. What is
   open is the cost: whether level 2 should keep definitions singly, as study
   item 1.6 does, so that a concept with a damaged definition is still served
   from the index. Plan step 3.4 owns it.

## What was not tested

- Schema changes, merges, migrations and copy-on-write handles.
- A root view at change 0, and any view below a layer's absorbed range.
- Concurrent readers; the probe held its lock across each fetch.
- A second process committing; read-only opens with a concurrent writer; fork.
- Memory use, eviction and restarts.
- Derived facts without the layer index; derived facts and concept members
  separately.
- Result comparison for the Concepts watch and the tracked selection. The
  tracked advance after a rename ran with the index on only as a repeated
  rename that changed nothing.
- Data sets larger than the viewer catalog.
