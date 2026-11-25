# READ_INDEX two mechanisms — SAFETY-AXIS RE-VERDICT (round 4)

**Review object:** the single mechanism that replaces round 3's M1 and M2: a positive publication stamp on a layer, a per-handle atomic lineage counter held by the index owner, and the eligibility rule (equal stamp eligible, newer stamp restarts, older or absent stamp reads directly). It is stated in `gyldan-engine/dev-docs/READ_INDEX_DESIGN.md` (sha256 `e7930f44efb89d39291db99a23d8a0cc8d1534fef682b6e6d8299204d335752b`) and `gyldan-engine/dev-docs/READ_INDEX_IMPLEMENTATION_PLAN.md` (sha256 `0f630fd4de80b91cf0add89ed3354e1a66933bcd71b39d277094a72e200a7dff`), with dispositions in `gyldan-engine/dev-docs/READ_INDEX-RemPlan-2.md` (sha256 `7d7c3adfa5dbb293ba79fc6ea57e2255439b1ca535d294434dceae1e97c5b7fd`).

**Baseline:** workspace root `/Volumes/projects/limbo/gyldan-wz` HEAD `24235fbb41229f573bef8e81e1a0fe3dda9df4ef`; `gyldan-engine` HEAD `2fa9ff987d4e8900a9c5c3f78ad54be5a4d01e28` plus the three uncommitted documents above. Both HEADs and all three hashes were verified at the start and again at the end and did not move. Nothing was written, built or run.

**Date:** 26 November 2026

**Axis:** Safety: what the text permits to go wrong. Independent, adversarial, read-only. Fresh reviewer replacing the round-3 Safety reviewer. The other axis's round-4 report was not seen.

**Verdict: NO-GO** — 0 P0, 0 P1, 1 P2, 3 P3. No new architectural root cause. All four round-3 counterexample sets were re-traced: P2-1 is closed for every sequence as originally filed, and the open P2 is a narrower residual of the same class, on the one path the design itself says does not hold the metadata mutex. I pre-commit to GO on a revision that resolves P2-1 below as specified. The three P3 findings do not block.

---

## Prior-finding closure table

| ID | Disposition claimed | Verified on corrected text | Status |
|---|---|---|---|
| S3-P2-1 sequence A (retained view) | Eligibility by stamp; a superseded-lineage view reads directly after the restart | `V_old` carries stamp k. Before any k+1 layer arrives the index is synchronised to k and holds only lineage-1 values, which is `V_old`'s own storage. `V_new` (stamp k+1) restarts the index (case 3), and it refills from lineage 2. `V_old` is then older and reads directly. A late store by `V_old` is refused by the generation rule (design 432-436). Both orders give the direct-path value. | **Closed** |
| S3-P2-1 sequence A′ (stand-in first generation) | Same rule | `V_old` at r-1 has stamp k. Once `V_new` at r has restarted the index it can neither seed nor be served. Before that, the index holds lineage-1 marks only. The two never share a range. | **Closed** |
| S3-P2-1 sequence B (in-flight absorption) | History and counter read in one metadata critical section; three install conditions | Fetch before the re-hydration reads (lineage-1 lists, k). If a k+1 layer restarts the index meanwhile, the generation condition fails. If only old-stamped readers look up, there is no restart and lineage-1 lists go into a lineage-1 index, which is correct. Fetch after the re-hydration reads k+1, which differs from the index's k, and is discarded. No install of old lists into a new index, where the re-hydration holds the mutex. | **Closed** where re-hydration holds the metadata mutex. Residual on the replay path: P2-1 below. |
| S3-P2-1 sequence C (storage ahead of the unit) | Layers built from separately opened storage carry no stamp | `migration_participant_storage_unlocked` (`database.h:1974-1986`) feeds only the from-parts sites at `2010` and `2086`. Neither is a stamping site under the rule, so those layers read directly. | **Closed** |
| S3-P3-1 (unsafe default) | No stamp, no index | From-parts half: a new construction site compiles with no stamp and reads directly. Closed. Assign-on-a-copy half of the original sequence ("a second `layer.change = ...` on a copy"): a copy keeps its stamp, and the only protection is a prose obligation (design 225-227). | **Partly closed.** Residual filed as P3-3. |
| S3-P3-2 (test asserts zero lookups where lookups are required) | Per-layer assertions; `receiving_source` only; suffix views asserted served; published prospective change asserted served | Step 2.6 now asserts zero lookups only for the unstamped layer, hits for stamped layers, service for suffix views and service after publication. `pinned_version` is no longer required to be served (it is unstamped by rule, `migration_resolution.h:24-44`). Satisfiable on a correct implementation, and whole-view tainting would now fail the test. | **Closed** |
| S3-P3-3 (how the counter is read) | Atomic, only increasing, held by the index owner for the life of the open database; lookups never read it; stamping and absorption read it in a metadata critical section | The data race on the counter and the hot-path lock are both gone. The counter survives `Unit` re-creation because the index owner holds it. | **Closed** as raised. The pairing of counter with publication on the replay path is P2-1 below. |

