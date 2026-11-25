# READ_INDEX — SAFETY-AXIS REVIEW

**Review object:** two uncommitted draft documents in `gyldan-engine/dev-docs/`, status draft, dated 26 November 2026:
- `READ_INDEX_DESIGN.md`, sha256 `74b180456a416b048bda45b93ea30efd8a15bc8487e68eeb9cdd0339d1e551ea`
- `READ_INDEX_IMPLEMENTATION_PLAN.md`, sha256 `f4b1beaba5816e64ec850fbbb4614a848b71d4dd406e51ddfac67354e90b319d`

**Baseline:** workspace root `/Volumes/projects/limbo/gyldan-wz` HEAD `f73f0531f92e085e5653386cdc2402b9b80227b6`; `gyldan-engine` HEAD `5fe303c84f01839328d90dc72ebe8705488189ae`. Hashes and HEADs were verified at the start and again at the end of the review and did not move. Sources were read in place with read-only commands; nothing was built, run or written.

**Date:** 26 November 2026

**Axis:** Safety: what the text permits to go wrong (wrong reads, stale writes, stuck states, unsafe increments). Independent, adversarial, read-only. The other axis runs in parallel; nothing here relies on it. Filed verbatim by the lane owner.

**Verdict: NO-GO** — 0 P0, 0 P1, 4 P2, 3 P3. Every blocking finding has a bounded fix in the text. I pre-commit to GO on a revision that resolves P2-1, P2-2, P2-3 and P2-4 as specified.

---

## 0. Evidence base

All paths are under `/Volumes/projects/limbo/gyldan-wz/` unless absolute.

Documents read in full:
- `gyldan-engine/dev-docs/READ_INDEX_DESIGN.md` (267 lines)
- `gyldan-engine/dev-docs/READ_INDEX_IMPLEMENTATION_PLAN.md` (142 lines)

Controlling documents read:
- `gyldan-engine/dev-docs/REQUIREMENTS.md` lines 135-215 (ENG-30 to ENG-39), 235-300 (ENG-44 to ENG-48, ENG-130 to ENG-132), 330-345 (ENG-53), 420-470 (ENG-70 to ENG-77), 625-645 (ENG-106), 712-740 (ENG-120 to ENG-122), 1078-1090.
- `gyldan-engine/dev-docs/DESIGN.md` lines 134-146, 265-280, 320-336, and a grep for cache wording.
- `dev-docs/STORAGE_EFFICIENCY_STUDY.md` section 5 and section 6 (lines 718-770).
- `AGENTS.md` (alpha compatibility policy, release targets).

Engine sources read (`gyldan-engine/include/gyldan/engine/`):
- `model_view.h` in full (507 lines).
- `model_layout.h` in full (540 lines).
- `schema.h` in full (605 lines).
- `database.h` lines 70-490, 560-800, 1000-1280, 1376-1392, 1915-1937, 1960-2110, 2318-2345, 2380-2560, 2691-2720, 2815-2875, 2900-2935, 3040-3100, 3100-3470, 3560-3760, 3840-3852, 3920-4012, 4225-4240, 4270-4375, 4470-4575.
- `transaction.h` lines 20-60, 100-130, 180-300, 370-440, 620-715.
- `merge.h` lines 150-230.
- `database_history.h` lines 160-166, 225-256.
- `unit_metadata.h` lines 90-160, plus a grep of history-metadata readers and writers.
- `storage.h` by grep only (`generation`, `previous`, `commit(Hook &&before_publication)` at line 520).

Searches:
- Every storage write path: `rg -uu "Layout::(write|create|write_store)\(|::apply\(|writer->commit"` over `gyldan-engine` and `gyldan-shared`. Model rows are written at four sites only: `database.h:1211` (commit), `3157` (bootstrap), `3707-3713` (merge), `4331` (replay).
- Every view construction that alters a change number: `prospective_publication` call sites at `database.h:2830`, `3652`, `3849`; direct `Layer{...}` constructions at `141`, `178`, `196`, `214`, `2010`, `2086`; `database_history.h:242-250`.

