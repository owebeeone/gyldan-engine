# READ_INDEX — CONSISTENCY-AXIS REVIEW

**Review object:** two uncommitted draft documents in `gyldan-engine/dev-docs/`, dated 26 November 2026, status draft (no implementation exists):
- `READ_INDEX_DESIGN.md`, sha256 `74b180456a416b048bda45b93ea30efd8a15bc8487e68eeb9cdd0339d1e551ea` (267 lines)
- `READ_INDEX_IMPLEMENTATION_PLAN.md`, sha256 `f4b1beaba5816e64ec850fbbb4614a848b71d4dd406e51ddfac67354e90b319d` (142 lines)

**Baseline:** workspace root HEAD `f73f0531f92e085e5653386cdc2402b9b80227b6`; gyldan-engine HEAD `5fe303c84f01839328d90dc72ebe8705488189ae`. Both HEADs and both hashes were verified at the start and again at the end of the review and did not move. `git -C gyldan-engine status --short` shows only the two documents as untracked. Sources were read in place with `sed -n`, `rg -uu`, `cat`, `wc`, `ls`, `shasum` and `git rev-parse/status/log`. Nothing was written, built or run.
**Date:** 26 November 2026
**Axis:** Consistency: the documents against their controlling requirements, the engine sources they describe, the probe evidence they cite, and each other. Independent, adversarial, read-only. The other axis runs in parallel; nothing here relies on it. Filed verbatim by the lane owner.

**Verdict: NO-GO** — 0 P0, 0 P1, 4 P2, 5 P3. Every blocking finding has a bounded text remedy. I pre-commit to GO on a revision that resolves P2-1, P2-2, P2-3 and P2-4 as specified.

---

## 0. Evidence base

Controlling documents read:
- `gyldan-engine/dev-docs/REQUIREMENTS.md` lines 50-98, 120-300, 300-345, 376-462, 475-512, 556-600, 628-645, 712-750, 1015-1045, 1078-1140.
- `gyldan-engine/dev-docs/DESIGN.md` lines 125-150, 262-282, 322-336, 486-496, 780-790, plus a grep for cache, index, thread and fork.
- `dev-docs/STORAGE_EFFICIENCY_STUDY.md` lines 1-24, 214-226, 336-352, 386-442, 705-716, 757-770.
- `AGENTS.md` (release policy) and `gyldan-core/dev-docs/REQUIREMENTS.md` lines 1211-1218.
- `dev-docs/MIGRATION_IMPLEMENTATION_PLAN.md` lines 600-616.

Engine sources read:
- `include/gyldan/engine/model_view.h`, all 507 lines.
- `schema.h` lines 1-480.
- `database.h` lines 70-330, 1185-1212, 2425-2445, 3108-3206, 3655-3700, 4225-4312, 4455-4466.
- `database_history.h` lines 165-180 and 325-370.
- Greps over `unit_metadata.h`, `model_layout.h`, `migration_read.h`, `migration_merge.h` and `transaction.h`.

Probe evidence read, under `/private/tmp/claude-501/-Volumes-projects-limbo-gyldan-wz/c73b7cf3-e263-44b0-a815-97e20a9f7a9e/scratchpad/`:
- Results: `engine_probe.out`, `engine_probe2.out`, `loop.out`, `run2.txt`, `prof.txt` (head and the `core_call` lines).
- Runners: `engine_probe.py`, `loop_suite.py`, `native_probe_run.py`, `schema_version.py`, `micro.py`.
- Probe sources: `native-probe/engine-include/gyldan/engine/read_index_probe.h`, `read_index_derived.h`, the patched `model_view.h` (lines 78-90, 175-668), the patched `database.h` (lines 120-135, 1375-1445, 2880-2905), `native-probe/native/read_index_probe.h` (lines 1-60) and `native-probe/native/core_provider.h` (lines 1064-1093).
- File modification times were taken from `ls -la`.

Not verifiable from retained files:
- The per-call table (8.8, 18.7 and 9.1 ms).
- "97 to 99%".
- The "Result cache in the Python binding only" row.
- "schema-only cache gave 2.8 times".
- "about a quarter of the remaining Engine time".
- "about 30 tasks".

No retained output file contains these figures. `sample.txt` and `sample2.txt` (336 MB and 72 MB) were not read.

## Problem, requirement provenance, and scope

