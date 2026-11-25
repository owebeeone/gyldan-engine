# READ_INDEX — SAFETY-AXIS REVIEW, ROUND 2

**Review object:** two uncommitted draft documents in `gyldan-engine/dev-docs/`, revised after round 1, dated 26 November 2026:
- `READ_INDEX_DESIGN.md`, sha256 `5232c1a190ee679433f647009677db781a465f2b7d9b218596a2751f71d82045`
- `READ_INDEX_IMPLEMENTATION_PLAN.md`, sha256 `5d90160b650ae58c0e373cb9ffd5680e1f4ef6e6488a137eefe790d6f47f5a88`
- Input, not under review: `READ_INDEX-RemPlan.md`, sha256 `3abf391e21e1eb5de077bae0b1d826b66d8d7444cd56b2c25f7c7a0135b5fa5c`

**Baseline:** workspace root `/Volumes/projects/limbo/gyldan-wz` HEAD `f73f0531f92e085e5653386cdc2402b9b80227b6`; `gyldan-engine` HEAD `5fe303c84f01839328d90dc72ebe8705488189ae`. All three hashes and both HEADs were verified at the start and again at the end and did not move. Sources were read in place with read-only commands; nothing was built, run or written.

**Date:** 26 November 2026

**Axis:** Safety: what the text permits to go wrong (wrong reads, stale writes, stuck states, unsafe increments). Independent, adversarial, read-only. The other axis's round-2 report was not seen. Filed verbatim by the lane owner.

**Verdict: GO** — 0 P0, 0 P1, 0 P2, 2 P3 (both new, both text-fixable, neither architectural). All seven round-1 findings are closed on the corrected text.

---

## Prior-finding closure table

| ID | Disposition claimed | Verified on corrected text | Status |
|---|---|---|---|
| P2-1 Epoch undefined below the range | Epoch defined only inside the range; a view selects a derived set only if every layer is in range | Re-ran the copy-on-write sequence (parent seeded at 40, child reads parent at 12). Design "Absorbing transactions": a view below the range "selects no derived set". "Schema state": the epoch "is defined only for a change *n* inside the absorbed range", and selection requires every layer in range. The child's view computes directly. The `at(change)`, retained-view-after-restart and unadmitted-head paths end the same way. Plan 3.2 and 3.6 carry the rule and the test. | Closed |
| P2-2 Root bootstrap publishes empty lists | Named exception; a root layer's range never includes change 0; a root view at 0 reads directly | Order A (root view at 0 first): it reads directly and cannot seed the range, so the first later view seeds at 1 or above and change 1 is never absorbed. Order B (later view first): the 0 view is below the range and reads directly. Neither level can carry a value across change 1. Plan 2.2 implements the rule before any serving step; 2.6 tests both orders. | Closed |
| P2-3 Late store into a restarted layer | Restart generation; keep only if generation unchanged and change still in range; same for derived facts | Re-ran the interleaving (A fetches at 10, B restarts at 14, A stores). The generation differs, so the value is returned and not kept. Further attacks are in section 2. Plan 2.1 implements the rule and 2.6 tests it. | Closed |
| P2-4 Plan ships serving before protection; switch default undefined | Off by default through phases 1 to 4; locks and generation in phase 2; 0.4 gates 2.2; 5.6 turns the default on | Plan "The switch" states the default. Step 0.4 gates 2.2, and 2.3 to 2.5 (the first serving steps) need 2.2. The per-layer lock is in 2.1. Step 5.6 needs 5.1 to 5.5 and the owner. With the default configuration no phase before 5.6 has a live index. | Closed |
| P3-1 Memory bound and catch-up cost | One budget covering values, marks and derived sets; restart on mark overflow or large gap; ENG-70 recorded | Design "Memory" and "Catching up"; restart cases 4 and 5; plan 5.3. The gap size and default are left to 5.3, which precedes 5.6. A restart is always correct, so the placeholder is safe. | Closed |
| P3-2 D1 lacked the study's conditions | Departure table and dependency on the study's D1 | Design "What amending accepts" lists four departures with what protects each, names the excluded views as "the single guard", and states the dependency on the study's D1. ENG-14 is acknowledged under Exactness. | Closed |
| P3-3 "Identical in every phase" overstated | Restricted to compared sections | Design "What was compared" limits the claim to sections A and B. "What was not tested" lists the tracked advance after a real rename. | Closed |
| Risk: prospective exclusion must survive derivation | Stated for `committed()`, `class_schema()`, copies and staged schema | Stated in the design and in plan 1.2. The list is by derivation route and one route is not named; see P3-5. | Closed as raised; residual is P3-5 |
| Risk: non-incremental re-hydration | Restart case 3 | Stated. It also covers the pruned-first-generation risk (next row). It introduces a lock-order question; see P3-4. | Closed as raised; residual is P3-4 |
| Risk: pruned first generation leaves empty lists | Not separately dispositioned | Covered by case 3: a chain that no longer reaches the admitted generation is non-incremental, the layer restarts, and the new range starts at or above the oldest retained change, so that change is never absorbed. | Closed |
| Risk: write exposure of P2-1 | Via the P2-1 fix | The affected views now compute schema directly. | Closed |
| Risk: read-only opens, fork, disabled index | Described | Design "Assemblies and processes" and "Control". Toggle behaviour is analysed in section 2. | Closed |
| Risk: benchmark location | Step 0.1 is an Engine benchmark on a synthetic database | Plan 0.1 names `gyldan-engine/tests` and uses no viewer code. | Closed |