Probe material read (to see what was and was not exercised), under `/private/tmp/claude-501/-Volumes-projects-limbo-gyldan-wz/c73b7cf3-e263-44b0-a815-97e20a9f7a9e/scratchpad/`:
- `native-probe/engine-include/gyldan/engine/read_index_probe.h` and `read_index_derived.h` in full.
- `diff` of the probe's `model_view.h`, `database.h` and `schema.h` against the engine's.
- `engine_probe2.out` in full; `engine_probe.py` by grep (sections B and C).

Not examined: `migration*.h` beyond the call sites above, `gyldan-shared` provider recovery internals, `gyldan-memory`. Conclusions that would need them are listed as risks in section 3, not findings.

## Problem, requirement provenance, and scope

**Requested outcome and authority.** The operator asked why viewer reads take seconds on an in-memory database (instruction 1) and proposed an in-process index across all transactions, built on demand and extended by new transactions (instructions 2 and 3). The operator rejected a binding-level cache as short-sighted (4), fixed the first measurements to the same queries (5), and said "proceed with the design and plan based on the deep cache probe design" (6). The two documents are that design and plan. Whether to build the index, that it is process-private, on-demand and extended by transactions are operator decisions and are not reviewed here.

**Observed problem.** The design's evidence section cites 8.8 to 18.7 ms per native call and 44 s for 24 reads. `engine_probe2.out` section A supports the table (off 44463 ms, engine 1247 ms, `same=True` on every row). The remedy addresses the observed problem.

**Prerequisites and scope changes.**
- Amending ENG-48 (D1) is a demonstrated necessity for level 1 inside Engine: REQUIREMENTS.md lines 272-276 say the engine "keeps no cache of values". The documents leave the decision to the operator, which is correct. Whether the operator is given what is needed to decide is finding P3-2.
- The plan names `gyldan-engine` as editable, `gyldan-shared-py` only for the switch and counters, and the rest as reference-only. That matches the standing scope rule.
- Follow-ups in phase 6 each need the operator's go-ahead, consistent with instruction 5.

**Alternatives.** The design measured a schema-only cache, a binding cache and a handle-only index before choosing two levels on every view. That is adequate for the scope decision.

**Evidence gaps (not blocking by themselves).**
- Step 0.1 checks in "the viewer-workload benchmark" but the workload, catalog and worker code live in the reference-only viewer workspace. The plan does not say which editable repository holds the benchmark or how it runs without changing a reference-only repository.
- The design's claim that results were identical "in every phase" is not supported for the tracked-selection phase (finding P3-3).

**Conclusion.** The remedy is authorized and addresses the problem. No unauthorized expansion was found. The blocking defects are safety defects in the rules as written (P2-1 to P2-4), not scope defects.

## 1. Findings

### [P2-1] The schema epoch is undefined for a layer read below its absorbed range, and the stated formula selects a later schema

**Location.** `READ_INDEX_DESIGN.md`, "Schema state" (lines 168-182) read with "Absorbing transactions" (line 161) and open question 3.

**Violated invariant.** A view's derived facts must describe that view's own schema (ENG-131: a view reads every layer at its own number). DESIGN.md lines 273-276 require cached schema to be reused "only on an exact matching identity, schema-view context and stamp".

**Root cause.** The design says a layer's epoch at change *n* is "its latest schema-touching change at or below *n*, or the start of the absorbed range". For *n* below the range start, that formula returns the range start. The only views excluded from derived facts are those "with pending writes or a staged schema". Nothing excludes a view that has a layer below its range. The probe did exclude it (`derived()` returns null when `reach` fails), but the design text does not carry that rule.

**Reachable sequence (ordinary use).**
1. The mounted parent handle is read first at its head, change 40. The parent's layer index range starts at 40.
2. A copy-on-write child made when the parent was at change 12 is read. Its view is `[child@n, parent@12]`, because `capture_unlocked` uses `unit->creation_base` for copy-on-write (`database.h:141-147`).
3. The parent layer at 12 is below the range. The formula gives epoch 40.
4. The child's view selects the derived-fact set keyed `(parent, 40)`. It is served ancestry and property definitions of the parent's schema at change 40, not 12.

The same state is reached by:
- `Handle::at(change)` for an older version (`database.h:2512-2525`);
- a retained fixed view after any restart moves a layer's range upward;
- a migration capture that builds a view from `unit->storage.latest()` ahead of the admitted history (`database.h:1984`, `2079-2086`), which forces a restart at a change above every live view.