**Requested outcome and authority.** The operator asked why viewer reads take seconds and whether indexes help (item 1). He proposed a process-memory index across all transactions that is extended, not rebuilt (item 2), and built on demand (item 3). He rejected a binding-level result cache as short-sighted (item 4). He fixed the first probe to the same queries (item 5) and authorised "the design and plan" (item 6). The two documents are the authorised deliverable. No implementation is authorised by item 6.

**Observed problem.** It is concrete and measured. `engine_probe2.out` shows the 24-read workload at 43.6 to 50.6 s unmodified. `run2.txt` shows single reads of 0.3 to 8 s.

**Remedy fits the problem.** `engine_probe2.out` shows the same workload at 1.09 to 1.35 s with replies compared equal (`same=True`) on all sixteen section A and B rows. The whether-to-build decision is deferred to the operator and is not contested here.

**Alternatives.** The binding-level cache was measured and rejected by the operator. The storage study's item 1.6 (schema-definition cache) overlaps level 2 and is not discussed in the design (P3-2).

**Prerequisites and dependencies.** The design introduces no new library or infrastructure. The one prerequisite it names, amending ENG-48, is correctly traced to the requirement and left to the operator. ENG-48 is quoted verbatim (REQUIREMENTS.md:275-276).

**Component authorisation.** The design and the plan disagree about `gyldan-shared-py`. Plan step 0.1 cannot be done inside the components the plan allows to change (P2-4). The plan says "Phase 0 does not depend on D1" but does not say that no phase is authorised by the plan itself. The operator's standing rule is that a plan does not authorise work and that measurement happens only on his word. Phase 0 includes a profiling investigation (0.3) and checked-in code (0.1, 0.2). The correction is included under P2-4.

**Evidence gaps.** Three items block:
- The engine property the exactness argument rests on is contradicted by source (P2-1).
- Several evidence figures are attached to configurations that did not produce them (P2-3).
- The benchmark that phases 0, 2 and 3 are measured against has no home inside the stated scope (P2-4).

## 1. Findings

### [P2-1] Exactness property 2 is false for the root bootstrap change, and the stated fallback has no mechanism and no plan step

**Location.**
- Design "Exactness" (lines 184-200), "Absorbing transactions" (lines 149-164).
- Plan steps 0.4, 2.1, 5.4.

**Violated invariant.** The design states exactness "given two Engine properties", the second being: "If an entry of a layer differs between consecutive changes, the later change's touched or created list names it."

**Source evidence.** The engine deliberately publishes root change 1 (the bootstrap that creates the built-in concepts) with empty lists:
- Live path, `database.h:3144-3152`: the `Publication` is built with empty `creations` and `touched`, with the comment "its touch metadata is omitted from history projections (ENG-122)".
- Replay path, `database.h:4302-4305`: `publication->creations.clear(); publication->touched.clear(); // ENG-122 bootstrap omission.`
- The omission is required by REQUIREMENTS.md:740-741 (the last sentence of ENG-122).
- The root's change-0 state is retained (`database_history.h:172-173`, "initial zero is retained").

The design's list of publishing operations (ordinary commits, merges, migrations, copy-on-write creation, rebuild, recovery) omits root creation and bootstrap. It also omits the unnumbered lifecycle publications of ENG-35 and ENG-82.

**State sequence.**
1. A root layer index starts at change 0. This happens for any view that reads the root layer before bootstrap publishes, or a view fixed at the retained change 0.
2. Reads record "absent in this layer" for the built-in concept and property instances.
3. A view at change 1 or later extends the range.
4. Absorption obtains change 1's history successfully, with empty lists, and appends no touch marks.
5. The absent entries now hold for the whole segment from 0 upward, so the built-ins read as absent at every later change.

**Second half of the root cause.** The remedy the design gives is "Where an operation cannot guarantee it, that operation restarts the affected layer's index." That cannot be carried out as designed:
- Absorption is a pull by a reading view from publication history.
- It restarts only when "a change's history cannot be obtained".
- A publication with incomplete lists has obtainable history.
- The publishing operation may have run in another process, which has no access to this process's index.

The plan has no step that implements any restart for incomplete lists. Step 0.4 only records findings, step 2.1 restarts only "when history is unavailable", and step 5.4 only tests.

**Impact.** Followed as written, the index returns wrong results after bootstrap in the cases above. Any other operation that step 0.4 finds incomplete has no path to a correct implementation.