## Changed-range analysis

Both documents were rewritten in full. Changes that bear on safety:

- New mechanisms: the restart generation, five restart cases, the root rule, the incomplete-publication recognition rule (deferred to step 0.4), the in-range condition for derived sets, the list of views that never use the index, the off-by-default switch, and one budget covering marks and derived sets.
- New behaviour: absorption now reads each created instance's row from the publication's storage, and a contended lock is no longer treated as unavailable history.
- Plan: step 2.2 is new and gates serving; step 5.6 is new; locks moved from phase 5 to phase 2.

Everything above traces to a round-1 disposition in the remediation plan, except two items that came from the other axis's round-1 findings (the created-row read and the lock-contention rule). Both were attacked here.

New-root-cause candidates:

- **P3-4, lock order between the index and the metadata mutex.** New, introduced by the combination of restart case 3 and the "history lookup waits" rule. Not architectural: it is a missing ordering sentence.
- **P3-5, the exclusion rule is stated by derivation route.** New observation on revised text. Not architectural: the mechanism is right and the statement of it is incomplete.

No new architectural root cause was found.

---

## 0. Evidence base

All paths are under `/Volumes/projects/limbo/gyldan-wz/` unless absolute.

Read in full this round:
- `gyldan-engine/dev-docs/READ_INDEX_DESIGN.md` (482 lines)
- `gyldan-engine/dev-docs/READ_INDEX_IMPLEMENTATION_PLAN.md` (174 lines)
- `gyldan-engine/dev-docs/READ_INDEX-RemPlan.md` (69 lines)

The other axis's round-1 report was not opened; nothing here depends on it.

Engine sources read this round, in addition to the round-1 evidence base (`gyldan-engine/include/gyldan/engine/`):
- `migration_resolution.h` lines 10-60, 96-126, 222-246, 270-380 (`pinned_version`, `receiving_source`, `receiving_target`, `applied_prefix`, `resolve_stored_path`).
- `database.h` lines 1346-1366, 1424-1442, 1842-1862, 2562-2584, 2748-2775, 3893-3905, 4085-4098, 4405-4466.

Searches this round:
- Raw view constructions outside `model_view.h`: `migration_resolution.h:44`, `106`, `239`; `database.h:180`, `202`, `2060`, `2578`, `4096`; `database_history.h:252`.
- Callers of `receiving_source` and `resolve_stored_path` (`database.h:1648`, `1782`, `1797`, `2769`, `3901`; `migration_merge.h:343`, `347`, `407`).
- A scan of `database.h` for view reads within 25 lines after a metadata-mutex acquisition. Five hits, all after the lock's scope had ended.
- Callers of `refresh_unlocked` and `hydrate_unlocked`, to establish which lock is held during re-hydration.

Citations in the revised design that were spot-checked and hold: `database.h:84`, `279-283`, `3144-3152`, `4302-4305`; `unit_metadata.h:76`; `schema.h:50`, `62`; ENG-122's last sentence (REQUIREMENTS.md lines 739-740); the open threading decision (`gyldan-core/dev-docs/REQUIREMENTS.md:1213-1216`, engine `DESIGN.md:785`). One citation is off: the design cites `model_view.h:454-460` for appending pending creations, which is at lines 488-494. That is a consistency matter and has no safety effect.

Not examined: the remainder of the migration headers (about 5,000 lines) and the provider recovery internals. Conclusions that would need them are in section 3.

## Problem, requirement provenance, and scope

The requested outcome, authority and observed problem are unchanged from round 1.

