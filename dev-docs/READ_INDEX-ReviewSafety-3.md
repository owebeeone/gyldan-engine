# READ_INDEX two mechanisms — SAFETY-AXIS REVIEW (round 3)

**Review object:** two mechanisms only, as stated in `gyldan-engine/dev-docs/READ_INDEX_DESIGN.md` (sha256 `612e6b5371753d790e929709c853b5da0f30868d19beb55d4a3830588398bae3`) and `gyldan-engine/dev-docs/READ_INDEX_IMPLEMENTATION_PLAN.md` (sha256 `1b6337f1ff5e88488f82b715d617a89e32a3830f138e24cda7ba2eb70d567878`):
- **M1**, the "unpublished" mark on a layer (design "How a view uses the index"; plan steps 1.2, 2.1, 2.6, 3.2).
- **M2**, the lock-order rule and the lineage counter that signals non-incremental re-hydration (design "Restarting a layer", case 3 and the two paragraphs after the list; plan steps 2.1, 2.2, 5.1).

**Baseline:** workspace root `/Volumes/projects/limbo/gyldan-wz` HEAD `24235fbb41229f573bef8e81e1a0fe3dda9df4ef`; `gyldan-engine` HEAD `2fa9ff987d4e8900a9c5c3f78ad54be5a4d01e28` plus the two uncommitted documents above. Both hashes and both HEADs were verified at the start and again at the end and did not move. Nothing was written, built or run.

**Date:** 26 November 2026

**Axis:** Safety: what the text permits to go wrong. Independent, adversarial, read-only. The other axis's round-3 report was not seen.

**Verdict: NO-GO** — 0 P0, 0 P1, 1 P2, 3 P3. No new architectural root cause. I pre-commit to GO on a revision that resolves P2-1 as specified. The three P3 findings do not block.

---

## Prior-finding closure table

| ID | Disposition claimed | Verified on current text | Status |
|---|---|---|---|
| Round-2 Safety P3-4: lock order between index locks and the metadata mutex | "An index lock is never held while acquiring the database's metadata mutex"; absorption releases the layer lock, obtains history and retakes it; re-hydration signals by a lineage counter and takes no layer lock (design lines 263-272; plan 2.1, 2.2, 5.1) | Re-traced the original three-step sequence. Step 1: reader A no longer holds the layer lock while waiting for the metadata mutex. Step 2: thread B, inside `hydrate_unlocked` under the metadata mutex, no longer wants a layer lock. The cycle cannot form. I found no other cycle (section 2). | **Closed** as a deadlock. The replacement mechanism opens a correctness gap, reported as P2-1. |
| Round-2 Safety P3-5: exclusion rule stated by derivation route | Rule restated on the layer; an "unpublished" mark preserved by every construction from another view's layers; routes kept as examples (design lines 205-225; plan 1.2, 2.1, 2.6, 3.2) | Re-traced the original counterexample, a prospective front layer reaching a raw-constructor site. With the mark as a field of the layer, each site either keeps or drops it correctly (table below). | **Closed** as raised. Two residuals: the unmarked default is the unsafe direction (P3-1), and the closure test is mis-specified for four of the five sites (P3-2). |

How each raw-constructor site treats a prospective front layer:

| Site | What it does with the front layer | Result |
|---|---|---|
| `migration_resolution.h:104-106` (`receiving_source`) | Copies the frontier's front layers | Mark carried |
| `migration_resolution.h:239`, `database.h:2060`, `database.h:2578` | Copy a suffix that drops the front layer | Correctly unmarked |
| `migration_resolution.h:24-44` (`pinned_version`) | Builds layers from parts, accepting one only when the storage's own metadata change equals the requested change (line 33) | Publications by construction |
| `pinned_version` staged-schema branch (line 18), `committed()`, `class_schema()` | Whole-view copies | Mark carried |

## 0. Evidence base

All paths are under `/Volumes/projects/limbo/gyldan-wz/`.

Read in full:
- `gyldan-engine/dev-docs/READ_INDEX_DESIGN.md` (533 lines)
- `gyldan-engine/dev-docs/READ_INDEX_IMPLEMENTATION_PLAN.md` (185 lines)
- `gyldan-engine/dev-docs/READ_INDEX-ReviewSafety-2.md`