**Required correction.**
1. State property 2 as something to be established. List bootstrap as a known exception, with the cited lines.
2. Specify how absorption recognises, from the publication itself, a change whose lists are incomplete. Examples: root change 1; a publication kind or marker. Specify what it then does (restart the layer at that change).
3. Make step 2.1 depend on step 0.4, and add the recognition rule to step 2.1 or a new step.
4. Extend the operation list with root creation/bootstrap, child creation and close.

**Closure test.**
- The revised design names the bootstrap exception and a reader-side detection rule.
- The plan has a step implementing it, ordered before any step that serves reads.
- A differential case "index started at root change 0, then read at change 1" is listed.

### [P2-2] Schema epoch is defined for views below a layer's absorbed range, so they share derived facts with views they may not match

**Location.**
- Design "Schema state" (lines 166-182), "Absorbing transactions" line 161.
- Plan step 3.2.

**Violated invariant.** "One set per schema state, shared by every view in that state" requires that two views in one state have identical schema.

**Reproduction.**
1. A layer's range is [5, 9]. An unabsorbed schema-touching change exists at 4.
2. By the definition ("its latest schema-touching change at or below *n*, or the start of the absorbed range"), a view at change 3 has epoch 5.
3. That is the same epoch as a view at change 5 with no later schema change.
4. Both select one derived set.
5. Whichever computes first serves ancestry, definitions and name lookups to the other, across the schema change at 4.

The design exempts only "a view with pending writes or a staged schema". Line 161 ("A view below the range reads storage directly") is written about level 1. Plan step 3.2 repeats only the pending and staged exemptions.

The probe did not behave this way. It returned no derived set when any layer was outside its range (patched `model_view.h`, `derived()`, counter `derived_unavailable`). It also put a restart generation into the state key.

**Impact.** Wrong schema facts for older-version reads, or for current reads after an older view has populated the set.

**Required correction.**
- State that a view with any layer outside that layer's absorbed range, or naming an unpublished change, selects no derived set.
- Add the same to step 3.2.
- State whether a layer restart changes the state key.

**Closure test.** The design text defines the epoch only for *n* inside the range. Steps 3.2 and 3.6 include an older-version-below-range case.

### [P2-3] The Evidence section attaches figures to configurations that did not produce them and claims comparisons that were not made

**Location.**
- Design "Evidence" (lines 41-99).
- Plan phase 2 and phase 3 "Expected" lines.

**Violated invariant.** The design says "Every read was run with the index on and off in one process, and the results were identical in every phase", and each table row is labelled as a configuration of the 24-read workload.

**Checked against the retained files.**

a. **"Layer index plus derived facts" (1.25 / 1.09 / 1.19 to 1.35 s)** matches `engine_probe2.out`. That mode (`engine_index` = 2) also switched on the concept-members memo. The patched `model_view.h` `exact_instances` gates the memo on `enabled >= 2`, the same gate as `derived()`. The plan presents "about 4 s to about 1.2 s" as the expected result of phase 3 alone and schedules concept members separately as phase 4. Phase 3 alone was not measured.

b. **"Layer index on every Engine view" (4.6 / 4.2 s)** is in neither `engine_probe.out` nor `engine_probe2.out`.
- The only retained source is `loop.out`: `first 4.56`, `passes 6 each 4.348`. The repeat figure is 4.35 s, not 4.2 s.
- `loop_suite.py` opens the catalog read-only, runs one mode and compares nothing. The "on and off, identical" statement does not cover this row.

c. **"A commit caused 30 to 215 new storage fetches and at most two derived recomputations."**
- The five commit rows in `engine_probe2.out` show 29 to 215 fetches and 0 to 2 derived misses.
- The final row, labelled "repeat", follows a `handle.create` commit (`engine_probe.py`, the line before the last `check("repeat", extra)`). It shows `fetch=411` and `derived=74767/75`.
- So one of the six measured commits caused 75 derived recomputations. The stated bound omits it.

d. **"A schema-only cache gave 2.8 times"** is used to argue "Both levels are needed".
- Engine level 2 was never run alone. The engine modes are 0, 1 (layer index) and 2 (layer index, derived facts and concept memo).
- The only schema-only mode in the probe is the binding-level descriptor cache (`native_probe_run.py`, `LEVELS = {"off": 0, "schema": 1, "all": 2}`; `native/read_index_probe.h:4`, "schema: descriptor graphs per concept only").
- No retained output holds the 2.8 figure.