Scope changes in the revision:
- The plan now says it "authorises no work by itself" and that each phase starts on the owner's go-ahead. That tightens scope.
- Step 0.1 is now an Engine-level benchmark on a synthetic database inside `gyldan-engine`. Re-measuring the viewer is step 6.5, gated and marked as outside the plan's scope. This closes the round-1 gap.
- `gyldan-shared-py` may be changed for step 1.3 only. Unchanged in substance.
- The two new mechanisms (restart generation, incomplete-publication rule) were required by round-1 findings. No mechanism was added beyond them.

No unauthorized expansion and no unsupported prerequisite was found. D1 remains the operator's decision and now carries its safety trade-offs.

## 1. Findings

### [P3-4] Lock order between the index locks and the database metadata mutex is not stated, and two of the new rules can deadlock when combined

**Location.** `READ_INDEX_DESIGN.md`, "Restarting a layer" (case 3 and the paragraph on lock contention) and "Ownership, concurrency and memory", Locks.

**Violated invariant.** No stuck state reachable under the text's own rules.

**Confirmed in source.**
- Re-hydration runs with the metadata mutex held: `hydrate_unlocked` is reached only through `refresh_unlocked` and `load_unlocked` (`database.h:349`, `399`), whose callers hold `metadata` (`database.h:151-156`, `173-176`, `1096-1097`, `3310-3314`).
- A change's history is read from `unit->history` under the same mutex (`database.h:159-169`, `3090-3100`).

**Sequence the text permits.**
1. Thread A looks up an entry, holds the layer lock, and needs history to extend the range. The metadata mutex is busy. The design says the lookup "waits".
2. Thread B holds the metadata mutex in a refresh, finds a non-incremental re-hydration, and applies restart case 3, which needs the layer lock.
3. A holds the layer lock and waits for metadata. B holds metadata and waits for the layer lock.

Whether a provider ever produces a non-incremental re-hydration of a live unit is not confirmed (it was a round-1 risk). The design itself lists it as a case, so the composition should be safe. The probe avoided this by using a try-lock; the revision removed that.

**Impact.** A process hang in a rare interleaving, with the switch on. No wrong result. Graded P3 because the trigger is unconfirmed and the text also offers a safe branch ("or the read takes the direct path").

**Required correction.** One ordering rule: an index lock is never held while acquiring the metadata mutex, and case 3 is signalled without taking a layer lock under the metadata mutex (for example a lineage counter the index checks on its next lookup).

**Closure test.** A deterministic test in step 5.1 that holds a reader inside absorption while another thread forces a non-incremental re-hydration, and asserts both complete.

### [P3-5] The "views that never use the index" rule lists derivation routes, and one route in the engine is not on the list

**Location.** `READ_INDEX_DESIGN.md`, "How a view uses the index" (the three bullets); plan step 1.2.

**Violated invariant.** The design's own statement that this exclusion is "a correctness rule" and "the single guard" against filling from unpublished state.

**Confirmed in source.** A view can be built from another view's layers through the raw constructor, which is none of `committed()`, `class_schema()` or a copy:
- `migration_resolution.h:104-106` (`receiving_source`) keeps the frontier's front layers and its pending writes;
- `migration_resolution.h:44` (`pinned_version`), `239`; `database.h:2060`, `2578`.

Plan step 1.2 passes the index owner "into every place a view is constructed", so these sites would receive one.

**Attack result.** I found no current call that reaches these sites with a prospective front layer:
- `pinned_version` takes each change from the storage's own metadata, so change and storage agree.
- The sites at `migration_resolution.h:239` and `database.h:2060`, `2578` drop the front layer or return the view itself.
- `receiving_source` is called with capture, pinned or committed views (`migration_resolution.h:361`, `database.h:3901`).

So no wrong read is reachable today. The remaining migration headers were not read in full.

**Impact.** The guard depends on every future construction site being recognised by route. One missed site files old storage under a new change number for every later reader, with no invalidation.

**Required correction.** State the rule on the layer, not the route: a layer is indexed only if its storage is the publication of its (handle, change). Either carry an "unpublished" mark on the layer that every construction from another view's layers preserves, or check the change against the storage's own metadata when a view is given an index owner. Keep the route list as examples.

**Closure test.** A test in step 2.6 that builds a view through each raw-construction site from a prospective view and asserts zero index lookups by counter.

## 2. Invariant analysis

Attacks on the revision that failed.

**Restart generation, level 1.** A value is kept only if the generation is unchanged and the change is still in range.
- Restart during an unlocked fetch: generation differs, value discarded.
- No restart: marks are appended only above the absorbed high, which is at or above the reader's change, so the reader's segment is never split. Marks within a range are complete, so re-selecting the segment at store time is always right.
- Restarts only move a range upward (cases 1, 2, 4 and 5 set it to the requested change, which is beyond the range). An older reader is then below the range and reads directly, so two readers cannot make a layer restart alternately.
Held.

