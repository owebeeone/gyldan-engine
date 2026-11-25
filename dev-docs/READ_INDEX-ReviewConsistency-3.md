# READ_INDEX two mechanisms — CONSISTENCY-AXIS REVIEW (round 3)

**Review object:** the "unpublished" layer mark (M1) and the lock-order rule with the lineage counter (M2), as stated in `gyldan-engine/dev-docs/READ_INDEX_DESIGN.md` and `READ_INDEX_IMPLEMENTATION_PLAN.md`.
**Baseline:** workspace `24235fbb41229f573bef8e81e1a0fe3dda9df4ef`; `gyldan-engine` `2fa9ff987d4e8900a9c5c3f78ad54be5a4d01e28`; design sha256 `612e6b53…8bae3`; plan sha256 `1b6337f1…7878`. The tuple was verified at the start and at the end of the review and did not move.
**Date:** 26 November 2026
**Axis:** Consistency — the two mechanisms against the design's other sections, the plan, and the source they must be implemented in.

**Verdict: GO** — 0 P0, 0 P1, 0 P2, 5 P3. All five are corrections to the text. C3-P3-1 and C3-P3-2 should be corrected before step 1.2 starts; C3-P3-3 to C3-P3-5 before step 2.1 starts.

## 0. Evidence base

Read-only. Nothing was built, run or modified.

- **Documents read in full:** the design (533 lines) and the plan (185 lines) at the hashes above.
- **Prior-round inputs:** `READ_INDEX-ReviewSafety-2.md` (findings P3-4 and P3-5, the closure table, section 2 and section 3), `READ_INDEX-ReviewVerdict.md` (revision notes and the open-findings table), and the re-hydration passages in `READ_INDEX-ReviewSafety.md` and `READ_INDEX-RemPlan.md`.
- **Source read, `gyldan-engine/include/gyldan/engine`:**
  - `model_view.h:171-275`, `476-507`
  - `migration_resolution.h:12-45`, `95-107`, `228-245`
  - `transaction.h:291-296`
  - `database_history.h:238-254`
  - `database.h:80-135`, `136-216`, `219-414`, `1060-1130`, `1974-2125`, `2560-2584`, `2668-2764`, `2820-2840`, `3120-3212`, `3318-3398`, `3555-3660`, `3838-3856`, `3926-4084`, `4404-4414`, `4500-4512`
  - `unit_metadata.h:70-80`
- **Searches:**
  - every construction of a `Layer` or a `ModelView` across the engine headers;
  - every assignment to a layer's `change`;
  - every acquisition of the database `metadata` mutex (47 sites), with each lock scope scanned for model reads through a view;
  - every caller of `hydrate_unlocked`, `refresh_unlocked`, `load_unlocked` and `ensure_unlocked`.
- **Not read:** the other migration headers in full, the storage libraries, and `gyldan-shared`. The lock-scope scan covered direct scopes, not every transitive callee.
- **Diff check:** the uncommitted diff against the engine HEAD touches only the out-of-scope wording (stored-format allowance and probe location). Both mechanisms' text is identical to the committed revision.

## Problem, requirement provenance, and scope

**M1 answers S2-P3-5.** The design excluded views from the index by listing the routes that derive them. The engine also builds views from another view's layers through the raw constructor, which was not on the list. The finding asked for the rule to be stated on the layer and offered two remedies: a mark that construction preserves, or checking the layer's change against its storage's own metadata when a view is given an index owner.

- **Necessity:** some layer-level statement is needed. The mark is one of the two remedies the finding itself allowed.
- **Simpler alternative:** the metadata check needs no new field and cannot be lost when a layer is rebuilt from parts. Three existing sites already perform that comparison (`migration_resolution.h:28-34`, `database.h:2003-2010`, `2080-2086`). The design does not say why the mark was preferred. This is a choice, not a defect.
- **Scope:** `Layer` is `ModelView<Storage>::Layer` at `model_view.h:175-179`, in `gyldan-engine`. No reference-only component is touched.