e. **"Result cache in the Python binding only" (9.5 / 0.8 / 1.0 to 2.3 s).** `engine_probe.py` never runs a binding-only mode. The only retained runner that can, `native_probe_run.py`, uses 21 reads (seven per handle), not the 24 the table is headed with. No output is retained.

f. **"Results were identical in every phase."**
- Sections A and B are compared (`same=True` on all 16 rows).
- Section C (tracked selections and the Concepts watch) has no comparison in the script.
- Its printed outputs differ between modes: `records=12` against `records=13`, and "advance after a task rename" `updated=1` against `updated=0`.
- The difference is very probably a script artefact. The second pass assigns the same title again, and both probes show 0.0 ms. It is unexamined, and it means the indexed rename-advance was never exercised.

g. **"Native calls are 97 to 99% of each read."** The retained profile (`prof.txt`) shows `core_call` at 0.191 of 0.253 s and 3.815 of 4.630 s, which is 75% and 82% under cProfile. The per-call table has no retained source.

h. **"Left the query path unindexed and capped the gain at 5 times."** `engine_probe.out` section B shows live-handle queries at 28 to 30 times in that same configuration. What was unindexed was the set of views not produced by a handle (`unindexed_views: 9668654`).

**Impact.**
- Plan milestones carry acceptance figures the probe does not support for those phases.
- Finding 1 rests one of its two legs on a different mechanism.
- Finding 2 states a bound that the probe's own output breaks.
- The exactness evidence is overstated for the two paths (watch and tracked selection) that the ENG-48 alternative is argued on.

**Required correction.**
- Reconcile each row and finding with a named result file and mode.
- Relabel the 1.2 s row as including the concept memo. Either give phase 3 no figure or state that it is phases 3 and 4 combined.
- Correct 4.2 to the retained figure, or cite the run.
- Report the `handle.create` row and explain the 75 recomputations.
- State that level 2 alone was not measured, and where 2.8 times came from.
- State the read count for the binding-only row.
- Restrict "identical" to sections A and B, and list section C as uncompared.
- Give the source for 97 to 99% and the per-call table, or remove them.

**Closure test.** Every figure in the Evidence section and in the plan's "Expected" lines can be found in a cited file under a cited mode. "What was not tested" lists level 2 alone, phase 3 alone, and result comparison for section C.

### [P2-4] The scope statements do not cover what the steps need, and the two documents disagree on what may be changed

**Location.**
- Design "Scope" (lines 27-39).
- Plan "Scope" (lines 9-20) and steps 0.1, 1.3, 5.5.

**Violated invariant.** The operator's rule is to state deliverables, changeable repositories and reference-only dependencies, with out-of-boundary changes needing separate authorisation.

**Evidence.**

a. **The two documents disagree.** The design lists `gyldan-shared-py` as reference only. The plan lists it as "may be changed" for step 1.3.

b. **Step 0.1 cannot be done inside the stated scope.** It is to "Check in the viewer-workload benchmark: the 24 reads, the live-handle queries and the Concepts watch", so that "the probe's results are reproducible from the repository". The workload, per `engine_probe.py`:
- is Python;
- drives `glade_api.Worker` and `glade_concept_watch.ConceptProjection` from `gyld-gyldan-db` (reference only, in another workspace);
- goes through the Python binding;
- reads a live project catalog under the user's `~/Library/Application Support/Gyld on Gyldan UI/Projects/…`.

`gyldan-engine` is a C++ header library with C++ tests only (`ls gyldan-engine`, `ls gyldan-engine/tests`). It has nowhere for this benchmark to run from. The plan does not say which repository receives the benchmark or where its fixture data comes from.

c. **Later milestones depend on it.** Phases 2 and 3 are measured "on the viewer workload", and the design's Benchmarks line names the same workload.

**Impact.** Phase 0's milestone and the acceptance figures of phases 2 and 3 cannot be met without changing components the plan declares reference-only, or without committing a user's project data. That is an unstated scope expansion.

**Required correction.**
- Make the two scope sections agree.
- For step 0.1, name the repository and path. State the fixture source: a synthetic catalog, or a named, authorised copy. Then either add the needed repositories to "may be changed" with the reason, or redefine the benchmark as an Engine-level workload and say that the viewer figures are reproduced outside this plan.
- Add one sentence that the plan authorises no phase by itself, Phase 0 included.