## Changed-range analysis

The design diff against `gyldan-engine` HEAD is 181 lines; the plan diff is 20.

- **In scope and reviewed:**
  - Design 205-257: the stamp rule, the counter, the eligibility rule and the routes.
  - Design 279-331: restart case 3, lock order, absorbing without the lock, re-hydration.
  - Design 347-357: selection conditions.
  - Design 432-439: the store rule.
  - Design 527: the row under "What amending accepts".
  - Design 556-562: stamp and lineage cases.
  - Plan steps 0.1, 0.4, 1.2, 2.1, 2.2, 2.6, 3.2, 5.1.
- **Out of scope and not reviewed:**
  - The stored-format wording (design 11-14, 393-400; plan 10-12).
  - The amendment rows for ENG-48, ENG-73 and ENG-10.
  - The `read-index-probe` directory.
- **Regressions checked:**
  - The round-2 deadlock stays closed. No index lock is held while taking the metadata mutex, re-hydration takes no index lock, and a lookup under a derived-set lock that needs history reads directly.
  - A missed restart, once a risk of the counter-at-lookup design, no longer exists. The index needs no notification, because a layer that could be mis-served is ineligible by its own stamp.

## 0. Evidence base

All paths are under `/Volumes/projects/limbo/gyldan-wz/`.

Read in full:
- `gyldan-engine/dev-docs/READ_INDEX_DESIGN.md` (604 lines)
- `gyldan-engine/dev-docs/READ_INDEX_IMPLEMENTATION_PLAN.md` (185 lines)
- `gyldan-engine/dev-docs/READ_INDEX-RemPlan-2.md`
- `gyldan-engine/dev-docs/READ_INDEX-ReviewSafety-3.md`

Read in part: `gyldan-engine/dev-docs/REQUIREMENTS.md` 205-217 (ENG-39) and 938-947 (its test), and `gyldan-engine/dev-docs/DESIGN.md` 306-316 (rebuilding current state).

Engine sources read, in `gyldan-engine/include/gyldan/engine/`:
- `model_view.h` 165-270: `Layer` is a public aggregate (174-178); `class_schema`, `committed`; `prospective_publication` assigns `layers.front().change` on a copy (253).
- `database.h`:
  - 55-135, 136-425: capture, historical, `layers_unlocked`, `hydrate_unlocked`, load, ensure, refresh.
  - 585-612, 655-680, 725-812, 852-866.
  - 1000-1032: install.
  - 1286-1300.
  - 1968-1986, 1994-2015, 2028-2092.
  - 2498-2552: `closure`, `at`.
  - 2574-2580, 2826-2838.
  - 3060-3104, 3318-3345.
  - 3920-4130, 4225-4262, 4290-4560: the replay receiver.
- `database_history.h` 228-256; `migration_resolution.h` 10-46, 100-107, 236-240; `transaction.h` 286-296.