**M2 answers S2-P3-4.** Restart case 3 would take a layer lock while the metadata mutex is held, while a reader holding the layer lock waits for the metadata mutex. The finding asked for one ordering rule and for case 3 to be signalled without a layer lock under the metadata mutex.

- **Necessity of the lock-order rule:** needed. It alone breaks the cycle, because no thread then waits for the metadata mutex while holding an index lock.
- **Necessity of the lineage counter:** not required by the deadlock. Under the first rule, re-hydration could take the layer lock under the metadata mutex and restart at once. The design's "so it must not take a layer lock" does not follow from the rule before it. The counter is still an allowed choice and is what the finding suggested. Its cost is that the restart is deferred, which opens the gap in C3-P3-3.
- **Scope:** "the unit" is `BasicDatabase::Unit` at `database.h:97-115`, a private struct in `gyldan-engine`. `unit_metadata.h` holds stored descriptors and needs no change. No stored format and no reference-only repository is touched.

**Conclusion.** Both mechanisms trace to the two round-2 findings and to the owner's instruction to correct them. Neither needs work outside `gyldan-engine`. No unauthorized expansion was found.

## 1. Findings

### C3-P3-1 — Four of the five cited raw-construction sites cannot produce a view with a marked layer, so the design's examples are wrong and the step 2.6 test cannot be met as written

**Location.** Design "How a view uses the index", second example bullet (lines 216-218). Plan step 2.6, last clause.

**Violated invariant.** The design's own rule: the mark is on the layer, and a view "does not use the index for that layer". The plan's test must be satisfiable.

**Evidence.** `prospective_publication` changes only the front layer (`model_view.h:252-253`). Site by site:

| Site | What it does | Can the result hold a marked layer? |
|---|---|---|
| `migration_resolution.h:44` (`pinned_version`) | Rebuilds every layer from parts, taking only `.storage` from the frontier and walking back until `metadata.change == needed.change` (lines 27-35). It throws if the storage is older than the requested change (lines 30-31). | No. Every layer is a publication by construction. |
| `migration_resolution.h:239` | Passes the view itself for the first layer, otherwise builds from a suffix that drops the front. | No, for the constructed views. |
| `database.h:2060` | Suffix starting at `layers.begin() + 1`. | No. |
| `database.h:2578` | Suffix; the branch is reached only when `from != begin`. | No. |
| `migration_resolution.h:104-106` (`receiving_source`) | Copies the frontier's front layers. | Yes. This is the only one. |

**Sequence.**
1. Implement the rule as the design states it: a per-layer mark, and unmarked layers are indexed.
2. Write the step 2.6 test for `database.h:2060` from a prospective view. The constructed ancestor view has only published layers and performs index lookups. "Zero index lookups" fails.
3. For `pinned_version` the test either throws `migration_dependency_missing` or yields published layers that are indexed.
4. The sites at `database.h:2060` and `2578` take their input from `session_->read_unlocked(...).committed()`, a fixed handle, or `current()`. A test cannot hand them a prospective view without changing engine code.

**Impact.** The implementer of step 2.6 must either taint the whole view, which contradicts "for that layer" and removes the index from ancestor layers of every migration capture, or drop four of the five cases without saying so. The example list also tells a reader that five sites carry the hazard when one does.

**Required correction.**
- Design: name `receiving_source` as the raw-constructor route that keeps a prospective front layer. Describe the other four as routes that drop or rebuild that layer and are therefore indexed.
- Plan 2.6: assert zero index lookups **on the marked layer** for a view built by `receiving_source` from a prospective view. For a suffix site, assert that the ancestor layers are served from the index.