Searched for the re-hydration history only: `READ_INDEX-ReviewSafety.md`, `READ_INDEX-RemPlan.md`, `READ_INDEX-ReviewVerdict.md`. Its lines 136, 223, 253 and 254 are the origin of restart case 3.

Controlling requirement text read: `gyldan-engine/dev-docs/REQUIREMENTS.md:272-283` (ENG-48 as amended) and `446-454` (ENG-73).

Engine sources read, in `gyldan-engine/include/gyldan/engine/`:
- `model_view.h` 170-330: `Layer` is a public aggregate `{handle, change, storage}` (174-178); raw constructor 180-192; `class_schema()` 211-219; `committed()` 225-227; `prospective_publication` 248-266, which mutates `layers.front().change` on a copy (253).
- `migration_resolution.h` 1-130, 225-246, 340-394.
- `database.h` 60-135, 136-425, 585-625, 728-812, 885-965, 1000-1035, 1060-1130, 1160-1275, 1940-2125, 2348-2360, 2425-2445, 2498-2510, 2555-2600, 2670-2690, 2752-2775, 2815-2840, 3060-3105, 3176-3205, 3318-3470, 3555-3612, 3640-3660, 3758-3770, 3818-3910, 3925-4110, 4225-4545.
- `database_history.h` 240-258; `transaction.h` 280-300; `unit_metadata.h` 60-100.

Searches:
- Every `View(` and `ModelView<Storage>(` construction, and every assignment to a layer's `change` or `storage`, across `gyldan-engine/include`.
- Every acquisition of the metadata mutex in `database.h`, and every caller of `hydrate_unlocked`, `refresh_unlocked` and `load_unlocked`.
- Uses of `ModelView`, `Layer` or `prospective_publication` in workspace C++ sources outside `gyldan-engine`: none.

Not examined:
- The storage provider libraries (reference only). Whether any provider produces a non-incremental re-hydration of a live unit therefore stays unconfirmed, as it was in rounds 1 and 2. P2-1 states its dependence on this.
- The full bodies of `migration.h`, `migration_merge.h`, `migration_read.h` and `migration_publication.h`. They were searched for view construction, not read.

## Problem, requirement provenance, and scope

**M1.**
- **Problem.** A view may name a (handle, change) that its storage does not hold. One indexed read through it files old storage under a new change number for every later reader. Today the only producer is `prospective_publication` (`model_view.h:253`). Round-2 P3-5 showed the earlier route list could miss a construction site.
- **Provenance.** ENG-48 as amended: the index "is filled only from published storage at a published change, never from ... any other unpublished state".
- **Necessity.** A guard is necessary. The mark is one of the two remedies round 2 offered. The other, checking a layer's change against its storage's own metadata, fails in the safe direction by default. The design chose the mark and does not say why (P3-1).
- **Scope.** `Layer` is used only inside `gyldan-engine`. No change outside the authorised components is implied.

**M2, lock order.**
- **Problem.** The round-2 deadlock: a reader holding a layer lock waits for the metadata mutex while re-hydration holds the mutex and wants the layer lock.
- **Necessity.** The rule is necessary and sufficient for that deadlock.
- **Scope.** Inside `gyldan-engine`.

**M2, lineage counter.**
- **Problem.** Restart case 3. Rounds 1 and 2 recorded two reasons for it. After a unit's history is replaced, exactness "rests on replay determinism (ENG-21), not on property 1". And a later unnumbered generation with empty lists may stand in for a pruned first generation at the oldest retained change.
- **Necessity.** Some signal that takes no layer lock is necessary once the lock rule is adopted.
- **Sufficiency.** The counter tells the index that the lineage changed. It does not tell the index which lineage a given layer's storage, or a batch of history fetched outside the lock, belongs to. That is P2-1.
- **Scope.** A field on the engine's private `Unit` struct. No widening.

**Conclusion.** No unauthorised expansion and no unsupported prerequisite. Both mechanisms answer real, traced findings. The counter is insufficient for the problem it was added to solve.

