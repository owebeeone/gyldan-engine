# READ_INDEX two mechanisms — CONSISTENCY-AXIS RE-VERDICT (round 4)

**Review object:** the publication stamp, the per-handle lineage counter and the eligibility rule that replace the round-3 "unpublished" mark (M1) and lock-order rule with a counter compared at lookup (M2), as stated in `gyldan-engine/dev-docs/READ_INDEX_DESIGN.md` and `READ_INDEX_IMPLEMENTATION_PLAN.md` (steps 0.1, 0.4, 1.2, 2.1, 2.2, 2.6, 3.2, 5.1).
**Baseline:** workspace `24235fbb41229f573bef8e81e1a0fe3dda9df4ef`; `gyldan-engine` `2fa9ff987d4e8900a9c5c3f78ad54be5a4d01e28`; design sha256 `e7930f44…5752b`; plan sha256 `0f630fd4…0a7dff`; `READ_INDEX-RemPlan-2.md` sha256 `7d7c3adf…c5b7fd`. The tuple was verified at the start and at the end of the review and did not move.
**Date:** 26 November 2026
**Axis:** Consistency — the revised mechanism against the design's other sections, the plan, and the source it must be implemented in. This reviewer replaces the round-3 Consistency reviewer and re-traced each inherited finding from the filed report.

**Verdict: GO** — 0 P0, 0 P1, 0 P2, 5 P3. All five inherited findings are closed on the revised text. The five new findings are text corrections to the two documents; none is a new architectural root cause. P3-1 to P3-3 should be corrected before step 1.2 starts, P3-4 and P3-5 before step 2.6 starts.

## Prior-finding closure table

