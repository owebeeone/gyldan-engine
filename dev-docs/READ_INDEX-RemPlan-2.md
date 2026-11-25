# READ_INDEX remediation plan, round 3

26 November 2026. Dispositions for the findings in
[READ_INDEX-ReviewConsistency-3.md](READ_INDEX-ReviewConsistency-3.md) and
[READ_INDEX-ReviewSafety-3.md](READ_INDEX-ReviewSafety-3.md). The review
covered two mechanisms only: the "unpublished" mark on a layer, and the lock
order with the lineage counter that signals a non-incremental re-hydration.

Reviewed object:

- `READ_INDEX_DESIGN.md`, sha256 `612e6b5371753d790e929709c853b5da0f30868d19beb55d4a3830588398bae3`
- `READ_INDEX_IMPLEMENTATION_PLAN.md`, sha256 `1b6337f1ff5e88488f82b715d617a89e32a3830f138e24cda7ba2eb70d567878`

Verdicts: Consistency GO with five P3 findings; Safety NO-GO with one P2 and
three P3. All findings are accepted. None is disputed. They are corrected in
one revision of the two documents.

Finding IDs are prefixed C3 (Consistency) and S3 (Safety).

## Blind convergence

Both reviewers found these independently:

| Root cause | Consistency | Safety |
|---|---|---|
| The lineage counter is compared only at a lookup, so a re-hydration is not seen by absorption in flight, by the store rule or by derived-set selection | C3-P3-3 | S3-P2-1 |
| How the counter is read and written is not stated, and not every re-hydration holds the metadata mutex | C3-P3-4 | S3-P3-3 |
| The step 2.6 test asserts zero lookups at four sites that correctly produce indexed layers | C3-P3-1 | S3-P3-2 |
| No test shows that a re-hydration restarts the layer | C3-P3-5 | S3-P2-1 closure tests |
| The mark fails open for a future site; the storage-metadata check or a positive attestation would not | C3 risks | S3-P3-1 |

## One change answers both mechanisms

The negative "unpublished" mark and the counter compared at lookup are
replaced by one positive attestation, as S3-P2-1 correction 1 and S3-P3-1
propose:

- Each handle has an atomic, only-increasing lineage counter held by the index
  owner. It is incremented where a unit's history is replaced.
- A layer carries a publication stamp, which is that counter's value, only
  where its change and storage are taken together from one publication of the
  hydrated unit. A layer has no stamp by default.
- A layer index is synchronised to one lineage. An equal stamp is eligible, a
  newer stamp restarts the index, and an older or absent stamp reads directly.

No new architectural root cause was reported by either reviewer. The
mechanism is the one the Safety report specifies.

## Blocking finding

| ID | Disposition | Closure test |
|---|---|---|
| S3-P2-1, C3-P3-3 | Eligibility by stamp, as above. A retained view of a superseded lineage reads directly once the index has restarted, and before that the index serves only its own lineage (sequences A and A′). Absorption reads history and the counter in one metadata critical section and installs only if the restart generation is unchanged and that lineage equals the index's and the layer's stamp (sequence B). A layer whose storage was opened apart from the hydrated unit is built from parts and has no stamp (sequence C). Eligibility is checked when a schema state is computed, so a derived set of an older lineage is not selected. | Step 2.6: a forced non-incremental re-hydration with a different row at the same handle and change, read through a retained view and a fresh view in both orders, each equal to the direct path. Step 5.1: a reader held between its history fetch and its retake across a re-hydration; its lists are not installed. |

## Non-blocking findings, corrected in the same revision

| ID | Disposition |
|---|---|
| S3-P3-1 | The default is now the safe direction: no stamp, no index. A site that forgets to stamp costs speed only; the bypass counter and a benchmark assertion show it. Step 2.6 builds a layer from parts with a change above its storage and asserts zero lookups. |
| C3-P3-1, S3-P3-2 | The design names `receiving_source` as the route that keeps a prospective front layer, the three suffix constructions as routes that drop it, and `pinned_version` as a rebuild from parts. Step 2.6 asserts per layer, and asserts that a published prospective change is then served. |
| C3-P3-2 | "The views that never use the index" is removed from the Schema state section and from the table under "What amending accepts". The staged-schema example is reworded: the carrying view keeps indexed layers and selects no derived set; the view held as the staged schema has an unstamped front layer. |
| C3-P3-4, S3-P3-3 | The counter is atomic, only increases, belongs to the index owner for the life of the open database, and is incremented in the critical section that replaces the history. The design says most callers hold the metadata mutex and the catch-up replay receiver holds the rebuilding flag. Absorption takes the direct path while that flag is set. A lookup never reads the counter; only stamping and absorption do, inside a metadata critical section. |
| C3-P3-5 | Steps 2.6 and 5.1 gain the restart assertions. The tests force the re-hydration with a storage double in `gyldan-engine/tests`. The design's verification list gains the stamp and lineage cases. |

## Risks raised below the finding bar, also addressed

- View construction takes no index lock, and absorption happens at a lookup.
- The lock rule covers the derived-set lock. Where both are held the
  derived-set lock is first, and a nested lookup that needs history reads
  directly.
- Step 0.4 records whether any provider can replace a live unit's history
  with one that differs from it.
- A retained view of an older lineage storing into the restarted range, which
  the Consistency report notes predates the counter, is closed by the same
  rule.

Not addressed, and recorded as a consequence: the first read beyond a layer's
range now waits on the metadata mutex, which a captured read does not touch
today. The direct-path fallback bounds it.

## Re-verdict

The same two reviewers re-verdict the revised documents with this plan and
the revised hashes.
