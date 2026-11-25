# READ_INDEX remediation plan, round 1

26 November 2026. Dispositions for the findings in
[READ_INDEX-ReviewConsistency.md](READ_INDEX-ReviewConsistency.md) and
[READ_INDEX-ReviewSafety.md](READ_INDEX-ReviewSafety.md) against
`READ_INDEX_DESIGN.md` and `READ_INDEX_IMPLEMENTATION_PLAN.md`.

Reviewed object:

- `READ_INDEX_DESIGN.md`, sha256 `74b180456a416b048bda45b93ea30efd8a15bc8487e68eeb9cdd0339d1e551ea`
- `READ_INDEX_IMPLEMENTATION_PLAN.md`, sha256 `f4b1beaba5816e64ec850fbbb4614a848b71d4dd406e51ddfac67354e90b319d`

Both verdicts were NO-GO: Consistency with four P2 and five P3 findings, Safety
with four P2 and three P3. All findings are accepted. None is disputed. They
are corrected in one revision of the two documents.

Finding IDs are prefixed C (Consistency) and S (Safety).

## Blind convergence

Both reviewers found these independently:

| Root cause | Consistency | Safety |
|---|---|---|
| Root bootstrap publishes empty change lists, so the completeness property is false for it | C-P2-1 | S-P2-2 |
| Schema epoch is defined for a layer read below its absorbed range | C-P2-2 | S-P2-1 |
| "Identical in every phase" is not true of the tracked-selection phase | C-P2-3 (f) | S-P3-3 |
| The plan never states the switch's default and serves reads before the protecting steps | C-P3-5 (f) | S-P2-4 |
| The memory bound does not cover touch marks | C-P3-4 | S-P3-1 |
| The ENG-48 decision is presented without the storage study's conditions | C-P3-1, C-P3-2 | S-P3-2 |

## Blocking findings

| ID | Disposition | Closure test |
|---|---|---|
| C-P2-1, S-P2-2 | Property 2 is restated as a property to be established. Bootstrap is named as a known exception, with source lines. A root layer's absorbed range never includes change 0, and a root view at change 0 reads directly. Absorption recognises an incomplete publication from the publication itself and restarts the layer. The operation list gains root creation and bootstrap, child registration and close. Plan step 0.4 gates phase 2; a new step implements the recognition rule before any read is served; the two-order root test is in step 2.5. | The design names the exception and the reader-side rule. The plan has the implementing step before any serving step, and lists the "root change 0, then change 1" case in both orders. |
| C-P2-2, S-P2-1 | A view selects a derived set only when every one of its layers is inside that layer's absorbed range and it has no pending writes, staged schema or unpublished change. The epoch is defined only for changes inside the range. The schema state includes each layer's restart generation. Plan steps 3.2 and 3.6 carry the rule and the test. | The design defines the epoch only inside the range. Steps 3.2 and 3.6 include the copy-on-write child and older-version cases, with a forced restart. |
| S-P2-3 | Each layer index has a restart generation. A value fetched outside the lock is kept only if the generation is unchanged and the reader's change is still inside the range. The same rule is stated for derived facts. The Purpose no longer says the index is never rebuilt. A deterministic interleaving test is in the plan. | The design states the rule for both levels. The plan has the pause, restart, resume test. |
| S-P2-4, C-P3-5 (f) | The switch is off by default until the phase 5 milestone is accepted. Phases 2 to 4 ship with it off. A disabled index absorbs nothing and holds nothing. Per-layer locking and the restart generation move into phase 2. Step 0.4 gates phase 2. | Each phase states the default. The plan has a step that turns the default on, after the suites and the untested operations. |
| C-P2-3 | Every figure is tied to a named, retained result file and mode. The per-call breakdown and the binding-level runs are re-run so their output is retained. The 1.2 s row is labelled as layer index, derived facts and concept members together. Level 2 alone and phase 3 alone are listed as unmeasured. The `handle.create` row and its 75 derived computations are reported and explained. "Identical" is restricted to the compared sections. | Every figure in the Evidence section and in the plan's expectations is found in a cited file under a cited mode. |
| C-P2-4 | The two scope sections are made identical. `gyldan-shared-py` may be changed for the switch and counters only. Step 0.1 becomes an Engine-level benchmark in `gyldan-engine` on a synthetic catalog; reproducing the viewer figures is a separately authorised follow-up. The plan says it authorises no phase by itself. | One scope list in both documents; every step's files fall inside it; step 0.1 names its location and fixture. |

## Non-blocking findings, corrected in the same revision

| ID | Disposition |
|---|---|
| C-P3-1 | Every clause that states or tests ENG-48 is listed with its disposition. ENG-10, ENG-14, ENG-44, ENG-70 and ENG-122 are discussed. D1 covers ENG-73. The alternative's measured and unmeasured figures are stated. |
| C-P3-2, S-P3-2 | A "Relation to the storage study" section gives a disposition for items 1.6, 1.9, 1.11 and 3.7 and decisions D1, D5, D6 and D7, and lists how the index departs from the study's section 5 conditions. |
| C-P3-3 | (a) Absorption reads each created instance's row to learn its concept. (b) Property 1 is restated for model rows. (c) The per-concept listing keeps pending creations after committed layers. (d) Key listings carry tombstones and the unkeyed entry. (e) The Purpose is reworded. (f) Thread use is stated as an open Core decision. (g) Classification uses the engine's exact identity test. |
| C-P3-4, S-P3-1 | The bound covers values, touch marks and derived sets. Exceeding it, or a gap above a stated size, restarts the layer. The ENG-70 reading is recorded. |
| C-P3-5 (a to e, g, h) | The dependency diagram is redrawn from step inputs. Step 1.3 follows 1.2. D1 gates step 1.1 only. Open question 5 gets a step. Step 6.1 is bounded. `has_slots` and `has_own_slots` are removed from step 2.4. |
| S-P3-3 | Covered by C-P2-3. The tracked advance after a real rename is listed as untested. |

## Risks raised below the finding bar, also addressed

- The prospective-view exclusion is stated to survive `committed()`,
  `class_schema()` and copies, and to cover a staged schema.
- Non-incremental re-hydration of a unit's history restarts that layer.
- Read-only opens, fork and a disabled index are described.
- The history lookup must not report "unavailable" merely because a lock is
  contended.
- The "microseconds" claim is removed from the Purpose.

## Re-verdict

The same two reviewers re-verdict the revised documents with this plan and the
revised hashes. The revision changes no decision the operator made and adds no
new mechanism beyond the restart generation and the incomplete-publication
rule, both of which the findings required.