## 1. Findings

### [P2-1] The lineage counter restarts the index but does not bind a layer's storage, or history fetched outside the lock, to a lineage; a superseded-lineage view can fill and be served from the restarted index

**Location.** `READ_INDEX_DESIGN.md` lines 263-272 ("Lock order" and the paragraph after it), with lines 205-210 (the M1 rule) and 369-375 (store rule). Plan steps 2.1 and 2.2, and the 5.1 test.

**Violated invariant.** ENG-48 (`REQUIREMENTS.md:272-283`): "A read answered from it returns what the same read of the store would return", filled "only from published storage at a published change". Also the design's own M1 rule, "A layer is indexed only if its storage is the publication of its (handle, change)".

**Root cause.** The counter is compared against the unit's current value "on its next lookup", and the only consequence is that the index restarts. After the restart the index is keyed by (handle, change) alone. Nothing distinguishes these three things from their new-lineage counterparts:
- a retained view whose layer storage was captured before the re-hydration;
- change lists fetched from the old history while the layer lock was released;
- a layer whose storage generation the unit has not yet hydrated.

The absorption retake rule checks only "if the range moved", not the restart generation, and a restart can leave the range numerically unchanged.

**Confirmed in source.**
- Views pin their own storage per layer (`model_view.h:174-178`). Fixed snapshots and retained views outlive a refresh (`database.h:65`, `751-763`).
- Non-incremental re-hydration replaces `unit->history` wholesale (`database.h:318`), under the metadata mutex.
- History is obtained per change under the metadata mutex and returned as a pinned publication (`database.h:159-169`, `3092-3100`). Lists fetched before a re-hydration stay readable after it.
- A view can carry storage the unit has not hydrated: `capture_migration_views` takes `unit->storage.latest()` or `open_for_migration_assessment(id).latest()` without refreshing the unit (`database.h:1974-1983`, `2079-2089`).

**Sequence A: retained view.** Premise P: old lineage L1 and new lineage L2 differ in a model row at (H, 14). Slot e is "a" in L1 and "b" in L2. L2's change 15 does not touch e.
1. The process holds a fixed snapshot V_old = H@14 over L1 storage. The index's remembered counter is k.
2. A refresh re-hydrates H non-incrementally to L2. The counter becomes k+1.
3. V_old looks up e. The counter differs, so the layer restarts with range [14,14] and a new generation. The lookup misses and reads "a" from V_old's own storage. The generation is unchanged and 14 is in range, so "a" is kept.
4. A new view V_new = H@15 over L2 looks up e. The counter matches. The range extends to 15 from L2's lists, which do not name e. The segment covers 14 to 15 and the index returns "a". The direct path returns "b".

The wrong value is served to every later reader until some unrelated restart. In the other order, V_new at 14 fills "b" and V_old is served a value its own storage does not hold.

**Sequence A′: the same hole without premise P.** This uses the pruned-first-generation case that round 2 closed "by case 3" on the grounds that "the new range starts at or above the oldest retained change".
1. L2's oldest retained change is r. Its publication is a stand-in with empty lists, although r rewrote e.
2. V_old = H@(r-1), retained, makes the first lookup after the re-hydration. The layer restarts with range [r-1, r-1] and keeps e's value at r-1.
3. V_new = H@r extends the range by one change. History for r is obtainable and its lists are empty, so no mark is added. V_new is served the r-1 value.

Round 2's closure assumed only new-lineage views seed the range. The counter does not enforce that.

**Sequence B: in-flight absorption across a restart.**
1. The range is [14,14]. Reader A at 16 compares the counter (equal), releases the layer lock, and fetches the lists for 15 and 16 from the L1 history.
2. Re-hydration replaces the history. The counter becomes k+1.
3. Reader C at 14 looks up. The counter differs, the layer restarts with range [14,14], and the generation increments.
4. A retakes the lock. The range is [14,14], as A left it, so by the text it has not "moved". A appends L1's marks for 15 and 16. The restarted index now holds range [14,16] with old-lineage marks, and C has already consumed the counter change. Under P, new views at 15 and 16 select wrong segments.