Searches across `gyldan-engine/include`:
- every use of `rebuilding`;
- every acquisition of the metadata mutex;
- every caller of `hydrate_unlocked`, `refresh_unlocked`, `load_unlocked`, `historical`, `capture`, `capture_unlocked`, `layers_unlocked` and `checkpoint_unlocked`;
- every write to `unit->history`, `unit->latest` and `creation_base`;
- every `units.erase` and `units.emplace`;
- every layer built from parts;
- every assignment to a `.change`, `.storage` or `.handle` field.

Not examined:
- The storage provider libraries and the assemblies (reference only). Two things therefore stay unconfirmed: whether a provider can produce a non-incremental re-hydration of a live unit whose rows differ (as in rounds 1 to 3), and whether an assembly's rebuild barrier excludes session calls during a catch-up replay. P2-1 states its dependence on both.
- The bodies of `migration.h`, `migration_merge.h`, `migration_read.h` and `migration_publication.h`.

## Problem, requirement provenance, and scope

- **Problem.** Round 3 showed that a counter compared at lookup restarts the index but binds nothing to a lineage: not a retained layer's storage, not history fetched outside the lock, not storage opened ahead of the unit. It also showed the negative mark failed open.
- **Provenance.** ENG-48 as amended: a read answered from the index "returns what the same read of the store would return", and the index is filled "only from published storage at a published change". The owner directed that the two mechanisms be reviewed; round 3 returned NO-GO and specified this correction.
- **Necessity.** One attestation on the layer is the smallest thing that answers both P2-1 and P3-1. The alternatives were weighed in round 3: a storage-metadata check at admission, or the counter alone. Neither binds a layer to a lineage. The stamp is necessary.
- **Sufficiency.** Sufficient for sequences A, A′, B and C wherever the counter increment and the stamp are both made under the metadata mutex. Not sufficient on the catch-up replay path, where the design itself says the replacement runs without the mutex (P2-1).
- **Scope.** The change is:
  - a field on `ModelView::Layer` (used only inside `gyldan-engine`);
  - a counter on the index owner;
  - an increment in `hydrate_unlocked`;
  - a storage double in `gyldan-engine/tests`.

  Nothing outside the authorised components. Step 0.4's added record is documentation in `dev-docs`.
- **Blast radius.** With the switch off nothing is held or consulted. The stamp and counter exist from step 1.2 but are inert until step 2.1. A missing or stale stamp falls back to today's read path.

**Conclusion.** No unauthorised expansion and no unsupported prerequisite. The mechanism is the one round 3 required, and it closes the filed counterexamples. One path remains where a stamp can be paired with the wrong storage.

## 1. Findings

### [P2-1] On the catch-up replay path a stamp, or an absorber's lineage reading, can be paired with a publication of the other lineage, because that path replaces history without the metadata mutex and the text excludes only absorption from it

Not a new architectural root cause. It is the residual of S3-P2-1 and S3-P3-3 on one path, and it is text-fixable.

**Location.**
- `READ_INDEX_DESIGN.md` 214-217: "the counter is read in the critical section that looks that publication up".
- `READ_INDEX_DESIGN.md` 209-213: "in the same critical section as the replacement".
- `READ_INDEX_DESIGN.md` 316-324: the rebuilding flag and "The counter is atomic for that reason".
- Plan steps 1.2 and 2.2, and the step 5.1 sanitiser run.

**Violated invariant.** The design's own stamp rule: a layer receives a stamp only where "its change and its storage are taken together from one publication" of the lineage the stamp names. Through that, ENG-48's exactness.

**Root cause.** The stamp's soundness rests on mutual exclusion between the thread that pairs a publication with a counter value and the thread that replaces the history. The design concedes that the replay receiver reaches the replacement "under the rebuilding flag without the mutex", and answers with an atomic counter. An atomic counter removes the data race on the counter. It does not make the pair (publication looked up, counter read) atomic. The text protects absorption with a flag rule and has no equivalent rule for stamping. It also does not say that the absorber reads the flag inside its critical section.