**Closure test.** One scope list appears in both documents. Every step's files fall inside it. Step 0.1 names its location and fixture.

### [P3-1] The list of requirements to amend is not exact, and decision D1 is presented incompletely

**Location.** Design "Requirements to amend" (lines 222-235). Plan "D1" and step 1.1.

**Clauses that restate or test ENG-48 and are not listed.**
- REQUIREMENTS.md:1083-1084: "Keeping values that were read, and making objects from them (ENG-48): the layer above".
- REQUIREMENTS.md:1040-1045: the ENG-48 test by counting store requests.
- `DESIGN.md:234` and the validation row at `DESIGN.md:696`.
- The `schema.h:1-2` comment: "these algorithms neither cache schema nor materialize default values". The storage study lists this under item 1.6.
- `dev-docs/requirements-coverage.md:1665`.

**Requirements the index bears on that are not discussed.**
- ENG-10: reading as "pure functions over one published state". Absorption makes a read consult other publications' history.
- ENG-14: "checked as it is read". A value served from the index is not re-read.
- ENG-70: read cost independent of the number of changes. A read after K unabsorbed changes absorbs K change lists.
- ENG-44: the concept-members entry must keep each layer's creation order. The design's table does not say so.
- ENG-122 and ENG-80: see P2-1.

**D1 presentation.**
- The plan's D1 names ENG-48 only, while step 1.1 also amends ENG-73.
- The design states the cost of declining as "tracked selections, watches and other bindings do not benefit". Its own table shows the tracked selection's first evaluation not benefiting from the Engine index either (163 against 159 ms).
- The alternative it names (level 1 above Engine, level 2 inside) was not measured.

**Checked and found accurate.**
- The ENG-48 quotation is verbatim.
- The ENG-73 and ENG-62/63 characterisations are accurate.
- `DESIGN.md:139-142` reads "Process-private schema caches derive their stamps from ordinary instance/slot histories and the captured ancestor vector. They are disposable optimizations", which supports the design's reading.

**Consequence.** After step 1.1 the requirements would contradict themselves, and the owner would decide D1 on an inaccurate statement of the alternative.

**Correction.** List every clause above with the proposed disposition. Make D1 cover ENG-73. State the alternative's measured and unmeasured figures.

**Closure test.** `rg "ENG-48"` over the workspace returns no clause absent from the list.

### [P3-2] The storage study's overlapping items and decisions are superseded or duplicated without being cited

**Location.** The design as a whole. It cites the study once, for the 29-lookup figure, which is accurate (study line 220, "about 29 lookups per read for a 2-property concept").