**Sequence C: storage ahead of the unit.** Another process has replaced H's storage and this process's unit has not refreshed. A migration-capture view carries new-lineage storage at a change number that lies inside the index's old-lineage range. The counter has not moved, so the view is served old-lineage entries.

**Reachability.** I could not confirm, and rounds 1 and 2 could not confirm, that any provider produces a non-incremental re-hydration of a live unit with diverging rows or with a stand-in first generation. If none can, case 3 and the counter are unnecessary. If one can, the counter does not protect the index. The design lists case 3 as a real case, so the mechanism must hold in it. That is why this is P2 and not P3. The round-2 deadlock was graded P3 because the result was a hang with a stated safe branch. Here the result is a silent, persistent wrong read and the text offers no safe branch.

**Impact.** Wrong committed reads with the switch on, in exactly the event M2 exists for, with no invalidation and no error.

**Required correction (text only).**
1. Tie lineage to the layer. A layer is eligible for the index only while the lineage it was captured under equals the lineage the layer index is synchronised to. One way: capture and history lookup already run under the metadata mutex (`database.h:152-156`, `173-202`), so they can stamp the layer with the unit's counter value. A layer with a different stamp, or with none, reads directly, exactly like an unpublished layer.
2. A reader that obtains history reads the counter in the same metadata critical section. When it retakes the layer lock it proceeds only if the restart generation is unchanged and the index's lineage equals the value it read. This replaces "if the range moved meanwhile it starts again".
3. The store rule at design lines 369-372 gains the same lineage condition.
4. State that a layer whose handle has no hydrated unit in this database owner, or whose storage generation the unit has not admitted, is not indexed.

**Closure and regression tests.** These need a way to force a non-incremental re-hydration in an Engine heap test (a second owner over the same storage, or a named test hook). The plan should say which, because the step 5.1 test depends on it too.
- Sequence A, in step 2.6. Retain a fixed view, force the re-hydration with a deliberately different row at the same (handle, change), read through the retained view and then a fresh view in both orders, and require equality with the direct path each time.
- Sequence B, in step 5.1. Hold a reader between its history fetch and its retake, force the re-hydration, let a second reader restart the layer at the same change, and release the first. Assert that the first reader's lists were not installed and that fresh reads equal the direct path. The current 5.1 assertion, "both complete", tests liveness only.

### [P3-1] The mark's default is the unsafe direction: a layer with no mark is indexed, and nothing in the text checks that an unmarked layer is a publication

**Location.** `READ_INDEX_DESIGN.md` lines 205-210 and 221-225; plan step 1.2.

**Violated invariant.** The design's statement that this rule is "the single guard" (line 463) and that it should not "depend on that staying true" (lines 223-225).

**Evidence.**
- `Layer` is a public aggregate with a mutable `change` (`model_view.h:174-178`).
- Nine sites build layers from separate handle, change and storage parts instead of copying a layer: `database.h:141`, `178`, `196`, `214`, `2007`, `2086`, `4092`; `database_history.h:242-250`; `migration_resolution.h:34`.
- One site turns a copied layer into an unpublished one by assignment: `model_view.h:253`.
- The text requires only that the mark be set where "a layer ... names a change its storage does not hold", and that constructions "from another view's layers" preserve it. It does not cover construction from parts.

**Sequence.** A later change adds a tenth from-parts site, or a second `layer.change = ...` on a copy (the pattern already exists once). The new layer compiles, carries no mark, is indexed, and files old storage under a new change number for all later readers. Every from-parts site today pairs a change with its own publication's storage, so no wrong read is reachable now.

**Impact.** A future omission fails as a silent wrong read, not as an unindexed (slow) view. The step 2.6 test enumerates today's sites only.

**Required correction.** Make the safe direction the default. Either of:
- Invert the mark: a layer is indexable only if it carries a positive "published" attestation, issued where a change and its storage come from one publication or one verified metadata record. `prospective_publication` and any raw construction from parts leave it absent. The stamp in P2-1's correction can be this attestation.
- Keep the negative mark and add the check round 2 offered: when a layer is first admitted to the index, its change is compared with its storage's own unit metadata, and a mismatch means not indexed.