**Confirmed in source.**
- The receiver sets `rebuilding` under the mutex in its constructor (`database.h:3932-3944`) and then works without it. Its calls to `state_->historical` (`4065`, `4101`, `4423`) take the mutex themselves, so the receiver cannot be holding it around `ensure_unlocked` (`4054`, `4081`, `4124`, `4412`). That call can reach `refresh_unlocked(parent)` (`378`) and `hydrate_unlocked`, hence line 318.
- Inside `hydrate_unlocked` the history is replaced at 318 and `unit->latest` at 322.
- Stamping sites that other threads may run during a rebuild, under the mutex and with no `rebuilding` check:
  - `at(change)` and `at(version)` on a fixed handle use `Refresh::last_admitted` (`2512-2550`) and go to `State::historical` (`171-202`), which does not test the flag.
  - `fail_session(..., last_admitted)` (`861`) goes to `read_unlocked` and `capture_unlocked` (`759-762`), where the flag is tested only for `Refresh::current`.
- ENG-39 (`REQUIREMENTS.md:209-217`) keeps previously retained immutable views readable while rebuilding.

**Interleaving 1, stamp from capture (either order of increment and replace).** Lineage 1 holds "a" at (H, 14); lineage 2 holds "b".
1. The replay thread, in `hydrate_unlocked` for H, increments the counter to k+1 and replaces the history (318). It has not yet reached line 322.
2. A session thread under the mutex runs `capture_unlocked(H, last_admitted)`. It reads `unit->latest`, still the lineage-1 publication, and the counter k+1. The layer is (H, 14, lineage-1 storage, stamp k+1).
3. That layer's first lookup restarts H's index to k+1 and keeps "a" for the segment containing 14.
4. A view captured after the rebuild, with a true stamp k+1 over lineage-2 storage, is served "a". The direct path returns "b".

**Interleaving 2, stamp from `historical`.**
- If the increment precedes the replacement, a lookup between them yields lineage-1 storage with stamp k+1, with the same result as above.
- If the replacement precedes the increment, a lookup between them yields lineage-2 storage with stamp k. It is eligible in an index still synchronised to k and filled from lineage 1, and is served "a".

No ordering of the two statements is safe against a reader that is not excluded.

**Interleaving 3, absorber.** If the flag is tested before the absorber's critical section, the receiver can be constructed between the test and the fetch. The absorber can then read lineage-2 lists and counter k (replace before increment). All three install conditions hold, and lineage-2 marks are appended to a lineage-1 index.

**Reachability, stated plainly.**
- It needs a catch-up replay that re-hydrates a previously hydrated unit non-incrementally with differing rows. That is the same premise as round 3's P2-1, unconfirmed for four rounds, and one the design treats as real.
- It needs a session thread stamping during the rebuild. The engine code permits this; whether an assembly's barrier prevents it is not visible from `gyldan-engine`.
- In that interleaving today's code already reads `unit->history` and `unit->latest` under the mutex while the receiver writes them without it. Today the consequence is confined to the one view that raced. With the index it becomes a wrong value served to every later reader of that layer, with no error and no restart.
- The design cites the replay path as the reason the counter is atomic, so it means the mechanism to hold there. As written it does not.

**Impact.** Silent, persistent wrong committed reads with the switch on, in the event the lineage mechanism exists for.

**Required correction (text only).**
1. A layer is stamped while the rebuilding flag is set only by the replay receiver's own thread. Any other stamping site reads the flag inside the metadata critical section in which it looks the publication up, and issues no stamp while it is set. The receiver's own `historical` calls stay stamped, so children created by a replay keep stamped ancestor layers.
2. The absorber reads the rebuilding flag inside the same metadata critical section in which it reads history and the counter.
3. State the order on the replacing side: the counter is incremented before the history is replaced, and `unit->latest` is replaced in the same uninterrupted region. This is not sufficient by itself; it bounds the damage if rule 1 is ever missed.
4. Plan steps 1.2 and 2.2 carry rules 1 and 2.