**Impact.** Wrong read results for ancestry, property definitions and concept-by-name on older and copy-on-write views whenever the schema changed between the view's change and the range start. Write-affecting paths consult the same views: `merge::validate_plan` calls `schema::all_property_definitions` on the destination view (`merge.h:169`), and `ensure_migrated` materialises through a captured view (`database.h:2691-2695`). I did not trace a concrete wrong commit, so this is graded P2; it would rise to P1 if one is shown.

**Required correction.** State that a view uses derived facts only when every one of its layers is inside that layer's absorbed range, and computes them directly otherwise. Define the epoch only for in-range changes.

**Closure test.** Seed the parent index at its head; change a property definition in the parent after a copy-on-write child's birth; read `all_property_definitions` and `property_definition` through the child and through `parent.at(birth)`; require equality with the index off. Repeat with a restart forced between the two reads.

### [P2-2] Root change 1 (bootstrap) publishes empty change lists by design, so property 2 is false for it and the design does not name it

**Location.** `READ_INDEX_DESIGN.md`, "Exactness" property 2 and the list of publishing operations (lines 191-200); plan steps 0.4 and 5.4.

**Violated invariant.** Property 2: "If an entry of a layer differs between consecutive changes, the later change's touched or created list names it."

**Confirmed in source.**
- `bootstrap_unit` creates every built-in instance and slot at change 1 and builds the publication with empty `creations` and `touched` (`database.h:3125-3153`). The comment at 3144-3145 says the omission is deliberate.
- `record_metadata` then stores those empty lists (`database.h:3159`, `458-476`), so a hydrated process also reads empty lists.
- Replay does the same (`database.h:4302-4305`, "ENG-122 bootstrap omission").
- The root's change-0 publication is in its history (`database.h:3264-3281`).
- Views at `(root, 0)` are constructed by ordinary code: item history builds one for the initial state (`database_history.h:242-250`), and `Handle::at` does not refuse change 0 (`database.h:2512-2525`).

**Reachable sequence.**
1. A history cursor or `at(before_first)` creates the first view of the root layer at change 0. The range starts at 0.
2. That view reads the instance entry of a built-in (for example the history of a concept). "Absent in this layer" is kept for the segment starting at 0.
3. Any normal view at change 1 or later extends the range. Absorbing change 1 appends no touch marks.
4. The built-in is reported absent in the root layer at every later change. `concept_of` throws `unknown_instance` and schema reads fail.

The reverse order is also wrong. With the range seeded at 0, a value first read at change 5 is kept in the unmarked segment and is then served to a `(root, 0)` view. The level 2 epoch has the same defect: `(root, 0)` and `(root, 1)` share epoch 0.

