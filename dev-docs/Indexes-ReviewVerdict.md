# Property indexes review verdict

Status: **accepted at Engine d3dba5bf839b9d7cf425dad03d3bf9b4d3022310 after [Consistency](Indexes-ReviewConsistency-2.md) and [Safety](Indexes-ReviewSafety-2.md) reported GO. This accepts the [design](Indexes.md) only.**

2027-01-01 · main (alpha) · candidate phase 1 for 0.1.0rc3 · no backport, release, implementation, interface freeze or activation authorized. The [brief](Indexes-DRAFT.md) records the original direction. No executable changes or CI matrix for this document review.

## Checkpoints

Reference-only commits throughout the review

- Core `42a95900dc71ec4471f79875b89cdfe4cabf964e`
- Shared `d6c8334f1d5cb89e8a2c1fa7f5fe59dc26690d1d`
- Query `2acc9a6e1a669c3f8dd064178b1037b021b65cc2`

| Round | Engine checkpoint | Consistency | Safety |
|---|---|---|---|
| Draft | `cae0949c1b3408c67b7fca70273bd8a7fcc40249` | [NO-GO](Indexes-ReviewConsistency.md), one P2 and one P3 | [NO-GO](Indexes-ReviewSafety.md), three P2 |
| After one [merged amendment](Indexes-RemPlan.md) | `d3dba5bf839b9d7cf425dad03d3bf9b4d3022310` | [GO](Indexes-ReviewConsistency-2.md), both closed | [GO](Indexes-ReviewSafety-2.md), three closed, one new P3 |

Two independent reviewers per revision. Replacement reviewers retraced the original counterexamples because the publication exclusion lifetime was clarified. No duplicate blockers across axes. All four blockers were found at draft review. The second review found one additional nonblocking clarification. No known escaped implementation defects were assessed. The reports are preserved verbatim, including Markdown hard breaks.

## Phase 0 follow-up from Safety P3-1

Carry the allocation invariant into the storage contract before choosing the layout. ENG-21 and SHR-45/48 require byte-identical model reconstruction. Keep optional maintenance allocations, directory data and any mutable root references outside the deterministic model byte stream. A separate derived allocation domain associated with the same published generation is the recommended starting point. It must preserve atomic eligibility under IX-12. This is a follow-up to the accepted design, not a claim that placement has been reviewed or implemented.

Extend T6 with two runs of the same journal, starting state and segment size. Interleave enable, build, replacement and retirement between model commits in one run only. Compare every used model extent including padding and offsets. Damage one sealed segment, repair it alone and compare again. Verify old pins, remaining pointers and indexed versus scan results. Require no writes to surviving model segments from index maintenance.

## Supplementary bounded checks by the lane owner

These are finite design models, not tests of the running implementation.

- Enumerated the 81 assignments of unset, OFF and ON to Main, A, B and C in a diamond. For C, checked both parent orders against local precedence then any ON then any OFF.
- Enumerated three concurrent attempts over ten reservation plans. The plans were (A,B), (B,C), (C,A), (A,B,C), (B), (C), (A,B,maintenance A,maintenance B), (C,maintenance C), (A,admin A) and (B,admin B). Sort by class then ID, try one resource at a time, terminate with reverse unwind on a conflict or at completion. Visit each tuple of per-attempt positions once per plan triple. Across 1,000 triples and 43,112 states, 20,484 conflicting transitions unwound immediately. All terminal states had empty holdings. The model represents unwind as a single release transition. It omits provider internals, fairness and lease implementations.
- Separately interleaved a publisher's admission, validation, publication and release with exclusive admission, durable deletion, visibility and release. Included a crash after durability before visibility. In 21 reachable abstract states no publisher passed a durable deletion. This assumes the gate and authoritative mark checks work. Fault injection remains required.

Next checkpoint is the phase 0 lock inventory, administration store design, interval and coverage proofs, replay allocation test and measurements. No version change or push was made.