**Closure and regression tests.** In step 5.1:
- Pause a catch-up replay inside a forced non-incremental re-hydration, between the history replacement and the replacement of `latest`.
- From a second thread, call `at(change)` on a fixed handle of the same unit and force a `last_admitted` capture.
- Assert both resulting front layers are unstamped (zero lookups by the per-layer counter).
- Assert that after the rebuild a fresh view equals the direct path.
- The same pause with a reader beyond the range asserts no lists were installed.

### [P3-1] A superseded-lineage layer beyond the range pays a metadata critical section and a discarded history fetch on every lookup, for as long as no newer-stamped layer reaches that index

**Location.** `READ_INDEX_DESIGN.md` 300-311 ("If any condition fails, the fetched lists are discarded and the read takes the direct path for that call") and 326-329; plan step 2.1.

**Violated invariant.** The design's own position that a non-indexed read costs what it costs today. RemPlan-2 records one consequence only: "the first read beyond a layer's range now waits on the metadata mutex". Here it is every read.

**Sequence.**
1. The process retains two fixed views of H from lineage k: one at change 14, which seeded the range [14,14], and one at change 16.
2. H is re-hydrated non-incrementally and the counter becomes k+1. The trigger produces no view that is then read. For example, `closure()` refreshes under the mutex and captures nothing (`database.h:2501-2506`), or a writer or child operation refreshes the parent.
3. Each lookup through the view at 16 proceeds as follows:
   - the stamp k equals the index's lineage k, so the layer is eligible;
   - 16 is above the range, so absorption is attempted;
   - the layer lock is released, the metadata mutex taken, and lists for 15 and 16 read from the new history, which with lazy history reads storage (`database.h:86-94`);
   - the counter reads k+1, which is not the index's lineage;
   - the lists are discarded and the read takes the direct path.
4. The next lookup repeats this. The index's lineage, range and generation are unchanged, so nothing ends the loop until a k+1 layer makes a lookup on H's index.

**Impact.**
- Reads through a retained view become slower than today, by one mutex acquisition and up to a gap's worth of list reads per lookup. One property reading makes about 29 lookups.
- They also queue behind every holder of the metadata mutex, which is held across storage commits (`database.h:3322-3395`).
- No wrong value. No counter names the state.

**Required correction.** When the lineage read in the critical section is newer than the index's, the absorber restarts the index with an empty range and adopts the lineage it read. The reading layer is then older and is ineligible without touching the mutex. It must not seed the range, because its storage is of the old lineage.

**Closure test.** In step 2.6, after the forced re-hydration and before any fresh view is read, make N lookups through a retained view above the range. Assert the count of metadata critical sections entered by absorption is at most one, and that each result equals the direct path.

### [P3-2] Stored ancestor layers keep the stamp of the ancestor lineage they were built under, so they are permanently unindexed after an ancestor's lineage changes; the text does not say so and no test exercises the route

**Location.** `READ_INDEX_DESIGN.md` 217-220 ("and so is the place hydration builds a checkpoint's ancestor layers") and 255-257; plan steps 0.1, 2.6 and 5.1.

**Violated invariant.** None for correctness: the behaviour the rule yields is the safe one. The defects are an unreported, permanent loss of the index, and a coverage gap on the one route where a wrong implementation gives a wrong read.

**Evidence.**
- A copy-on-write child's ancestor layers come from `unit->creation_base` (`database.h:143-145`). A historical view's come from `point->base` (`179`).
- Both vectors are built once, by `layers_unlocked` during hydration (`274`, `304`) or by copying a captured view at creation (`3338`, `4077`, `4428`).
- An incremental re-hydration of the child never rebuilds them (`303`, `315-320`).
- After the parent is re-hydrated to lineage k+1, those stored layers still hold lineage-k parent storage with stamp k.

**Consequence 1, permanent and silent.** From then on, every view of every copy-on-write descendant, and every `at(change)` view of any child published earlier, reads its ancestor layers directly and selects no derived set (design 234-235), for the life of the process. Only the aggregate bypass counter moves. The step 0.1 assertion covers "an ordinary captured view" only.