**Restart generation, level 2.**
- A view that selected a set before a restart may still hit that set. Those facts were stored for that exact state and stay correct for that view.
- A fact computed after the restart is not kept, by the generation rule.
- An epoch value always denotes the layer's schema as of that change, because any incomplete publication inside a range forces a restart. New ranges start above every old epoch, so states cannot collide even without the generation in the tuple; the generation is an added margin.
Held.

**Root rule.** Both orders close (closure table). The root is the only layer with a model-writing publication that has empty lists:
- model rows are written at four sites only (`database.h:1211`, `3157`, `3707-3713`, `4331`);
- commit, merge and replay list what they write (`database.h:1202-1207`, `3664-3697`, `4283-4301`);
- the replay omission applies only to a unit with no parent at change 1 (`database.h:4302-4305`);
- a child's birth publication writes no model rows (`database.h:3339-3352`, `4424-4445`).
Held.

**Deferring the recognition rule to step 0.4.** The only known incomplete publication is handled by the root rule, which does not depend on recognition. Step 0.4 gates 2.2, 2.2 gates every serving step, and the switch is off by default. If 0.4 finds an operation for which no rule can be written, the plan stops at a gate and does not ship an unsafe increment. Safe to defer.

**In-range condition.** A view with one layer in range and one below uses level 1 for the first, reads the second directly and computes schema directly. Held.

**Switch on, off, on.** While off, the index "holds nothing", so there is no range.
- A reader in flight when the switch goes off fails the in-range test and its value is not kept.
- Commits made while off are not absorbed. When the switch goes on again the first view seeds a new range at its own change, so nothing absorbed earlier is relied on.
- If generations reset across a toggle, derived-set keys cannot mislead, for the epoch reason above.
Held. The design would be clearer if it said that switching off restarts every layer; this is not a defect.

**Memory.**
- Evicting a value or a whole derived set cannot make a result wrong.
- A restart on mark overflow or on a large gap is always correct. A layer whose single commit exceeds the budget degrades to a one-change range and stays correct.
Held.

**Created-row read during absorption.** The row is read from the publication's own storage at that change, which is published state. A failure there or in decoding stored lists must not surface on an unrelated read; the design's "errors always come from the direct path" forbids surfacing it, and restart case 1 is the natural outcome. Held on the text; see the note in section 3.

**Plan ordering.** With the default configuration no index exists before step 5.6. Step 5.6 requires merges, migrations, copy-on-write handles, a second process, read-only opens and fork to have been tested (5.4) and the existing suites to pass with the switch on (5.5). No phase lets an unverified publishing operation meet a live index by default. Held.

**Round-1 invariants.** Property 1 for model rows, list completeness for commit, merge, migration publication and replay, exact-identity schema classification, error behaviour above the view, and writer correctness were not weakened by the revision. The design now states property 1 in terms of model rows, which matches what the source supports.

## 3. Risks and next action

Residual risks below the finding bar:

- **Absorption failure handling.** State in one sentence that any failure while absorbing (unreadable lists, damaged created row) restarts the layer and is never raised to the reader. The text implies it; it should say it.
- **Vacuous interleaving test until step 5.1.** Step 2.6 tests "a reader paused between fetch and store", but fetches stay under the lock until 5.1 moves them out. The test should be named in 5.1 as well so it is exercised against the unlocked path before 5.6.
- **Reader latency under the layer lock.** Absorption may wait on the metadata mutex, which is held across storage commits in child creation and bootstrap (`database.h:3322-3395`). Other readers of that layer wait behind it until 5.1. A performance matter only.
- **Opt-in exposure in phases 2 to 4.** Step 1.3 exposes the switch to Python in phase 1. A caller who turns it on before 5.6 gets an index that has not been tested against merges, migrations or a second process. The plan should say the switch is for tests and benchmarks until 5.6.
- **Unread migration sources.** P3-5's "no reachable case today" rests on the sites read. The correction in P3-5 removes the dependence on that reading.
- **Non-incremental re-hydration in practice.** Still unconfirmed whether any provider produces it for a live unit. Case 3 makes the index safe either way, subject to P3-4.

**Next action.** GO. The lane owner may accept the two documents at this revision. P3-4 and P3-5 should be corrected in the text before phase 2 starts, since both land in steps 1.2 and 2.1; neither blocks phase 0, D1, or steps 1.2 to 1.4 as written.