**Closure test.** In step 2.6, construct a layer directly from parts with a change one above its storage's, in a test-only site that sets no mark. Assert zero index lookups and no absorbed range for that (handle, change).

### [P3-2] The step 2.6 mark test asserts "zero index lookups" at sites where the rule requires lookups, and no test detects a mark that over-applies

**Location.** `READ_INDEX_IMPLEMENTATION_PLAN.md` step 2.6: "a view built through each raw-construction site from a prospective view, asserting zero index lookups by counter". The sites are the five named at design lines 216-218.

**Violated invariant.** The design's rule is "on the layer, not on how the view was made" (line 206).

**Evidence.** Per the site table in the closure section:
- `migration_resolution.h:239`, `database.h:2060` and `database.h:2578` drop the front layer. Built from a prospective view, the result contains only published layers, which the rule says are indexed.
- `migration_resolution.h:44` builds layers verified against storage metadata. Asked for the prospective change it throws `migration_dependency_missing` (line 31). Asked for the stored change it returns a published layer.
- Only `migration_resolution.h:104-106` carries the marked front layer.

**Consequence.** As written, the test fails on a correct implementation at four of the five sites. The cheapest way to make it pass is to taint whole views, which abandons the layer rule and makes ancestor views in migration paths silently unindexed. That is the opposite failure, and no test or acceptance figure in the plan detects it: the differential tests compare results only.

**Required correction.** Restate the assertion per layer:
- zero lookups and no absorbed range for the marked layer's (handle, unpublished change);
- a non-zero hit count for the unmarked layers of the same view;
- after the prospective change is actually published, a fresh view at that change is served from the index (hits, no bypass).

**Closure test.** The restated step 2.6 test, using the hit and bypass counters the design already defines (lines 390-391).

### [P3-3] How the lineage counter is read is unspecified

**Location.** `READ_INDEX_DESIGN.md` lines 269-272; plan step 2.2.

**Violated invariant.** The design's own lock rule (lines 263-266).

**Evidence.** The counter is written under the metadata mutex (`database.h:219-320` runs under it). The index compares it "on its next lookup", which is under the layer lock. The lock rule forbids taking the metadata mutex there. So the read is either an unsynchronised read of a plain field, which is a data race, or a metadata-mutex acquisition before every lookup, which serialises all readers behind commits and child creation (the mutex is held across storage commits at `database.h:3322-3395`). The text says neither. It also does not say that the counter is monotonic for the handle across the life of the open database; `Unit` objects are erased and re-created on some failure paths (`database.h:351`, `4400`, `4448`).

**Impact.** A data race or a hot-path global lock, depending on the implementer's reading. A counter kept on a re-created `Unit` could repeat a value. I found no path where a re-created unit had served views, so I did not construct that case.

**Required correction.** State that the counter is atomic and monotonic per handle for the life of the open database, that it is incremented in the same metadata critical section as the history swap, and that any reader pairing it with fetched history reads both in one metadata critical section (P2-1, correction 2).

**Closure test.** The step 5.1 stress test run under a thread sanitiser with re-hydration forced during lookups.

## 2. Invariant analysis

Attacks that failed.

**Deadlock.**
- Under the rule, no thread waits for the metadata mutex while holding an index lock, and re-hydration takes no index lock.
- I checked every metadata-mutex scope in `database.h` for a view read made while the mutex is held, since such a read needing absorption would self-deadlock on a non-recursive mutex (`database.h:121`). None was found.
- `capture_migration_views` (`2032-2118`) reads unit metadata from storage, not through a view.
- `changes` at `2429-2440` reads publication lists.
- The replay receiver's prepare and publish steps do not hold the mutex while they read candidate views.

**Lock taken under the metadata mutex.** About eight sites construct views with the mutex held (`database.h:152-156`, `173-202`, `762-767`, `790-797`, `2060`, `2089`). If an implementation seeds a range at construction, it takes a layer lock under the mutex. That order is still acyclic, because layer locks are never held while waiting for the mutex. No stuck state. See risks.