**Consequence 2, untested wrong-read route.** The design's phrase "the capture of a handle's current state" is a stamping site. An implementer could read it as stamping every layer `capture_unlocked` returns, at capture time. That gives old parent storage a new stamp: a child view is served lineage-2 values for storage that holds lineage 1, or fills the new index with lineage-1 values. The rule's wording forbids it (copies keep their stamp), but the step 2.6 re-hydration test reads only "a retained view and a fresh view" of the re-hydrated handle itself. It would pass.

**Required correction.**
1. State under "Copies" that ancestor layers stored in a checkpoint's base or a unit's creation base keep the stamp they were built with. A stamping site stamps only the layer whose publication it looks up, and never the ancestors it copies.
2. State the consequence: such layers read directly after an ancestor's lineage changes, until the descendant itself is re-hydrated non-incrementally. Either accept it explicitly or give a bypass counter split by reason (no stamp, older stamp, below range).
3. Add to the step 2.6 re-hydration case, with parent row "a" in lineage 1 and "b" in lineage 2 at the same change:
   - a copy-on-write child created before the forced re-hydration of its parent;
   - a fresh capture of the child, and `child.at(earlier change)`, read after a fresh parent view has filled the parent's index;
   - assert each equals the direct path, and that the parent layer of the child view shows zero hits.

**Closure test.** The step 2.6 addition in item 3.

### [P3-3] Residual of S3-P3-1: an assignment to a stamped copy's change or storage keeps the stamp, and only a sentence prevents it

**Location.** `READ_INDEX_DESIGN.md` 225-227 ("and so must any other assignment to a layer's change or storage"); plan step 1.2, which names `prospective_publication` only; step 2.6.

**Violated invariant.** Design 205-207: "its default is the safe one".

**Evidence.**
- `Layer` is a public aggregate with mutable members (`model_view.h:174-178`).
- The one existing producer of an unpublished layer works by copying a published layer and assigning its change (`model_view.h:253`).
- Copying copies the stamp.

**Sequence.** A later change adds a second assign-on-a-copy, the pattern round 3 named. The layer compiles, keeps a stamp equal to the index's lineage, is eligible, and files the previous change's storage under the new change number for every later reader. No such second site exists today, so no wrong read is reachable now.

**Impact.** For this half of the original counterexample, a future omission still fails as a silent wrong read. The step 2.6 test "a layer built from parts ... with a change one above its storage" exercises the from-parts half only.

**Required correction.** Make the default structural. Either of:
- a stamped layer's handle, change and storage cannot be assigned, and the stamp can be set only through the constructor used at stamping sites;
- renaming goes through one helper that returns an unstamped layer, and `prospective_publication` uses it.

Step 1.2 should say which.

**Closure test.** In step 2.6, copy a stamped layer in the test and change its change number by the only means the type then allows. Assert the result is unstamped and has zero lookups.

## 2. Invariant analysis

Attacks that failed.

**A stamp naming the wrong lineage, with the mutex held.**
- Every stamping site the design names takes change and storage from one `Publication` object (`database.h:141`, `178`, `196`, `214`). Hydration, capture and historical lookup all hold the metadata mutex outside the replay path.
- The order of increment and replacement is then unobservable.
- An exception in `hydrate_unlocked` before line 318 leaves both the history and the counter unchanged.

**Child-stored ancestor layers versus the parent's lineage.** They carry the parent's counter value as of the lookup, and their storage comes from the parent's history at that moment. The claim the stamp makes stays true after the parent moves on. See P3-2 for the cost.

**Equal stamps for different lineages.**
- The counter belongs to the index owner, so erasing and re-creating a `Unit` (`database.h:351`) does not reset it, and a reload passes line 318 and increments it.
- Units created in-process (`3274-3281`, `3367-3374`, `4315-4368`, `4438-4445`) build history by appending. The failure paths that erase them (`3287`, `3382`, `4400`, `4448`) run before any handle on the unit exists, so no stamped layer of a discarded unit escapes.
- A second database owner has its own index owner, counters and views.
- Two re-hydrations between lookups give k+2. A 64-bit counter does not wrap.