| ID | Disposition claimed (RemPlan-2) | Verified on corrected text | Status |
|---|---|---|---|
| C3-P3-1 | Design names `receiving_source` as the route that keeps a prospective front layer, the three suffix constructions as routes that drop it, and `pinned_version` as a rebuild from parts. Step 2.6 asserts per layer. | Design lines 239-247 say this, and each claim matches the source (`migration_resolution.h:24-44`, `104-106`, `239`; `database.h:2060`, `2578`). Step 2.6 no longer asserts zero lookups at the four sites that cannot hold the layer. One clause of the replacement test is under-specified (P3-5). | Closed; residual P3-5 |
| C3-P3-2 | "The views that never use the index" removed from Schema state and from "What amending accepts"; staged-schema example reworded. | The phrase is gone from both documents (searched). Schema state lines 347-357 and plan step 3.2 now state the same condition ("eligible"). Table row at line 527 names the stamp. The staged-schema bullet (lines 248-251) matches `transaction.h:291-295` and `database.h:2827-2836`. Step 2.6 carries the closure test. | Closed |
| C3-P3-3 | Eligibility by stamp. Absorption reads history and the counter in one metadata critical section and installs under three conditions. Eligibility is checked when a schema state is computed. | Sequence A re-traced: the reader's lineage read (new) differs from the index's (old), so the lists are discarded. Sequence B re-traced: a view of the new lineage restarts the layer under its lock before a schema state exists, so the old derived set is not selected. The store rule holds because a value is only ever stored by a reader whose stamp equalled the index's lineage at lookup. The closure test this finding specified was adopted with a different hold point, which leaves two of the three conditions untested (P3-4). | Closed on text; residual P3-4 |
| C3-P3-4 | Counter is atomic, only increases, is held by the index owner, and is incremented where the history is replaced. Most callers hold the mutex; the replay receiver holds the rebuilding flag. Absorption takes the direct path while the flag is set. | Design lines 209-213 and 319-324 say this. `database.h:349` and `399` are the only two calls of `hydrate_unlocked`. `4054`, `4081`, `4124` and `4412` are `ensure_unlocked` calls with no lock (the receiver's only metadata lock is at `3995`). The counter's own race is gone. The same question now applies to the flag the correction relies on (P3-2). | Closed; residual P3-2 |
| C3-P3-5 | Steps 2.6 and 5.1 gain restart assertions; storage double named; design verification list gains the cases. | Step 2.6 asserts equality with the direct path and a restart-counter increment after a forced re-hydration with a different row. The round-3 mutation (implement the counter and never compare it) now fails that test. Design lines 556-562 list the cases. | Closed |

## Changed-range analysis

The uncommitted diff against engine HEAD was read in full. Changes inside the object:

- Design "How a view uses the index": the mark paragraph and its example list are replaced by the stamp rule, five definition bullets, and a four-bullet route list.
- Design "Restarting a layer": case 3 reworded; the single "Lock order" paragraph becomes "Lock order", "Absorbing without the lock", and "Re-hydration takes no index lock", plus a closing paragraph on lineage separation.
- Design "Schema state": two conditions instead of three, plus a paragraph on when eligibility is checked.
- Design store rule: one sentence added ("A lineage change is always a restart").
- Design "What amending accepts": one row.
- Design "Verification": one bullet added.
- Plan steps 0.1, 0.4, 1.2, 2.1, 2.2, 2.6, 3.2, 5.1. The dependency diagram and "Needs" columns are unchanged and still agree with the steps.

Leftover search: neither document contains "unpublished mark", "marked", "never use the index", "raw constructor", "next lookup" or a counter "on the unit". The only "unpublished" is the storage study's condition name in the table at line 527, which is correct.

Changes outside the object (stored-format wording, probe location, requirement line numbers) were not reviewed.

## 0. Evidence base

Read-only. Nothing was built, run or modified.

- **Documents read in full:** the design (604 lines), the plan (185 lines), `READ_INDEX-RemPlan-2.md`, `READ_INDEX-ReviewConsistency-3.md`.
- **Source read, `gyldan-engine/include/gyldan/engine`:**
  - `model_view.h:165-280`, `486-496`
  - `migration_resolution.h:15-45`, `90-126`, `232-242`
  - `transaction.h:288-297`
  - `database_history.h:232-256`, `360-380`
  - `unit_metadata.h:74-78`
  - `database.h:80-120`, `130-420`, `655-680`, `752-768`, `1005-1032`, `1063-1082`, `1160-1300`, `2003-2010`, `2055-2090`, `2500-2600`, `2820-2840`, `3085-3102`, `3138-3166`, `3260-3292`, `3326-3380`, `3430-3445`, `3680-3695`, `3925-3998`, `4040-4096`, `4122-4126`, `4200-4240`, `4336-4372`, `4400-4450`, `4500-4556`
- **Searches:** every caller of `hydrate_unlocked`, `ensure_unlocked`, `capture_unlocked`, `layers_unlocked`, `checkpoint_unlocked` and `historical`; every write to `Unit::history`, `Unit::latest` and `Unit::creation_base`; every `Publication` construction; every assignment to a `change` or `storage` member; every use of the `rebuilding` flag; every lock acquisition inside the replay receiver; uses of `ModelView` outside `gyldan-engine`; the test directory for existing storage factories.
- **Not read:** the storage libraries, `gyldan-shared`, the other migration headers in full, and the round-4 report of the other axis.

## Problem, requirement provenance, and scope

**Does the replacement answer the round-3 findings?** Yes, for the findings on this axis and for the blocking root cause both axes shared.

- The lookup-time comparison is gone. Lineage is now tested where round 3 asked: when absorption retakes the lock, and when a schema state is computed. The store rule is covered by the restart generation, and the re-trace above shows why that suffices.
- The default direction is reversed. A layer with no stamp is never indexed, so a site that rebuilds a layer from parts loses the index and not correctness. This removes the "fails open for future sites" risk round 3 recorded.
- One mechanism serves both purposes, which is simpler than the two it replaces.

**Does the stamp or the counter need a change outside `gyldan-engine`?** No.

- The stamp is a field of `ModelView<Storage>::Layer` (`model_view.h:175-179`). `Layer` is an aggregate initialised positionally at every origin site, so a trailing member with a default leaves each site compiling and unstamped. No file outside `gyldan-engine` in a repository names `ModelView` or `Layer`; the only hits are study scratch files under the workspace `dev-docs`.
- The counter is process state in the index owner, which the open database (`BasicDatabase::State`) owns. Every stamping site and the increment site are members of `State` or run with a `State` pointer.
- Nothing stored changes. `Publication` and `Unit` are private structs of `database.h`.
- P3-2's correction touches `State::rebuilding` (`database.h:128`, `4509`), also in `gyldan-engine`.

**Conclusion.** The mechanism traces to the round-3 findings and the owner's direction to review the two mechanisms. No unauthorized expansion was found.

## 1. Findings

### P3-1 — Ancestor layers stored at hydration keep their stamp, so the design's account of who reads directly after a re-hydration is incomplete

**Location.** Design "Restarting a layer", closing paragraph (lines 326-331); "Stamp" bullet (lines 214-220); "Copies" bullet (lines 225-227).

**Violated invariant.** Unstated impact. The text says "Layers stamped afterwards carry the new value" and that after the restart "a view retained from the older lineage reads directly". It implies only retained views are affected.

**Evidence.**
- Hydration builds ancestor layers once and stores them: `Publication::base` at `database.h:274` and `Unit::creation_base` at `304`, `319`. Both come from `layers_unlocked` (`206-217`), which the design names as a stamping site.
- Later views copy those stored layers: a copy-on-write child's capture (`144`), every `historical()` view (`179`), and close and replay publications (`3444`, `4094`).
- A child is re-hydrated only when its own storage generation changes (`398`), and `creation_base` is replaced only by a non-incremental hydration of the child (`319`).

**Sequence.**
1. Parent P and copy-on-write child C are loaded. C's `creation_base` holds P's layer with stamp L0 and P's storage at that time.
2. P's history is replaced by a non-incremental re-hydration. P's counter becomes L1. C is not re-hydrated.
3. A fresh capture of P carries L1 and restarts P's layer index.
4. Every fresh capture of C from then on copies the stored P layer with stamp L0. It is older than the index, so it reads directly. It also selects no derived set, because not every layer is eligible.

**Impact.** No wrong read: the stored layer reads its own storage. The cost is that every copy-on-write child and every historical view of a child loses the index on its ancestor layers, and all derived facts, until the process restarts. The design presents the bypass as temporary and limited to retained views. An implementer who sees the bypass counter rise may "refresh" the stored stamps, which would attach a new stamp to old-lineage storage and defeat the guard.

**Required correction.**
- State that stored ancestor layers (`Publication::base`, `Unit::creation_base`) keep the stamp they were built with, and that fresh views built from them read directly once the ancestor's index has restarted.
- State that a stored layer is never re-stamped; only rebuilding it from the ancestor's current history gives it a new stamp.
- Say whether that loss is accepted or whether a re-hydration should rebuild descendants' stored layers.

**Closure test.** Extend the step 2.6 re-hydration case: a copy-on-write child captured after its parent's re-hydration and restart reads equal to the direct path, with zero lookups on the parent layer.

### P3-2 — On the replay path the replacement is guarded by the rebuilding flag, and the design does not say how stamping sites and absorption honour that flag

**Location.** Design "Stamp" bullet (lines 214-220); "Absorbing without the lock" (lines 300-317); "Re-hydration takes no index lock" (lines 319-324). Plan steps 2.2 and 5.1.

**Violated invariant.** The design's pairing claim: the counter is incremented "in the same critical section as the replacement" and read "in the critical section that looks that publication up". That pairs a stamp with its storage only if both sections are the same lock.

**Evidence.**
- `rebuilding` is a plain `bool` (`database.h:128`). It is set under the metadata mutex (`3932-3944`) and cleared without it (`4509`).
- The replay receiver replaces a unit's history with no mutex (`4054` → `378` → `399` → `318`), and sets `unit->latest` five lines later (`323`).
- Two stamping sites take the mutex and do not test the flag: `historical` (`171-203`) and a capture with `Refresh::last_admitted` (`759-762`). A non-writing `check()` does not test it either (`655-679`), so `Handle::at` on a fixed handle reaches `historical` during a replay (`2512-2524`).
- The design says absorption "is not attempted" while the flag is set but not where the flag is tested.

**Sequence.**
1. A catch-up replay is running. It replaces P's history and increments P's counter at `318`.
2. Before `323`, a session thread calls `at(change)` on a fixed handle. It holds the mutex, reads the counter (new) and takes a layer from `unit->latest` or a history lookup that is mid-replacement.
3. The layer can carry the new stamp with old-lineage storage. It would restart the index and fill it from storage of the superseded lineage.

Separately: if absorption tests the flag before taking the mutex, a receiver can start between the test and the fetch, and the fetch reads `unit->history` while it is mutated. If it tests the flag inside the critical section, the logic is sound, but the read still races with the unlocked clear at `4509`.

**Impact.** The interleaving in step 2 is already an unsynchronised read of `Unit` state in the baseline, so the stamp adds no wrong result under a threading model in which the baseline is defined. That is why this is P3. The defect is that the design claims "entries from two lineages are never mixed" on a path where its stated pairing does not hold, and plan step 5.1 requires a thread-sanitiser run with a concurrent catch-up replay that will report the flag as written.

**Required correction.**
- State that the flag is tested inside the metadata critical section that fetches history.
- State that a stamping site running under the mutex leaves the layer unstamped while the flag is set. The replay thread's own stamping is unaffected.
- State how the flag is synchronised for step 5.1: made atomic, or cleared under the mutex (`database.h:128`, `4509`, in `gyldan-engine`).

**Closure test.** The step 5.1 sanitiser case with a reader that absorbs while the receiver finishes, plus an assertion that a view produced by `historical` during a replay has unstamped layers.

### P3-3 — The design says plan step 1.2 lists every stamping site; the plan lists none, and several sites are left to the implementer

**Location.** Design line 220 ("Plan step 1.2 lists every site"). Plan step 1.2 ("Record every stamping site in `dev-docs`").

**Violated invariant.** A cross-reference must point at what it says is there. Step 1.2 must be implementable without guessing.

**Evidence.** The design cites two sites by line and one by description. Sites it does not settle:

| Site | Change and storage from one publication? | Counter readable in the lookup's critical section? | Design says |
|---|---|---|---|
| `database.h:196`, `historical` by version | Yes | Yes, under the mutex | Not cited (range `171-180` stops short) |
| `database.h:214` via `274`, checkpoint ancestors | Yes | Yes on mutex paths; flag only on replay | Described, no line |
| `database.h:214` via `304`, `creation_base` | Yes | Same | Not covered: this is a unit's birth layers, not "a checkpoint's ancestor layers" |
| `database.h:4092`, replay close | Yes | No mutex; flag only | Silent |
| `database_history.h:242`, `250` via `database.h:3092-3100` | Yes | No: the lookup returns a publication under the mutex and the layer is assembled after it is released | Silent |

**Sequence.** The implementer of step 1.2 opens the plan for the list the design promises and finds an instruction to write it. For `database_history.h:242` the design's rule gives "no stamp" unless the lookup's return type is changed to carry one. That choice decides whether history and tracked-selection views use the index at all, which bears on open question 1 and step 6.1.

**Impact.** No wrong read in either direction, because an unstamped layer is safe. The consequence is an undetermined result for step 1.2 and for the bypass counter, and a benchmark assertion (step 0.1) that cannot detect a missed hydration site because the benchmark builds its database in-process and never passes through `hydrate_unlocked`.

**Required correction.**
- Either put the site table in the design or plan, or change line 220 to say step 1.2 records them.
- Give `layers_unlocked` by line and say it covers both `274` and `304`.
- Decide `196`, `4092` and the history lookup explicitly.

**Closure test.** Step 2.6: a database reopened from storage (so layers come from hydration), asserting that a copy-on-write child's ancestor layers and a `historical` view's base layers are served.

### P3-4 — No named test exercises the two lineage conditions on installing absorbed lists

**Location.** Plan step 5.1. Design "Verification", stamp and lineage cases (lines 560-562). Design "Absorbing without the lock", second and third conditions (lines 306-307).

**Violated invariant.** Each condition the mechanism depends on carries a test. C3-P3-3's closure test specified the hold point "between releasing the layer lock and obtaining history".

**Evidence.** The revised test holds the reader "between its history fetch and its retake". At that point the reader has already read the old lineage value. The test then needs a second reader to restart the layer, and the discard is caused by the first condition (restart generation).

**Sequence.** Implement absorption with the generation check only, omitting the counter read and both lineage comparisons.
1. Step 2.6 passes: its re-hydration case reads at one change and needs no absorption across the re-hydration.
2. Step 5.1 passes: the generation changed.
3. In use, a reader stamped L0 releases the lock; the history is replaced; the reader fetches lists from the new history; the generation is unchanged; new-lineage marks are appended to old-lineage entries. This is round 3's sequence A.

**Impact.** The conditions that close the round-3 blocking sequence can be absent with every plan test green.

**Required correction.** Add to step 5.1 and to the design's list a case with the hold point before the history fetch: hold a reader after it releases the layer lock, force the re-hydration, release the reader with no second reader, and assert that nothing was installed, the range is unchanged, and the read equals the direct path.

**Closure test.** That case.

### P3-5 — The `receiving_source` test's "hits for its stamped layers" is vacuous unless the fixture has a middle layer, which the plan does not say

**Location.** Plan step 2.6, `receiving_source` clause. Design lines 239-247.

**Violated invariant.** A test must be satisfiable as written.

**Evidence.** `receiving_source` (`migration_resolution.h:96-107`) builds its tail with `pinned_version`, whose layers are unstamped under the design's own rule. It returns that view unchanged when it is as deep as the frontier (`99-100`). Otherwise the result is the frontier's front layers followed by the pinned tail.

| Frontier | Anchor | Result | Stamped layers |
|---|---|---|---|
| child (prospective), root | root | child unstamped, root pinned | none |
| any depth | same depth | pinned view returned | none, and no prospective layer |
| child (prospective), parent, root | root only | child unstamped, parent stamped, root pinned | parent |

**Sequence.** A two-layer fixture, the obvious one, yields no stamped layer. The assertion either holds vacuously or fails, depending on how it is written.

**Impact.** The test can pass without showing that a stamped layer is served beside an unstamped one in the same view, which is the property C3-P3-1 asked to be shown.

**Required correction.** State that the fixture is at least three layers deep with an anchor at least two layers shorter than the frontier, and that the test asserts zero lookups on the pinned tail as well as on the prospective front.

**Closure test.** The corrected step 2.6 case.

## 2. Invariant analysis

Attacks that failed:

- **Every line citation in the revised paragraphs.** `model_view.h:248-266`, `253`, `488-494`; `migration_resolution.h:24-44`, `104-106`, `239`; `database.h:136-141`, `171-180`, `317-319`, `228-320`, `349`, `399`, `2003-2010`, `2060`, `2080-2088`, `2578`, `4054`, `4081`, `4124`, `4412`; `database.h:84`; `unit_metadata.h:76`. Each points at the code described.
- **Capture and checkpoint lookup pair a change with its storage.** `141` and `178` take both from one `Publication`. Every local publishing path sets `publication->storage` from the commit before installing it (`1224-1225`, `3160-3162`, `3370-3377`, `4354-4359`). The ordinary commit's failure path does not install the publication (`1228-1272`). The one exception, a root creation of uncertain durability (`3289`), is at change 0, which the root rule excludes.
- **Stamp and storage stay paired on mutex paths.** The increment (`318`) and `unit->latest` (`323`) are in one critical section, and `layers_unlocked` reads ancestors only, whose counters and histories are already current (`393-395`).
- **No other assignment to a layer's change or storage exists.** `model_view.h:253` is the only one. `migration_resolution.h:121` assigns to a `LayerChange` coordinate, not a `Layer`.
- **Suffix constructions keep stamps; `pinned_version` yields none.** Confirmed at the cited lines. The suffix test is reachable through the public `ancestor()` handle call (`2561-2579`).
- **"Held by the index owner" against where the owner lives.** The open database owns it; all stamping and increment sites have the `State`. `prospective_publication` only clears, and needs no owner.
- **Initial lineage of a layer index is not stated.** Starting at zero, adopting the first stamp, or reading the counter at creation are all safe; none admits a layer whose storage differs from the index's.
- **Sections against each other.** Structure, Absorbing transactions, Restarting a layer, Schema state, the store rule, the "What amending accepts" row, Verification, and plan steps 2.1, 2.2 and 3.2 state the same rule in the same terms. "Locks" now refers to a paragraph that covers both index locks.
- **The storage double.** `BasicDatabase` is a template over its factory and the tests already supply their own (`tests/database_test.cpp`). A double whose `latest()` has a chain that does not reach the admitted generation is buildable. It must control generation numbers itself, or `230` or `398` will take the incremental or no-op branch.
- **Prospective change read after publication; layer built from parts; staged-schema case.** Each is satisfiable through public constructors and calls.

## 3. Risks and next action

Residual risks below the finding bar:

- **The switch.** "While off, the index absorbs nothing and holds nothing" sits beside a counter "held by the index owner for the life of the open database". If the increment or stamping were gated on the switch, a re-hydration while off would leave old and new layers with equal stamps. The design's wording is unconditional; one sentence saying so would remove the doubt.
- **Step 0.1's assertion has no owning step.** The benchmark is built in phase 0 and asserts index service "once the index exists". No later step adds it.
- **Per-layer counters.** Step 2.6 relies on them; step 1.3 and the design's Control bullet say only "counters".
- **Provenance line.** Both documents' headers cite the round-1 plan and the round-2 verdict but not `READ_INDEX-RemPlan-2.md`.
- **Absorbing-transactions bullets** still say "the first view of a layer sets the range" without "eligible"; the Structure rule governs, so no ambiguity was constructed.
- **"What was not tested"** does not mention re-hydration or stamps. It describes the probe, which had neither.
- The lock-scope scan of round 3 was not repeated; transitive callees under the metadata mutex remain untraced.

**Next action.** GO. The lane owner may accept the revised mechanism on this axis. The five findings are corrections to the two documents, with no code involved.