**Closure test.** The corrected step 2.6 test, with a per-layer bypass counter (the design's "bypasses"), not a per-view total.

### C3-P3-2 — The design still refers to "the views that never use the index", a class the layer rule no longer defines, and lists a staged-schema view as having a marked layer when it does not

**Location.** Design "Schema state", third selection condition (line 292). "What amending accepts", third table row (line 463). "How a view uses the index", third example (line 219).

**Violated invariant.** Internal consistency: one statement of which views and layers are excluded.

**Evidence.**
- The Structure section now says "A view with a marked layer does not use the index **for that layer** and selects no derived set". There is no longer a set of views that never use the index. A prospective view still uses it for its ancestor layers.
- Line 292 makes derived-set selection depend on membership of that undefined set. Plan step 3.2 states the condition correctly ("marked unpublished"), so plan and design say different things.
- A staged-schema view is built at `transaction.h:291-295` as `View(base_.layers(), …).with_staged_schema(staged_schema_)`. Its own layers are the transaction base's published layers. The prospective view is the inner one held in `staged_schema_` (`database.h:2830-2836`), which `class_schema()` returns by copy. The outer view has no layer "that names a change its storage does not hold".

**Sequence.**
1. Step 2.1 implements "a marked layer is never indexed". A transaction view with a staged schema has no marked layer, so its layers are indexed, which is correct.
2. A reader of line 219 concludes the opposite and marks every layer of such a view.
3. The two implementations give different counter values for the same reads. Line 292 gives no way to decide which is meant.

**Impact.** No wrong read: the staged-schema exclusion from derived sets is stated separately and correctly. The consequence is an ambiguous controlling document for steps 1.2, 2.1 and 3.2, and test expectations that depend on which reading was taken.

**Required correction.**
- Line 292: replace with "none of its layers is marked unpublished".
- Line 463: replace the protection with "the unpublished mark on a layer".
- Line 219: either remove the staged-schema example, or reword it to say the view held as a staged schema is a prospective view and is marked, while the view that carries it keeps indexed layers and selects no derived set.

**Closure test.** A step 2.6 case: a transaction view with a staged schema reads a slot from a published layer and is served by the index; `class_schema()` of the same view performs no lookup on its front layer.

### C3-P3-3 — The lineage counter is compared only at the start of a layer lookup, so the guards that depend on the restart generation do not see a re-hydration until later

**Location.** Design "Restarting a layer": the restart definition, case 3, the "Lock order" paragraph and the paragraph after it (lines 249-272). "Storing after an unlocked fetch" (lines 369-375). "Schema state" (lines 285-294).

**Violated invariant.** Case 3 says the restart "happens when" a unit's history is replaced. Every other protection in the design is keyed on the restart generation or the range: the store rule, the "if the range moved meanwhile it starts again" rule, and the schema-state tuple. With the counter the generation does not change at re-hydration. It changes at "its next lookup".

**Sequence A, absorption across a re-hydration.**
1. Layer H has range [10, 15] and recorded lineage L0. Reader R, with a view at (H, 18) captured earlier, starts a lookup. The counter matches. R needs changes 16 to 18 and releases the layer lock.
2. Another thread refreshes H. The chain no longer reaches the admitted generation, so `unit->history` is replaced (`database.h:317-319`) and the counter becomes L1.
3. R takes the metadata mutex and reads changes 16 to 18 from the new history. R retakes the layer lock. The range has not moved, so R does not start again. The generation is unchanged.
4. R appends the new lineage's touch marks to entries read from the old lineage and completes its lookup against them.

**Sequence B, derived set.** After step 2 and before any layer lookup on H, a view captured from the new lineage at a change inside [10, 15] computes its schema state. The generation is still the old one. It selects and hits the old lineage's derived set. A derived hit makes no level-1 lookup, so nothing compares the counter.

**Impact.** Case 3 exists because exactness across a replaced history "rests on replay determinism (ENG-21), not on property 1" (round-1 Safety, section 3). If the two lineages agree, neither sequence returns a wrong value. If they can differ, sequence A is wrong for one lookup and sequence B until the next level-1 lookup on H. Whether any provider produces a divergent replacement for a live unit is unconfirmed, as in round 2, which is why this is P3. The text is inconsistent either way: case 3 promises a restart at replacement and the mechanism delivers it later.

**Required correction.** State that a lineage change counts as a generation change at every point where the generation or the range is tested:
- when absorption retakes the layer lock, compared against a counter value read together with the history;
- when a fetched value or a derived fact is stored;
- when a view's schema state is computed.

A simpler equivalent: re-hydration increments the layer's restart generation itself, as an atomic, and the layer drops its entries when it next sees the new value.

**Closure test.** In step 5.1: hold a reader between releasing the layer lock and obtaining history, force a non-incremental re-hydration, release the reader, and assert it restarts and appends no marks. Then assert that a view captured after the re-hydration does not hit a derived set stored before it.

### C3-P3-4 — "Re-hydration runs with the metadata mutex held" is not true of every caller, and the counter's own synchronisation is not stated

**Location.** Design "Restarting a layer", last paragraph (lines 269-272). Plan step 2.2.

**Violated invariant.** A citation must say what the design says it does. The reader's side must be free of a data race as the text states it.

**Evidence.**
- `database.h:349` and `399` are the two calls of `hydrate_unlocked`, as cited.
- Most callers hold `metadata`: `152`, `173`, `185`, `1096`, `2503`, `2591`, `3182`, `3310`, `3404`, `3418`, `3559`, `4524`, `4537`.
- The replay receiver does not. `prepare` and `initialize_required_unit` call `ensure_unlocked` at `database.h:4054`, `4081`, `4124` and `4412` with no lock. Exclusion there is by the `rebuilding` flag, which is set under the mutex at `3944` and cleared without it at `4509`. `ensure_unlocked` reaches `refresh_unlocked(parent)` at `378` and so `hydrate_unlocked` at `399`.
- Every field of `Unit` (`database.h:97-115`) is a plain member guarded by that mutex or by the flag. The only atomics in the file are `Session::closed` and `Session::stale` (`647-648`).
- The design says the layer index "compares that counter on its next lookup". A lookup holds no metadata mutex, and the lock-order rule discourages taking one per lookup.
- A view carries only a handle identity, and `units` is itself guarded by the metadata mutex (`2573-2574`). The design does not say how a layer index reaches its unit's counter.

**Sequence.** Step 2.2 adds `std::uint64_t lineage` to `Unit`, in the style of its neighbours, incremented at `database.h:318`. A reader thread compares it during a lookup while a refresh thread increments it under the mutex. That is an unsynchronised read and write of a plain object. On the replay path the writer holds no mutex either.

**Impact.** A data race as written, or a metadata-mutex acquisition on every lookup if the implementer avoids the race the obvious way. That mutex is held across storage commits in child creation and bootstrap (`database.h:3322-3395`, `3182-3209`).

**Required correction.**
- State that the counter is atomic and is incremented at the point the history is replaced, whichever lock or flag protects that path.
- State that the layer index holds a reference to it from the time the index is created.
- Correct the sentence to "runs with the metadata mutex held, or under the rebuilding flag during catch-up replay".
- State what absorption does while `rebuilding` is set: take the direct path.

**Closure test.** The step 5.1 stress test run under a thread sanitizer, with one thread forcing re-hydration while readers look up. Add a catch-up replay case that opens a child whose parent needs refreshing, with a reader holding a retained view of the parent.

### C3-P3-5 — No step tests that a re-hydration restarts the layer

**Location.** Plan steps 2.2, 2.6 and 5.1. Design "Verification", targeted cases.

**Violated invariant.** Each mechanism carries a test for what it does.

**Evidence.**
- Step 2.2 implements the counter.
- Step 2.6 lists no re-hydration case.
- Step 5.1's test "asserts both complete", which is a liveness assertion.
- The design's targeted cases do not mention re-hydration or the unpublished mark.

**Sequence.** Implement the counter and never compare it. Every listed test passes: 2.6 has no case, and 5.1 completes because neither thread blocks.

**Impact.** Restart case 3 can be absent or broken with all plan tests green. Forcing a non-incremental re-hydration also needs a storage whose chain no longer reaches the admitted generation. No engine test does that today, and round 2 could not confirm that any provider does. The plan does not say the test must supply a storage double for it.

**Required correction.**
- Add to step 2.6: after a forced non-incremental re-hydration, the next lookup increments the restart counter, and the read equals the direct path.
- Say in step 2.6 or 5.1 that the test supplies a storage double in `gyldan-engine/tests` to force it.
- Add both mechanisms' cases to the design's targeted list.

**Closure test.** The added step 2.6 case.

## 2. Invariant analysis

Attacks that failed:

- **M1 selects exactly the right layers today.** The only place a layer's change is set apart from its storage is `model_view.h:253`. Every other origin site pairs the change with the storage's own publication: `database.h:141`, `178`, `196`, `214`, `2010`, `2086`, `4092`; `database_history.h:242`, `250`; `migration_resolution.h:34`. `migration_participant_storage_unlocked` returns a published `latest()` (`database.h:1974-1988`). Held.
- **The mark survives copying.** `Layer` is an aggregate copied by value. `committed()`, `class_schema()`, `project_slots`, `project_instance`, `transaction.h:293`, `receiving_source` and the suffix constructors all copy `Layer` objects. A fourth member with a default initialiser compiles at every positional three-field site and leaves those layers unmarked, which is correct at each of them. Held. The one rebuild-from-parts site that reads another view's layer (`pinned_version`) verifies the change against the storage, so losing the mark there is right.
- **Who sets the mark.** The design names one setter by example (`model_view.h:248-266`), and that is the only one the source has. Sufficient for step 1.2.
- **A prospective call that names the current change.** `database.h:3652` passes `before`, the destination's current change. That layer's storage is the publication of its change. Marked or not, the result is correct: pending writes are consulted first and are never indexed, and `committed()` of it is a published view.
- **Plan step 3.2 against the Structure section.** Both say a marked layer selects no derived set. Held. The design's own Schema state wording is C3-P3-2.
- **A leftover sentence requiring an index lock while obtaining history.** None was found. "Absorbing transactions", "Catching up", "Locks" and plan steps 2.1 and 2.2 are consistent with the rule. The store rule's "marks are appended only above the absorbed high" still holds when absorption drops and retakes the lock.
- **A model read through a view on a thread that already holds the metadata mutex.** This would self-deadlock when absorption asks for history. I scanned all 47 lock scopes in `database.h` and found view construction under the mutex (`152-156`, `173-203`, `766-767`, `791-793`, `804-814`, `2032-2125`) but no model read. Held on the scopes read. It follows that absorption must happen at lookup and not at view construction; the design's wording is lookup-oriented but "the first view of a layer sets the range" does not say when.
- **Lock order during phases 3 and 4.** Derivations run under the derived-set lock until step 5.1 and call level 1, which may need history after a concurrent restart. The rule's own escape ("or the read takes the direct path for that call") makes this satisfiable. Held.
- **Citations in the two mechanisms' paragraphs.** `model_view.h:248-266`; `migration_resolution.h:44`, `104-106`, `239`; `database.h:2060`, `2578`; `database.h:228-320`; `database.h:349`, `399`. All point at the code described. Completeness of the last pair is C3-P3-4.
- **Plan ordering.** Step 1.2 (mark) precedes 2.1 (never indexed), then 2.6 (test) and 3.2 (derived set). Step 2.1 (lock rule) precedes 2.2 (counter) and 5.1 (test). The "Needs" columns and the diagram agree. Held.
- **Scope.** Neither mechanism reaches a reference-only component or a stored format. Held.

## 3. Risks and next action

Residual risks below the finding bar:

- **Old-lineage views after a restart.** A layer names a handle and a change, not a lineage. A view retained from before a re-hydration can, after the restart, store values from its old storage into the new range, and views of the new lineage would then be served them. This predates the counter: it was the same with the eager restart accepted in round 2. It matters only if lineages can differ at the same change. It should be settled with the question round 2 left open, whether any provider produces a divergent replacement.
- **The mark fails open for future sites.** A new site that rebuilds a layer from a marked layer's parts loses the mark without a compile error. The design says the layer rule removes the dependence on future sites; with a mark it narrows that dependence but does not remove it. The storage-metadata check, the other remedy round 2 offered, would remove it.
- **Lock order between a derived-set lock and a layer lock is not stated.** "Locks" says the order "is given under Restarting a layer", which covers only the metadata mutex. No path needs layer-then-derived, so no deadlock was constructed.
- **Transitive callees under the metadata mutex were not all traced**, and the other migration headers were not read in full.

**Next action.** GO. The lane owner may accept the two mechanisms. All five findings are text corrections to the two documents, with no code involved.
