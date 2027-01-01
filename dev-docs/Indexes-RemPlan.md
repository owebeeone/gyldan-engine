# Indexes remediation plan 1

Review checkpoint `cae0949c1b3408c67b7fca70273bd8a7fcc40249` on main (alpha). Both reports returned NO-GO. The two axes found separate defects. No independent convergence or disputed findings. No implementation changes. Apply as one amendment to Indexes.md.

| Report and ID | Disposition | Closure trace |
|---|---|---|
| Consistency P2-1 | Accept. Restrict scan selection to unsupported or unproved cases. Keep Query ranking mandatory. | T3, try to force a cost override for a covered equality. |
| Consistency P3-1 | Accept. Reconcile both modified handles in the example. | T1, walk through two populated local directories. |
| Safety P2-1 | Accept. Specify the exact existing Shared admission gate used to exclude index publication during deletion, its rank and lifetime, and durable Main recheck even before visible publication. | T7, pause both sides at the fence, crash after durable mark, then attempt publication and cleanup. |
| Safety P2-2 | Accept. Retained stale reads use their own captured base and pending effects without new administrative dependencies. | T6, query uncached pending state during rebuild and after reuse, then attempt mutation. |
| Safety P2-3 | Accept. Apply the existing Engine callback guard to administration even when no writer exists. | T4, invoke every mutator from both runner and report callback. |

The explicit reservation lifetime affects the publication boundary. Use fresh replacement reviewers on the amended checkpoint, each inheriting their own axis's original counterexamples. The architecture remains single-unit administration and Shared ordered admission. No phase is activated by review.
