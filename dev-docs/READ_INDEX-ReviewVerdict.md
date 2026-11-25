# Read index design and plan review verdict

26 November 2026. Target `main` for GyldanDB alpha.

**Accepted as a design and plan at the revision below after both reviewers
reported GO.** This accepts `READ_INDEX_DESIGN.md` and
`READ_INDEX_IMPLEMENTATION_PLAN.md` as documents only. It authorises no
implementation, and it does not decide D1 (amending ENG-48 and ENG-73), which
remains the owner's.

The documents are uncommitted, so each revision is identified by SHA-256.
Baseline: workspace root `f73f0531f92e085e5653386cdc2402b9b80227b6`,
`gyldan-engine` `5fe303c84f01839328d90dc72ebe8705488189ae`.

| Revision | Design sha256 | Plan sha256 | Consistency | Safety |
| --- | --- | --- | --- | --- |
| 1 | `74b18045…d1e551ea` | `f4b1beab…f90b319d` | [NO-GO](READ_INDEX-ReviewConsistency.md) | [NO-GO](READ_INDEX-ReviewSafety.md) |
| 2 | `5232c1a1…71d82045` | `5d90160b…d47f5a88` | [GO](READ_INDEX-ReviewConsistency-2.md) | [GO](READ_INDEX-ReviewSafety-2.md) |

Full hashes of the accepted revision:

- design `5232c1a190ee679433f647009677db781a465f2b7d9b218596a2751f71d82045`
- plan `5d90160b650ae58c0e373cb9ffd5680e1f4ef6e6488a137eefe790d6f47f5a88`

One remediation round was used. All blocking findings closed in
[one revision](READ_INDEX-RemPlan.md). Neither reviewer identified a new
architectural root cause in round 2.

## What the reviewers found independently

Both axes, blind to each other, found the two most serious defects in
revision 1:

- Root bootstrap publishes empty change lists by requirement, so the design's
  completeness property was false for it and built-ins could read as absent.
- The schema epoch was defined for a layer read below its absorbed range, so a
  copy-on-write child or an older version could be served a later schema.

Both also found that the evidence overstated what was compared, that the plan
never stated the switch's default, that the memory bound did not cover touch
marks, and that the ENG-48 decision was presented without the storage study's
cache conditions.

Safety alone found that a value fetched outside the lock could be stored into
a restarted layer. Consistency alone found that several figures had no
retained output behind them and that the plan's benchmark could not be built
inside the stated scope.

## Corrections applied after acceptance

The owner asked for the open findings below to be corrected. They were applied
to both documents on 26 November 2026, after the GO verdicts. **These edits
were not reviewed.** Neither reviewer has seen the current text.

Current revision (revision 3):

- design `b959d43719dfb6e512f0edebac77f58f17f30e0324782437482b50601372fc40`
- plan `e515e949def735ae55b758ca33327ce15f7e5058a2ea6034b2f157a35b0f18ff`

Every finding in the table and every item in the list under it was applied as
described. Two points go beyond a wording change and deserve a reader's
attention:

- The exclusion from the index is now stated on the layer, with an
  "unpublished" mark that view construction preserves (S2-P3-5).
- Re-hydration is signalled to the index by a lineage counter on the unit, so
  that no layer lock is taken under the metadata mutex (S2-P3-4).

One citation differs from the reviewer's: the single-property lookup is cited
as `schema.h:419-430`, the whole function, where the report gave `422-429`.

## D1 decided and the requirements amended

On 26 November 2026 the owner decided D1: amend. ENG-48 and ENG-73 in
`REQUIREMENTS.md`, the clauses that restate or test ENG-48, `DESIGN.md` and
the `schema.h` header comment were amended. The design's clause table and
its line citations, and the plan's D1 section, were updated to match.
**Neither the amendment nor these edits were reviewed.** Plan step 1.1 called
for the review loop; the owner decided it is not necessary for the amendment.

Current revision (revision 4):

- design `e9dffe32f66e074399d6ad510669a07fc61a7b441e1ac9c6f0db95c5aa88f7a9`
- plan `13a9b6599eb202c2a10e3cf8a7db0b8953f1b42e34deb3d8d1233e6d37652b1d`

The workspace root's `requirements-coverage.md` was left as it is: its ENG-48
row quotes only the requirement's first line, which did not change.

## Review of the two unreviewed mechanisms (rounds 3 and 4)

At the owner's direction the two mechanisms added after acceptance, the
"unpublished" mark and the re-hydration counter, were reviewed on 26 November
2026.