**Stuck or thrashing states.**
- An older stamp never restarts anything, and an index's lineage only rises. Alternating old-lineage and new-lineage views therefore causes exactly one restart per counter increment.
- An index synchronised to a lineage that no newer layer reaches keeps serving its own lineage's layers from their own storage, which is correct.
- The only degraded stuck state found is P3-1.

**Absorbing without the lock, mutex-held re-hydration.**
- Re-ran reader A absorbing, reader B looking up, a writer committing and a re-hydration, in all orders of A's fetch against the re-hydration and B's stamp (old or new). Lists are installed only when the lineage they were read under equals both the index's lineage and A's stamp, with the generation unchanged.
- A commit moves neither lineage nor generation.
- No deadlock: A holds no index lock while waiting for the mutex, re-hydration takes no index lock, and a lookup under a derived-set lock never asks for history.
- No starvation: a failed condition ends in the direct path for that call, with no retry loop.

**Store after an unlocked fetch.** A lineage change reaches an index only as a restart, so the generation check covers it (design 432-436). A superseded reader's late value is returned and not kept.

**Derived sets.**
- A schema state includes each layer's restart generation, and a layer index's lineage is constant within one generation.
- A new-lineage view performs the restart while its state is computed, so its state differs from every state stored under the old lineage.
- A derived fact is kept only if every generation in its state is unchanged.
- An old-lineage view that selected its set before the restart keeps a set that holds only its own lineage's facts and receives no more.
- No route found by which a new-lineage view selects an old set.

**Phase ordering.**
- The stamp and counter land in step 1.2.
- Eligibility and the install conditions land in step 2.1; the newer-stamp restart and the rebuilding rule in step 2.2.
- The first serving steps (2.3 to 2.5) need 2.2. Derived-set selection (3.2) carries eligibility.
- The switch is off until 5.6. There is no window in which the index serves before the stamp exists.

**Tests, steps 2.6 and 5.1.**
- Satisfiable as written.
- The storage double must present a latest generation whose chain does not reach the unit's current one, with an unchanged unit definition, or `hydrate_unlocked` throws at `database.h:250-251`. That is feasible.
- They detect sequences A and B and the derived-set case.
- They do not detect P2-1, P3-1, or the copied-ancestor route in P3-2.

## 3. Risks and next action

Residual risks below the finding bar:

- **Switch off and on.** "Switching it off drops every layer's entries" does not say the restart generation survives. If a re-enabled layer index restarts its generation at a value an in-flight reader still holds, the store rule could keep a value fetched under the earlier lineage. Stating that generations only increase for the life of the open database closes it.
- **The initial lineage of a new layer index.** It is not stated. Every reading I tried (adopt the first eligible layer's stamp, or start at the lowest value) is safe, so this is wording only.
- **The `rebuilding` flag is a plain `bool`.** It is cleared without the mutex at `database.h:4509`, and a reader's test of it under the step 5.1 sanitiser run will report that race in existing code. The plan should expect to make the flag atomic or clear it under the mutex.
- **Lookups during a rebuild.** A lookup above the range must enter the metadata mutex to learn that the flag is set, on every call until the rebuild ends. Bounded by the rebuild.
- **Reachability of case 3.** Still unconfirmed against the provider sources. Step 0.4 now records it, and P2-1 and P3-1 both turn on the answer.
- **Step 1.2's site list.** It is deferred to implementation ("Record every stamping site in `dev-docs`"). The default makes an omission cost speed only, and the step 0.1 assertion catches the ordinary capture.

**Next action.** NO-GO on the revised mechanism at this revision, for P2-1 only. The correction is a few sentences: in the design's stamp rule and "Re-hydration takes no index lock" paragraph, and in plan steps 1.2, 2.2 and 5.1. P3-1, P3-2 and P3-3 are sentence-level, and each adds one assertion to step 2.6. Nothing here blocks phase 0 or steps 1.3 and 1.4. Step 1.2 should wait for the revision, because P2-1 and P3-3 both fix how and where a stamp may be issued.