**Evidence.**
- **Item 1.6** (study lines 336-352) specifies a schema-definition cache with a different key (each layer's handle, change and generation), separate entries so "a damaged sibling definition does not fail a single-property read", and a bypass flag on `PendingDelta`. Level 2 replaces this with a schema-epoch key and does not say so.
- **Item 3.7 and decision D5** (lines 705-716, 765) cover a process-private equality index and its ENG-48 against ENG-62/63 ruling. Open question 2 and the concept-members entry overlap these.
- **Decision D1** (line 761) is the owner's pending confirmation that out-of-band modification of published bytes is outside the error contract. Exactness property 1 and the sentence "error kinds and their order are unchanged" depend on it. A read served from the index raises no storage error where the direct path would.
- **Decision D6** (line 766) covers amending ENG-48/73 through the review loop. This is consistent with step 1.1 but not cited.
- **Decision D7** (line 767) proposes "caches ≤ 64 MiB per process". The design proposes "a bound per database" and leaves the unit open.

**Consequence.** Two documents in force give different designs for the same cache and different budget scopes. One exactness premise is an undecided owner decision.

**Correction.** Add a short "Relation to the storage study" section stating, for items 1.6, 1.9, 1.11 and 3.7 and decisions D1, D5, D6 and D7, whether each is superseded, kept or depended on.

**Closure test.** Each of those eight identifiers appears in the design with a disposition.

### [P3-3] The Structure and Exactness text departs from the sources in several places

**Location.** Design lines 15-17, 105-147, 163-164, 170-173, 189-190, 211.

a. **"Created instances carry their concept."** They do not. `Publication::creations` and `UnitHistoryMetadata::creations` are `std::vector<core::Uuid>` (`database.h:84`, `unit_metadata.h:76`). The probe read each created instance's row from storage to get its concept (patched `database.h:1413-1419`). This also contradicts "It reads no values" for absorption. The alternative, storing the concept, would contradict "Nothing stored changes".

b. **"The storage for a given (handle, change) never changes."** Literally false. Unnumbered lifecycle publications (ENG-35, ENG-82) produce new storage generations at the same change number (`database.h:279-283` `first_at_change`, `database.h:4229-4233`). The property the index needs is about model rows.

c. **"Pending writes are consulted first, exactly as now."** Not true of the per-concept listing, where pending creations follow the committed layers (`model_view.h:454-460`, ENG-44).

d. **Key-listing value "the layer's own keyed entries."** The per-layer listing must carry tombstones and the unkeyed entry. `keys()` uses them to mask ancestors (`model_view.h:343-350`), and `has_slots` counts them. The slot row says "tombstone" explicitly and the key-listing row does not.

e. **Purpose: "It is never rebuilt and nothing in it is invalidated."** The body defines layer restarts, eviction and a "restarts" counter.

f. **"Engine handles are read from several threads."** Stated as fact. Which calls may be made from several threads is an open core decision (`gyldan-core/dev-docs/REQUIREMENTS.md:1213-1216`, engine `DESIGN.md:785`).

g. **"Or a concept derived from either."** The engine's test for a concept or property definition is exact identity (`schema.h:50`, `schema.h:62`, `schema.h:142`). Widening it is safe. The design presents it as a gap in the probe. It makes classification depend on ancestry, a level-2 fact, which plan step 3.1 needs before step 3.3 exists.

**Consequence.** An implementer following (a), (c) or (d) literally builds something the differential tests must then catch. Items (b), (e), (f) and (g) misdescribe the engine to the owner.

**Correction.** Reword each against the cited lines.

**Closure test.** Each statement is true of the cited source line.

### [P3-4] "A bound per database" does not bound what the design keeps

**Location.** Design "Ownership, concurrency and memory" (lines 214-216), "Absorbing transactions" (lines 157-158).

**Evidence.**
- Touch marks are recorded "for every touched entry, read or not" and are never evicted.
- The probe adds three marked entries per touched slot (slot, key listing, instance), each a keyed map entry (`read_index_probe.h`, `reach`).
- Derived sets (one per schema state, one state per handle stack and epoch) have no eviction rule.
- The last probe row shows a new handle producing a full new derived set (75 computations).

**Consequence.** In the long-lived server process the design targets, memory grows with every write ever absorbed and with every handle and schema change. It sits outside the stated bound and outside the budget in study decision D7.

**Correction.** State what the bound covers. Give the growth of marks and derived sets, and the rule when they exceed the budget, for example restarting the layer.

**Closure test.** The memory paragraph accounts for values, marks and derived sets.

### [P3-5] Plan ordering, the dependency diagram and two milestones do not match the step contents

**Location.** Plan phases 1, 2, 5, 6 and "Dependencies".

a. **Diagram, phase 2 inputs.** The diagram feeds phase 2 only from "D1 → 1.1". Steps 2.1 to 2.4 need 1.2 (owner) and 1.4 (versioned entry).

b. **Diagram, phase 0.** Phase 0 has no arrows. Steps 2.5, 3.6, 4.3 and 5.4 need 0.2, step 5.4 names 0.4, and step 6.1 names 0.3.

c. **Diagram against text for 5.4 and 5.5.** The diagram puts them after phase 3 and after phase 5. The text says step 5.4 "can start as soon as phase 3 lands". Neither ties step 5.5 (existing suites with the index on) to phase 4, so the concept-members memo is never run under the existing suites.

d. **Step 1.3 marked parallel with 1.2.** The design makes the switch and counters per database, on the owner that step 1.2 creates.

e. **"Decision needed before phase 1."** The diagram makes only step 1.1 depend on D1.

f. **Phases 2 to 4 serve reads before the protecting steps.** Locks (5.1), the memory bound (5.3), the merge, migration, copy-on-write and second-process tests (5.4) and the existing suites (5.5) all come later. The plan never says the index is off by default until phase 5. As milestones "that can ship by itself" they are shippable only under that unstated condition.

g. **Phase 6 milestone.** It says "each open question in the design has a recorded answer", but open question 5 (memory bound default and unit) has no step. Step 6.1 ("act on the profile") is not one bounded goal.

h. **Step 2.4** indexes `has_slots` and `has_own_slots`, which the design's "How a view uses the index" does not list and the probe left unindexed.

**Consequence.** Agents picking up steps by the diagram start phase 2 without its inputs. A phase-2 build enabled in a multi-threaded reader has a data race.

**Correction.**
- Redraw the diagram from the step inputs.
- State the default (off) for phases 2 to 4, or move basic locking into phase 1.
- Add an open-question-5 step.
- Bound step 6.1.
- Reconcile step 2.4 with the design.

**Closure test.** Every step's stated inputs appear as edges, and each phase states the index's default state.

## 2. Invariant analysis

Attacks that failed:
- **ENG-48 quotation.** Verbatim at REQUIREMENTS.md:275-276.
- **ENG-73, ENG-62/63 and the `DESIGN.md:139-142` characterisations.** Accurate. Level 2's key (handle and epoch per layer) respects `DESIGN.md:273-276`, "a local change number alone cannot prove that an overlay's inherited schema is unchanged".
- **"A derived fact depends only on concept and property-definition instances."** Holds. `schema.h` ancestry, `own_refs` and `definition` read only instances whose concept is exactly the built-in concept or property concept. Validators are strings on the definition instance.
- **Segment selection against eviction.** Consistent. Marks are kept for every touched entry, so an entry first read later selects the right segment. The probe's `Versioned::segment` implements this.
- **"Errors come from the direct path" against cached absences.** Consistent. An absent slot, instance or name is a successful result. The probe's `derived_fact` keeps nothing when the computation throws.
- **View shape.** A view is a nearest-first stack of layers with pending consulted first for `resolve_slot`, `instance_origin` and `keys` (`model_view.h:290-355`). The exception for the listing is P3-3(c).
- **Prospective publication.** `model_view.h:248-266` renames the front layer's change while keeping the earlier storage, so excluding such views is necessary and correctly stated. The probe also propagated the exclusion through `committed()`.
- **Schema classification done once per change.** Sound for the engine's exact test. An instance touched in a layer is resolvable from any view containing that layer at or after the change, and its concept is fixed. Unresolvable is treated as schema-touching, which is the safe direction.
- **Commit failure and change-number reuse (ENG-30 to ENG-34).** A change is published only after it is durable, so a reused number was never visible to a committed view.
- **Migration-effective reads.** They go through `resolve_slot` (`migration_read.h:256`, `migration_merge.h`), so they sit above the layer index.
- **Probe figures.** The unmodified, handle-views-only and layer-plus-derived rows, the live-query, Concepts-watch and tracked-selection rows, "no index was ever cleared" (`resets=0`) and the 1.1 s to 0.8 s binding figure all match `engine_probe.out` and `engine_probe2.out`.
- **Naming, placement and target.** Both filenames follow the `*_DESIGN.md` and `*_IMPLEMENTATION_PLAN.md` convention in use (`ENGINE_MEMORY_IMPLEMENTATION_PLAN.md`, root `LENS_QUERY_DESIGN.md`). Both state "Target: `main`, alpha". No stored format changes, so the compatibility policy is correctly said not to be engaged.

Attacks that succeeded are the nine findings above.

## 3. Risks and next action

Residual risks below the finding bar:
- **Derived views of a prospective view.** Step 1.2 says to pass the owner "into every place a view is constructed", with prospective views excepted. `committed()` (`model_view.h:230-232`) builds a fresh view from the same layers. An implementer must also exempt views derived from a prospective one, as the probe did. One clause in step 1.2 would close it.
- **Restart under lock contention.** The probe's history callback returned "unavailable" whenever the database metadata mutex could not be taken at once (patched `database.h`, `try_to_lock`), which restarts the layer. Under concurrent load that could restart often. Concurrency is listed as untested.
- **Fork.** A process-private index with its own locks falls under the existing fork rules (REQUIREMENTS.md:204, 928). The design does not mention them.
- **"Microseconds" in the Purpose.** It has no measurement at the engine read level and no acceptance figure in Verification or the plan.

Next action: revise both documents for P2-1 to P2-4 (the P3 items can ride in the same revision), re-pin the hashes, and resubmit for a second consistency pass.