**Impact.** Wrong reads on the root layer for the life of the process, with no invalidation path. The trigger is narrow (the root layer's first index use must be a change-0 view), but it is reachable through the public history API.

**Required correction.** Name bootstrap in the list of publishing operations. State the rule: either change 0 of a root is never inside an absorbed range (a view at root change 0 always reads directly), or absorbing root change 1 is treated as schema-touching and restarts the layer. Add the case to step 0.4's record and to step 2.5's tests, not only to 5.4.

**Closure test.** On a fresh root, take the item history of a built-in concept (forcing a change-0 view) before any other read, then read through the live handle; require identical results with the index off. Repeat in the opposite order.

### [P2-3] A value fetched outside the lock can be stored into a layer index that was restarted in the meantime

**Location.** `READ_INDEX_DESIGN.md`, "Ownership, concurrency and memory", Concurrency (lines 211-213), read with "Absorbing transactions" (lines 159-160).

**Violated invariant.** "A value read anywhere in a segment holds for the whole segment."

**Root cause.** The design releases the lock for the storage read and gives one rule for the return: "a duplicated computation is discarded". It gives no rule for a layer that was restarted while the read was in flight. The probe held the lock across the fetch (`read_index_probe.h`, `lookup`), so this interleaving was never exercised.

**Interleaving.**
1. Thread A, view at `(H, 10)`: takes the lock, finds no value for entry E, releases the lock, reads storage at 10 and gets value *a*.
2. Thread B, view at `(H, 14)`: history for an intervening change cannot be obtained, so the layer restarts at 14. Entries are dropped and the range is `[14, 14]`. Unobtainable history is reachable: `checkpoint_unlocked` throws `unknown_change` for a change not in `unit->history` (`database.h:159-169`), which happens for the unadmitted head used at `database.h:2079-2086` and after a non-incremental re-hydration (`database.h:228-320`).
3. Thread A retakes the lock and stores *a* for E. E has no touch marks in the restarted index, so *a* lands in the only segment, which covers 14.
4. A view at 14 reads E and gets *a*. Storage at 14 holds a different value written at change 12.

Without a restart the rule is safe: new touch marks are appended only above the absorbed high, which is at least the reader's change, so they never split the reader's segment. That attack failed (see section 2).

**Impact.** A wrong value at the layer's head, kept until the process closes the database. A transaction's base view is such a head view, and `resolve_slot` on it feeds write comparisons (`transaction.h:433`).

**Required correction.** Give each layer index a restart generation. A value is stored only if the generation is unchanged since the lookup and the reader's change is still inside the range; otherwise it is returned to the caller and not kept. Add the same sentence for derived facts. Also reconcile the Purpose sentence "It is never rebuilt and nothing in it is invalidated" with the restart rule.

**Closure test.** A deterministic test that pauses a reader between fetch and store, forces a restart on the same layer, resumes the reader, and compares a head read with the index off. Add it to step 5.1.

### [P2-4] The plan lets value serving ship before locks, bounds and the unverified publishing operations are dealt with, and never defines the switch's default

**Location.** `READ_INDEX_IMPLEMENTATION_PLAN.md`: "Each phase is a milestone that can ship by itself" (line 18); phase 2 milestone (lines 60-61); steps 0.4, 1.3, 2.5, 5.1, 5.3, 5.4; phase 5 milestone (line 104). `READ_INDEX_DESIGN.md` Control (line 219) describes "a switch that disables the index", which implies on unless switched off.

**Violated invariant.** A shippable milestone must not be able to return a wrong read. The design's own "What was not tested" list (lines 264-267) names schema changes, merges, migrations, copy-on-write handles, concurrent readers and a second process.

**What the text permits.**
- Phase 2 ships with slot, instance and key-listing reads served from the index. Its tests (2.5) cover "ordinary commits, older versions, and handles that share a parent" only.
- Locks arrive in step 5.1. Engine handles are read from several threads today (`database.h:121` metadata mutex, `1376-1382` per-handle descendants mutex), so phases 2 to 4 ship a shared mutable index with no stated locking.
- The memory bound arrives in step 5.3.
- Merges, migrations, copy-on-write handles and a second process are first tested in step 5.4, which "can start as soon as phase 3 lands".
- Step 0.4 only records which operations have complete lists. No step implements the design's rule that an operation which cannot guarantee property 2 "restarts the affected layer's index". Step 2.1 restarts only when history is unavailable.
- No phase states whether the switch is on or off by default. The phase 5 milestone ("safe to leave on by default") implies it was not safe before, but nothing says it was off.

**Impact.** After phase 2 or phase 3, a merge, a migration publication, a copy-on-write child, a second committing process or a second reader thread meets a live index that has not been verified for them. P2-1 and P2-2 are reachable in exactly that window.

**Required correction.**
- State that the switch defaults to off until the phase 5 milestone is accepted, and that phases 2 to 4 ship with it off.
- Move the locking of step 5.1 into phase 2 (or state that phase 2 is single-threaded test-only).
- Make step 0.4 gate phase 2, and add a step that implements the per-operation restart for every operation 0.4 finds incomplete (bootstrap is already known, P2-2).
- Say whether a disabled index still absorbs changes.

**Closure test.** Document check: each phase states the default. Suite check: with the default configuration at the end of each of phases 2, 3 and 4, the existing Engine and Shared suites produce byte-identical results to the baseline.

### [P3-1] The memory bound does not bound memory, and catching up is synchronous and proportional to the changes missed

**Location.** `READ_INDEX_DESIGN.md`, Memory (lines 214-216) and "Absorbing transactions" (lines 154-158); open question 5.

**Defect.** Touch marks are recorded "for every touched entry, read or not" and are never evicted. Each touched slot adds marks to its slot, key-listing and instance entries. A long-lived server that views a layer accumulates an entry for every slot ever written while it runs, so "a bound per database" bounds values only. Separately, a view far beyond the range absorbs every intervening change's lists on the reading thread, which for hydrated publications decodes stored metadata per change (`database.h:90-93`). ENG-70 says the cost of reading the newest state does not grow with the number of changes.

**Consequence.** Unbounded private memory under write-heavy load, and a first read after a long gap or a bulk commit that stalls in proportion to the gap.

**Correction.** State that touch-mark memory counts toward the bound and that exceeding it, or a gap above a stated size, restarts the layer instead of absorbing. Record the ENG-70 reading in the requirements-to-amend section.

**Closure test.** Commit one million touched slots with no reads, then read once; assert index memory under the bound and the read under a stated time.

### [P3-2] The D1 presentation omits the safety conditions the cited study attaches to caches

**Location.** `READ_INDEX_DESIGN.md`, "Requirements to amend" (lines 224-235); plan D1 (lines 24-26).

**Defect.** The design cites `STORAGE_EFFICIENCY_STUDY.md` for the cost but not its section 5 conditions. That section:
- accepts caches that are reused "within that view", store only successes, never cross views by location alone, and never fill from unpublished state;
- lists "Caching values (ENG-48) or filling from unpublished views" under what not to do, with the reason that abandoned interns and failed candidates' bytes are reused;
- gives the accepted schema cache a validity of "per-layer (handle, change, generation)";
- depends on its own decision D1 (out-of-band modification of a validated file is outside the error contract).

The read index crosses views, keeps values, keys by handle and change without generation, and skips re-validation on a hit. Each departure may be defensible (see section 2), but the operator is asked to amend ENG-48 without being told of them.

**Consequence.** The decision is taken without its safety trade-offs: the single exclusion that keeps unpublished state out (prospective views), the dropped generation, and the dependency on the study's D1.

**Correction.** Add to D1 a short list of what each option means for safety: the departures above, why each is believed safe, and what protects it.

**Closure test.** Document check against section 5 of the study, item by item.

### [P3-3] The evidence statement "results were identical in every phase" is not supported for the tracked-selection phase

**Location.** `READ_INDEX_DESIGN.md`, Evidence (lines 45-47).

**Defect.** In `engine_probe2.out` section C there is no on/off comparison, and the two passes differ: off reports `records=12` and "advance after a task rename ... updated=1"; engine reports `records=13` and `updated=0`. The cause is the runner, not the index: the second pass runs after the first pass's `task.create`, and `engine_probe.py:188` sets the same title again, which is a no-op write. The tracked advance after a real rename was therefore never run with the index on.

**Consequence.** The sentence overstates what was compared, and it supports the exactness claim the operator relies on for D1.

**Correction.** Restrict the sentence to sections A and B and the Concepts watch, and list the tracked-selection advance under "What was not tested".

**Closure test.** Step 0.2's harness runs the tracked advance after a distinct rename in each mode and compares results.

## 2. Invariant analysis

Attacks that failed are part of the result.

**Property 1, committed layer storage is immutable per (handle, change).**
- Several storage generations can share one change: child registration (`database.h:3353-3377`), close (`3436-3451`) and their replay forms. `capture_unlocked` uses the newest generation and `historical` the first (`database.h:141`, `177-178`, `280-284`). These publications write only the unit-metadata and publication rows (`unit_metadata.h:90-160`, `model_layout.h:366-373`), never slot, instance or creation rows. Model content per (handle, change) is the same across them. Held.
- Change-number reuse after a failed commit (ENG-34): durability precedes publication (`storage.h:520`, `database.h:1214-1225`), and an unknown outcome blocks refresh until storage reaches the change (`database.h:408-413`). No view at the reused number exists before the final content is published, other than prospective views. Held.
- Unit UUID reuse: failed child creation erases the unit but its id stays in `drawn` (`database.h:3321`, `3382`). A failed root creation never returned a handle. Held.
- Views whose change does not match their storage: only `prospective_publication` with a new change (`database.h:2827-2831`, `3849-3850`). The merge call at `3652` passes the published change. The design excludes prospective views; see the risk in section 3.
- Rebuild: fresh replay requires an empty state (`database.h:3933-3937`), so it has a new index owner. Catch-up replay appends with complete lists (`4283-4301`). Held, subject to the re-hydration risk in section 3.

**Property 2, change lists are complete.**
- Ordinary commit: `Txn::apply` writes exactly `creations`, `writes` and `store_writes` (`transaction.h:682-692`), and the publication lists the first two (`database.h:1202-1207`). Tombstones are writes with no value. Materialised migration outputs are kept as effective writes (`transaction.h:656-660`). Held.
- Merge: created instances and written slots are listed (`database.h:3664-3697`). Held.
- Migrations publish through the ordinary commit after `attach_migration_batch` (`database.h:2831-2834`). Held as far as traced.
- Store properties are written but not listed. The design does not index them, and `try_get_store` is outside the indexed calls. Not a defect.
- Intern rows are added without a list entry, but an intern row alone changes no slot, instance or listing read (`model_layout.h:432-462`). Held.
- Second process: lists are read from stored metadata of the first generation at each change (`database.h:88-93`, `271-284`). Held as far as traced.
- Bootstrap: broken. Finding P2-2.

**Schema classification.** Concepts and property definitions are recognised by exact concept identity (`schema.h:43-65`), so every input of ancestry, definition references, property definitions and concept-by-name is a slot or instance row of an instance whose concept is one of the two built-ins. The design's "or derived from either, or unresolvable" is conservative. An instance's concept cannot change after creation (`model_layout.h:262-266`), so classifying once is safe. Held, except where the lists are incomplete (P2-2).

**Tuple of handles and epochs.** The tuple is ordered and includes every layer, so different lower layers or orders give different states. Held for in-range layers; broken below the range (P2-1).

**Restart and epoch collisions.** A restart caused by unobtainable history lands above the old range, so the new start cannot equal an old epoch, and an old epoch still denotes the schema as of that change. Held.

**Concurrency without restart.** Marks are appended only above the absorbed high, which is at or above any in-flight reader's change, so a late store never lands in a split segment. Held. With restart: broken (P2-3).

**Eviction.** Dropping values and keeping marks cannot make a result wrong. Held.

**Error behaviour.** Session, guard and process checks sit at the handle level above the view (`database.h:655-679`, `1384-1387`), and migration materialisation sits above it too (`database.h:2337-2342`), so placing the index behind `resolve_slot`, `instance_origin` and `keys` skips none of them. A kept "absent" result is the same answer storage gives at that change. A successful derivation cannot later fail without a schema-touching change. Held, subject to the study's D1 on out-of-band file modification (P3-2).

**Writer correctness (ENG-73, ENG-76).** The transaction's own schema reader reads committed layers directly with its own per-transaction cache (`transaction.h:100-130`). The views it uses elsewhere are its base view at published changes. Its exactness therefore reduces to the two properties and to findings P2-1 to P2-3. No separate writer defect found.

## 3. Risks and next action

Residual risks below the finding bar:

- **Prospective views are a single point of failure.** One indexed read through a view carrying an unpublished change restarts the layer at that change and files old storage under it. Every later reader of the real change gets the old value. The design states the exclusion; it should also say that the exclusion survives `committed()`, `class_schema()` and copies of such a view (`model_view.h:212-228`), and that a staged schema is such a view (`database.h:2830-2836`).
- **Non-incremental re-hydration.** When the admitted generation is no longer on the storage chain, a unit's whole history is replaced from storage (`database.h:228-320`). The index would keep its range across that. Exactness then rests on replay determinism (ENG-21), not on property 1. I could not confirm or refute a divergence without the provider sources. The design should restart the layer on this path.
- **Pruned first generation.** If the first generation at a change is unreachable and a later unnumbered generation stands in for it, its stored lists are empty (`database.h:3353-3364` writes empty lists for a child registration). Not confirmed reachable.
- **Write exposure of P2-1.** Merge validation and migration materialisation read schema through views. If a wrong derived fact is shown to change an admitted write, P2-1 becomes P1.
- **Unstated behaviours.** Read-only opens, forked processes and whether a disabled index keeps absorbing are not described.
- **Benchmark location.** Step 0.1 does not say where the viewer benchmark lives given that the viewer repositories are reference-only.

**Next action.** Revise the two documents to resolve P2-1 to P2-4 as specified, with P3-1 to P3-3 addressed or explicitly deferred, then submit the revision for a re-review of those findings.