**Livelock under a steady writer.**
- A commit does not move a range. Only another reader's absorption or a restart does.
- Each retry of "starts again" is caused by another reader's completed step, and afterwards the retrying reader's change is inside the range, below it (direct read), or strictly closer to the high mark.
- Case 3 can move a range downward, but only once per counter increment, so two readers cannot alternate restarts.
- Bounded by the gap, which case 5 caps.

**Unbounded wait.** A lookup needing history waits on the metadata mutex for at most one in-process holder's critical section, or takes the direct path, as the text allows. Bounded.

**Missed restart without a superseded-lineage reader.** If the only readers after a re-hydration hold views captured after it, every lookup compares the counter first, the restart precedes any serve, and stale values or marks stored in the window are dropped before anyone reads them. Held. The failures in P2-1 all need a superseded-lineage participant.

**ABA and wrap.** Two re-hydrations between lookups give k+2, which differs from k. A 64-bit counter does not wrap. Unit re-creation is covered in P3-3.

**All re-hydration paths reach the counter.** `hydrate_unlocked` has two callers (`database.h:349`, `399`). Local commits, a second process's publications, read-only opens and first loads all pass through them, and the only wholesale history replacement is at line 318. Held as a single choke point.

**Fork.** The child does not use the parent's index (design lines 406-408). The counter adds nothing to that case and was not attacked further.

**M1, each construction site.** All from-parts sites listed in P3-1 pair a change with the storage of the same publication or with storage whose metadata was checked. `transaction.h:293` builds the transaction view over published base layers with pending writes and a separate staged schema; the staged view is the marked prospective view (`database.h:2830-2836`). The other producers of prospective views (`database.h:3652`, `3849`) are temporaries. I found no retained view whose mark would outlive publication of its change, so the "never cleared" failure is not reachable today.

**M1 and absorption.** A marked layer must not seed or extend a range, or a prospective change would trigger restart case 1 with the range set to an unpublished change. The design (lines 209-210) and plan 2.1 exclude the marked layer from the index entirely. Held.

**Phase ordering.** The mark lands in step 1.2. Step 2.1 carries the lock rule and the marked-layer rule. Step 2.2 carries the counter and gates the first serving steps 2.3 to 2.5. Step 3.2 carries the mark into derived-set selection. The switch is off by default until 5.6. There is no window in which the index serves before either mechanism exists.

## 3. Risks and next action

Residual risks below the finding bar:

- **Index locks at view construction.** The text forbids re-hydration from taking a layer lock but says nothing about the sites that construct views under the metadata mutex. Stating that view construction touches no index lock would keep a reader's storage fetch (held under the layer lock until step 5.1) from stalling the metadata mutex and every writer behind it.
- **Derived-set lock during phases 3 and 4.** Until step 5.1, derivations run under the derived-set lock, and a nested level-1 lookup could need absorption after a concurrent restart. The rule "an index lock is never held while acquiring the metadata mutex" should be read to include the derived-set lock, with the nested lookup taking the direct path. I found no cycle.
- **Reads now touch the metadata mutex.** Today a read on a captured view takes no database-wide lock. With the index, the first read beyond a range waits on a mutex that is held across storage commits and journal I/O in child creation and bootstrap. The direct-path fallback bounds this. It is a latency regression against the status quo, not a hang.
- **Forcing a non-incremental re-hydration in tests.** Neither document says how an Engine heap test produces one. The step 5.1 test and the P2-1 closure tests depend on it.
- **Reachability of case 3.** Still unconfirmed against the provider sources. A recorded answer in step 0.4 would settle whether P2-1's premise can occur in a shipped assembly. The correction is cheap either way.

**Next action.** NO-GO on the two mechanisms at this revision. Revise the design's "Restarting a layer" and "Storing after an unlocked fetch" text and plan steps 2.1, 2.2, 2.6 and 5.1 per P2-1. P3-1 shares that correction, since the lineage stamp can serve as the positive attestation. P3-2 and P3-3 are sentence-level. Nothing here blocks phase 0 or steps 1.3 and 1.4. Step 1.2 should wait for the revision, because it fixes the mark's polarity.