| Round | Object | Consistency | Safety |
| --- | --- | --- | --- |
| 3 | the mark and the counter compared at lookup | [GO](READ_INDEX-ReviewConsistency-3.md), five P3 | [NO-GO](READ_INDEX-ReviewSafety-3.md), one P2 and three P3 |
| 4 | the publication stamp that replaced both ([remediation](READ_INDEX-RemPlan-2.md)) | [GO](READ_INDEX-ReviewConsistency-4.md), five P3 | [NO-GO](READ_INDEX-ReviewSafety-4.md), one P2 and three P3 |

Round 4 was done by fresh reviewers, because the round-3 reviewers' sessions
ended before they could re-verdict. Each re-traced the round-3 findings on its
axis and reported all of them closed as filed. Neither reported a new
architectural root cause.

The round-4 blocking finding (S4-P2-1) is that a stamp, or an absorber's
lineage reading, can be paired with a publication of the other lineage on the
catch-up replay path, which replaces history under the rebuilding flag without
the metadata mutex. The Safety reviewer pre-committed to GO on a revision
that resolves it as specified.

**The round-4 findings were corrected in one revision
([READ_INDEX-RemPlan-3.md](READ_INDEX-RemPlan-3.md)), and the owner decided
that a re-verdict is not necessary because the remedy is well understood.**
The Safety axis therefore has no GO on the current text. The corrections to
the round-4 findings are unreviewed.

Current revision (revision 6):

- design `47a8ec1469cfdca624ad83ca1fbb8c3fd35d392f8331862289b91eac86cee8fd`
- plan `915cb3539d9e7d77b3ec0594d02220eeeefe4fa39068e8bced305ddd7765e1ac`

This revision also carries the owner's statement that stored-format changes
are allowed and alpha compatibility is not required, the location of the
probe files, and the amendment of ENG-10. None of those was reviewed.

Still unconfirmed after four rounds: whether any storage provider can replace
a live unit's history with one that differs from it. Plan step 0.4 records
the answer.

## Open findings at acceptance

All are P3. None blocked. They were open in revision 2 and are corrected in
revision 3, above.

| ID | Finding | Correction | Needed before |
| --- | --- | --- | --- |
| C2-P3-1 | Open question 6 leaves open an outcome the Exactness rule decides: a single-property lookup must never fail where the direct path succeeds. No step owns the question. | State the rule under Exactness; reduce the question to cost; add a damaged-sibling case to step 3.6. | Phase 3 |
| C2-P3-2 | Step 5.5 has no way to turn the switch on for suites it may not edit. Step 5.4's cross-process tests have no stated home. Step 1.1 amends a file in the workspace root. Phase 2 lacks an edge from step 1.3. No step adds the derived-set lock. | Name the override mechanism and its step; state where the cross-process tests live; widen the scope list or mark the line a follow-up; add the edge; add the lock to step 3.2. | Step 1.1 for the scope line; phase 5 for the rest |
| C2-P3-3 | Four evidence wordings do not match the files: fifteen compared rows, not sixteen; one read is 97.97%, not 98% or more; "does not depend on the size of the answer" is not measured; two explanations are inferences. | Correct the four statements. | No gate |
| S2-P3-4 | Lock order between the index locks and the database metadata mutex is not stated. Restart case 3 and "the history lookup waits" can deadlock together. | An index lock is never held while acquiring the metadata mutex; case 3 is signalled without taking a layer lock under it. | Phase 2 |
| S2-P3-5 | The views that never use the index are listed by derivation route. Views are also built from another view's layers through the raw constructor (`migration_resolution.h:44`, `104-106`, `239`; `database.h:2060`, `2578`). No wrong read is reachable today. | State the rule on the layer: a layer is indexed only if its storage is the publication of its (handle, change). | Step 1.2 |

Also noted, below the finding bar:

- The design cites `model_view.h:454-460` for appending pending creations.
  The lines are 488-494.
- Any failure during absorption should restart the layer and never be raised
  to the reader. The text implies it and should say it.
- The paused-reader test in step 2.6 is vacuous until step 5.1 moves fetches
  outside the lock, so it should be named in step 5.1 too.
- The switch is exposed to Python from phase 1. The plan should say it is for
  tests and benchmarks until step 5.6.
- If step 0.4 finds an operation whose incompleteness cannot be recognised
  without a stored-format change, that outcome returns to the owner.
- Phase acceptance now rests on a synthetic Engine benchmark. The viewer
  result (about 44 s to about 1.2 s) is re-established only by step 6.5, on a
  separate go-ahead.
- The evidence files are in a session scratchpad that is not durable.

## Qualification

The review was of documents. Nothing was built or run by the reviewers. The
lane owner re-ran three probe configurations between rounds so that every
figure in the design's Evidence section has a retained output file; the
probe itself is not in any repository.
