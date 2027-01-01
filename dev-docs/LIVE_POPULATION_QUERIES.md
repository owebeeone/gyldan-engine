# Selecting a small live population in a large snapshot

Investigation for main, proposed Gyldan 0.1.0rc3. No backport or journal change proposed.

## What grows

A process lifetime and its metrics are separate instances. Closing the lifetime writes properties on both. The instances remain visible for history. The two queries ask for open lifetimes plus exits at the selected sample, then unfinished metrics plus metrics for those exits. Deleting expired bucket handles cannot accelerate a search inside a retained bucket.

In RC2, make_query_cursor in include/gyldan/engine/query.h calls instances_of before evaluating a condition. It constructs candidate metadata for the whole concept including descendants. ModelView's exact_instances in include/gyldan/engine/model_view.h combines layer membership in creation order. The read index can reuse individual lookups, but has no mapping from a property value to matching owners. The Shared Python committed page implementation starts a new find and walks to its anchor on each page. With 523 matches per concept and 50 rows per page, that makes 22 cursor constructions. Predicates are evaluated lazily, so this does not imply 22 complete predicate scans.

## Measurements

Windows, published RC2, one sealed overlay in a recording. Open a new isolated reader for each measurement. Time ProcessView.read separately from opening the reader and pinning the requested change. Capture the returned process and metric identities, then use another isolated reader at that change to measure reading the same scalar fields by known identity. These are single observations with a potentially warm OS cache.

| Child change | Active | Unknown birth | Open and pin | Initial process view | Fields of 978 known records |
|---|---:|---:|---:|---:|---:|
| 1 | 489 | 163 | 0.95 s | 1.30 s | 0.40 s |
| 201 | 489 | 163 | 0.91 s | 14.36 s | 0.52 s |

Neither sample contained an exit event. Between the two changes Gyldan reported 65,495 created instances across all concepts. The old recorder treats an unknown birth token as valid for one sample. At a constant 163 such processes that alone would create 65,200 instances in 200 samples. A separate pair of samples with the rebuilt Windows capture adapter had 476 processes with stable tokens and none unknown. The historical workload remains valid for high churn. Known-ID timings exclude discovering those IDs and assembling the final rows. They are a diagnostic, not an indexed query benchmark.

## Candidate selection experiment

A separate in-memory experiment used the standalone Query binding with 33,157 synthetic owners, 523 active, one matching exit, and 123 total exit markers. Closed owners had a closing time grouped by sample. Each metrics owner referenced a distinct process. Complete single-field MapIndex searches used plan and execute, with each result checked against brute-force evaluation. Index build, storage access and projection are excluded.

| Branch | Index keys examined | Matches |
|---|---:|---:|
| closed_at absent | 524 | 523 |
| exit_version equals selected sample | 1 | 1 |
| finished equals false | 524 | 523 |
| process in the exit set | 2 | 1 |

The same disjunction on a composite metrics index examined 525 keys with finished first, but 33,157 with process first. A plan can be exact and still visit the entire index. Prefer a union of selective branches when the leading key differs. If the exit set is empty, omit the membership branch.

## Recommended implementation

1. Implement ENG-62 and ENG-63 from [the engine requirements](REQUIREMENTS.md). Start with complete scalar indexes for presence, boolean equality, numeric equality and reference membership. Make index selection generic. Allow properties to opt in through ordinary schema data per ENG-106. Avoid indexing every high-frequency metric. Existing recordings need a way to build derived indexes for retained versions. Measure backfill separately and ensure a second process reuses it.
2. Maintain owner entries in the same publication as the primary state. Cover the batch creation, fresh scalar, ordinary write and replay paths in include/gyldan/engine/transaction.h. Include absent fields on creation, removal and tombstones. Pin the index root at the same change as the model. Preserve inherited values and child overrides. For overlays, reconcile shadowed owners before accepting matches. Rebuild from authoritative state after recovery. Check derived model format compatibility before changing layout.
3. Supply a Core interval policy to Query. DefaultLeafIntervals only narrows the standalone binding. Distinguish absence, explicit null and null references, and respect numeric equality across representations. Validate the entire condition first. Union disjuncts, deduplicate, apply residual predicates and preserve the existing order, class metadata and view lifetime. A partial index cannot prove absence. Use the normal Engine scan for unsupported predicates or uncovered views. Propagate actual errors. Keep migration callback semantics intact.
4. Reuse that selection across committed pages with a resumable cursor pinned to the fixed snapshot. Bound lifetime and memory, check handle deletion and closure, and release on cancellation or completion. Accelerate both cursor and identity-only query paths. Gadren should continue issuing ordinary conditions with no private index, retries or alternate history scans.

## Release checks

- Compare indexed and scan results, ordering and pagination on the same snapshot with PID reuse, confirmed and unconfirmed exits, missing fields, child overrides, merges, historical reads, reopen, rollback, rebuild and rotation.
- Vary expired population from zero to 33,000 to 100,000 at a fixed 523 active. Instrument total keys examined, owners materialized and plan constructions across all pages. Require one selection per concept and work proportional to matches plus seeks on the covered cases. Reject plans that enumerate every owner before filtering.
- Record open, selection, projection and end-to-end time separately. Proposed initial target is under one second for the query after pinning on the measured host. Measure sustained write latency, throughput, extra disk and backfill costs. Use a 5% same-host regression budget on established baselines. Keep the existing cold projection test and add the high-churn workload.
