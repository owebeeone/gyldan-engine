# READ_INDEX remediation plan, round 4

26 November 2026. Dispositions for the findings in
[READ_INDEX-ReviewConsistency-4.md](READ_INDEX-ReviewConsistency-4.md) and
[READ_INDEX-ReviewSafety-4.md](READ_INDEX-ReviewSafety-4.md). The review
covered the publication stamp, the per-handle lineage counter and the
eligibility rule, which replaced the two mechanisms reviewed in round 3.

Reviewed object:

- `READ_INDEX_DESIGN.md`, sha256 `e7930f44efb89d39291db99a23d8a0cc8d1534fef682b6e6d8299204d335752b`
- `READ_INDEX_IMPLEMENTATION_PLAN.md`, sha256 `0f630fd4de80b91cf0add89ed3354e1a66933bcd71b39d277094a72e200a7dff`

Verdicts: Consistency GO with five P3 findings; Safety NO-GO with one P2 and
three P3. Every round-3 finding was reported closed as filed. Neither
reviewer reported a new architectural root cause. All findings are accepted.
None is disputed. They are corrected in one revision of the two documents.

This is the second remediation of the two mechanisms. The loop allows no
third.

Finding IDs are prefixed C4 (Consistency) and S4 (Safety).

## Blind convergence

| Root cause | Consistency | Safety |
|---|---|---|
| On the catch-up replay path the history is replaced under the rebuilding flag without the metadata mutex, and the text does not say how stamping and absorption honour that flag | C4-P3-2 | S4-P2-1 |
| Ancestor layers stored at hydration keep their stamp, so descendants lose the index after an ancestor's re-hydration; unstated and untested | C4-P3-1 | S4-P3-2 |

## Blocking finding

| ID | Disposition | Closure test |
|---|---|---|
| S4-P2-1, C4-P3-2 | The four corrections the Safety report specifies. (1) While the rebuilding flag is set, a stamping site on any thread other than the replay receiver's issues no stamp, and it reads the flag inside the metadata critical section that looks the publication up. (2) The absorber reads the flag in the same critical section as the history and the counter, and installs nothing if it was set. (3) On the replacing side the counter is incremented first, then the history, then the unit's latest publication, in one uninterrupted region. (4) Plan steps 1.2, 2.1 and 2.2 carry these. The flag is made atomic. | Step 5.1: pause a catch-up replay inside a forced re-hydration between replacing the history and replacing the latest publication; from a second thread call `at` on a fixed handle and force a last-admitted capture; both front layers are unstamped; a reader beyond the range installs nothing; after the rebuild a fresh view equals the direct path. |

## Non-blocking findings, corrected in the same revision

| ID | Disposition |
|---|---|
| S4-P3-1 | An absorber that reads a lineage newer than the index's restarts the index with an empty range, and the index adopts that lineage. The reading layer is then older, does not seed the range, and reads directly without entering the metadata mutex. Restart case 3 says so. Step 2.6 asserts at most one metadata critical section over many lookups. |
| S4-P3-2, C4-P3-1 | The design states that stored ancestor layers keep their stamp and are never re-stamped, that a stamping site stamps only the layer it looks up, and that the resulting loss of the index in descendants is accepted. The bypass counter is kept by reason. Step 2.6 adds the copy-on-write child and historical child cases. |
| S4-P3-3 | The default is made structural: a layer's handle, change and storage are set only at construction, a stamp is given only through the stamping constructor, and renaming goes through one helper that returns an unstamped layer. Step 2.6 tests the helper. |
| C4-P3-3 | The design carries the table of sites. `historical` by version, `layers_unlocked` for both uses, and the replay close publication are stamped. History item states are not, because the layer is assembled after the lookup's critical section; whether the lookup should return a stamp is left to step 6.1. Step 2.6 adds a database reopened from storage. |
| C4-P3-4 | Step 5.1 adds the case with the hold point before the history fetch and no second reader. |
| C4-P3-5 | The `receiving_source` fixture is at least three layers deep with an anchor at least two layers shorter than the frontier, and the test asserts zero lookups on the pinned tail as well as on the prospective front. |

## Risks raised below the finding bar, also addressed

- The counter and the stamps do not depend on the switch, and a restart
  generation only increases, including across switching off and on.
- A new layer index adopts the stamp of the first stamped layer that reaches
  it.
- Step 2.6 owns the benchmark assertion that an ordinary captured view is
  served. Step 1.3 adds per-layer counters and bypasses by reason.
- "The first view of a layer sets the range" now says the first eligible
  layer.
- Both documents' headers cite the round-3 and round-4 remediation plans.

Not changed: whether any storage provider can replace a live unit's history
with a different one remains unconfirmed, and step 0.4 records the answer.

## Re-verdict

The same two reviewers re-verdict the revised documents with this plan and
the revised hashes.
