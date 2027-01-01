# Property indexes in Gyldan

Design for discussion on `main`. Candidate scope for 0.1.0rc3, with no release commitment or backport. No implementation or change to normative requirements.

## Decision to make

Should Gyldan offer a durable, opt-in promise to maintain a search structure for a property, or leave search acceleration to each process? I recommend the first. A second reader opening a busy database needs the benefit on its first query. A private index built by scanning on that first query pays the cost we want to avoid.

The [workload measurements](LIVE_POPULATION_QUERIES.md) isolate two separate effects. The older Windows recorder produces unusually high turnover. Independently, query cost grows with the population of expired records. With 489 active processes at both samples, the initial read grew from 1.30 to 14.36 seconds. Fetching known identities took 0.52 seconds at the later sample. This gives a reason to invest in better selection. It does not predict the time of an indexed end-to-end query.

| Design | First reader after a restart | Cost and limitation |
|---|---|---|
| Scan and reuse a cursor | Still examines the population once | Cheapest writer. Removes repeated page setup only. |
| Build a private index on demand | First search still scans | Each new process pays again. Requires invalidation and a memory budget. |
| Maintain declared indexes with each commit | Can seek immediately at covered versions | More writes, storage and rebuild work. Predictable coverage. Recommended. |
| Build indexes asynchronously | Fast only once caught up | Needs an exact coverage boundary, reconciliation with newer writes and recovery of incomplete builds. Defer. |

Keep the logical query interface unchanged. Let the schema author request indexes. Gyldan chooses a correct plan and owns its execution, including for live subscriptions. No application polling, history retries, manual active-ID table or alternative result path.

## Contract and ownership

[ENG-62, ENG-63 and ENG-106](REQUIREMENTS.md) provide the starting point. Separate three lifetimes.

1. **Declaration.** An optional setting on a property definition, initially off. Identify the definition by stable identity and scope it to its declaring concept and descendants. A declaration participates in schema visibility, transactions, branching and merge. Use normal schema data, with an explicit API to inspect, enable and disable it. Avoid hidden store properties or a journal entry per physical index edit. Decide whether a physical tuning change should affect schema signatures or invalidate generated classes. Prefer keeping application types stable.
2. **Contents.** Derived rows stored with the unit's versioned model. Include a format and coverage descriptor tied to the captured model root and property definition. Share across processes. Rebuild from authoritative records. An index must never be the only copy of a value.
3. **Execution.** A cursor holds one captured view and plan until closed. A live query advances under its existing change protocol. Index availability alone changes neither membership nor logical dependencies and must not cause a visible reset. A commit arriving between pages cannot change a cursor's result.

The declaration describes a performance intent. Execution exposes whether it was usable. A missing declaration or an unsupported condition is an ordinary planning decision. An invalid root, corrupt entry or failed publication is an error with context. Use normal storage recovery or report failure. Never return a partial answer, silently retry corruption as a scan, or require callers to validate results.

## Proposed first scope

Single-valued properties, one property per index. Support presence and absence, Boolean equality, numeric equality and reference equality or membership. Preserve the full scan for unsupported queries. Range, text collation, keyed collections, composites, uniqueness and satisfying sort order directly from an index are separate features. Decide whether ranges must ship with the initial subset before claiming full QRY-20 support.

Use a complete owner index for each covered concept and definition. A key comprises definition identity, actual concept, encoded value and owner UUID. Preserve an ordering coordinate for presenting matches in existing creation order. A stable UUID distinguishes owners with equal values. Explicit null, null reference, absence and false are distinct. Missing stored values must follow the query evaluator's semantics even if projection supplies a schema default.

Use the existing Query condition tree and traversal. Query's default interval builder narrows the standalone binding only. Core needs a matching interval policy and key encoding. Numeric comparisons must find equal integers, reals and big integers without rounding. Retain the existing NaN, signed-zero and reference rules. If exact intervals cannot be proven, include a safe superset and evaluate the residual, or choose a scan. Filtering candidates cannot restore a missing owner.

### A worked query

| Condition branch | Seek |
|---|---|
| Process has no closed_at | Absent-value group on closed_at |
| Process exited at this sample | Matching value on exit_version |
| ProcessMetrics is unfinished | False group on finished |
| ProcessMetrics belongs to a just-exited process | Matching references on process |

Union branches within each concept and deduplicate by UUID. For an OR, every branch needs coverage. For an AND, one selective branch can supply a superset. Never complement a partial set. For a broad match a scan may be cheaper. Validate the entire condition before any access, including branches that would contribute no matches.

A standalone in-memory probe with 33,157 owners examined 524, 1, 524 and 2 keys respectively for these branches with one exit. In the same probe, a composite metrics index led by finished examined 525 keys. Leading with process examined all 33,157. The results were identical. Exactness alone is insufficient when choosing a plan. These are synthetic key counts, excluding index construction, persistent storage and row projection.

## What is covered at a particular version?

| Situation | Proposed behaviour |
|---|---|
| New data after declaration | Apply index and model edits in the same atomic publication. A failed edit aborts the publication. |
| Existing population at enable time | Build once under writer control, publish only after validation. Initially use an explicit synchronous operation with progress and cancellation. No first-reader build. |
| Historical read | Select the root belonging to that version. A snapshot before enablement can still scan. A later backfill of earlier versions is a distinct optional operation. |
| Disable, drop or replace | New snapshots stop using the old generation. Pinned snapshots keep their captured roots. Reclaim space under the same lifetime rules as the unit. |
| Open transaction | Initially scan the visible state. A later optimization can overlay staged creations, updates and removals. Never install pending state in a committed index. |
| Lazy migration | Preserve existing materialization, callbacks, errors and transaction boundaries. Scan when the stored key cannot establish the effective value or skipping candidates would change observable effects. |
| Child, merge or multiple parents | Use only proven coverage for the captured layer graph. Build destination entries from resolved effects of a merge. Do not copy source index rows. |

### The overlay decision matters for the first release

Gadren stores its schema in Main and the data in child overlays. An implementation supporting only single-layer databases would miss the motivating workload.

A child should index its own creations, using declarations visible in its schema. The engine must establish that ancestors contribute no instances before treating a child-only index as complete. Check membership with a bounded prefix probe, including derived concepts. Do not enumerate the parent just to test emptiness. Support this case in the first milestone alongside single-layer reads.

In the general case, a parent might say finished is true and a child override it to false. Seeking false on the parent misses this owner. Conversely a child can hide a parent match. A removal can make an absence test true. A correct future plan can union matching base owners with all affected override owners, including tombstones, then resolve their effective values with the existing captured-view rules. It must handle duplicate ancestry, local creations and definition changes. Until coverage is proven, scan that view. Never flatten parent state into every child on each parent write.

A schema declaration made on Main after a child already contains data must not imply physical coverage of that child. Each unit needs its own verified build. New buckets can use indexes from their first write. Existing buckets can expire normally unless an explicit build is worth the cost.

## Write, disk and recovery implications

On creation add the final key for each declared property, including absence. On change remove the previous key and insert the new one only if the query key changes. Coalesce multiple writes within a transaction. Include ordinary and batched writes, replay, merge and schema changes. Keep unrelated metric updates off this path. Derive old values from the publication base and new values from the resolved effects.

An illustrative 600-sample bucket starting at 523 processes with 163 replaced per later sample has 98,160 lifetimes. Four complete indexes would hold 392,640 entries at the tip. Assuming each replacement closes the prior lifetime without a confirmed exit, four inserts and two key changes per replacement amount to 1,304 logical index edits per sample after the first. With stable identities and no exits, changing CPU and memory alone requires zero edits to those indexes. These counts exclude tree splits, retained generations and page sharing. Measure bytes and sustained latency before setting defaults.

A presence-only encoding could avoid duplicating every closing timestamp. A filtered index of open owners is another option if retention costs dominate. It needs proof that the query implies the filter and cannot be substituted for a complete universe in a negation. Start with complete coverage as the correctness reference. Measure both storage and write cost before deciding whether to specialize. Indexing a sensitive property duplicates information in derived files, so respect the same access, backup and deletion rules and keep values out of diagnostics.

Replay must reproduce equivalent contents and coverage from the logical declaration and state. Never expose a partially built root. Retain old roots until readers release them, account for rebuild peak space and verify handle deletion releases index storage. Coordinate with Shared's writer and rebuild locks, particularly for a live recorder with other open readers. Avoid a second database-wide lock.

**Compatibility needs a decision before release.** A derived layout change may require a segment version bump and rebuild. An older writer must never advance the model while leaving an apparently current index. Test refusal or an explicit coordinated upgrade. Prefer a declaration representable with existing journal operations, and confirm bootstrap, schema validation, export, restore and replay on older catalogs. If the journal format changes, a tested converter and upgrade documentation are required. No claim of mixed-version compatibility yet.

## Verification and decision gates

- Add explain and work counters for the selected index, coverage, scan reason, keys examined, candidate owners, residual checks, cursor constructions and projected rows. Report query shape without predicate values. A plan change is observable in diagnostics only.
- Compare indexed and scan answers on the same captured state, including order, actual class metadata, errors, absent values, overrides, pending edits, callbacks, reopen and recovery. Exercise cancellation, retirement while pinned, writer failure, crash during build and live updates during pagination.
- Hold matches at 523 and vary expired records through 0, 33,000 and 100,000. Check total work across all pages, including first-page setup. A qualifying plan must avoid whole-concept enumeration. Measure cold open, query, projection and first visible snapshot separately.
- Compare no indexes, declarations with stable identities, and heavy turnover. Record median and p95 write time, missed sample deadlines, bytes per bucket, retained bytes after deletion, and recovery time. Use matched hardware and a 5% regression budget for unaffected workloads. Agree an explicit budget for indexed writes using these measurements.
- Proposed sequencing: demonstrate one end-to-end vertical slice for absence and equality on a sealed overlay, measure publication costs and verify crash recovery, then decide whether to include more predicate and layer types. Cursor reuse is independently useful but insufficient to eliminate a first scan.

The main product decisions are whether schema changes should carry index intent across deployments, how much write and disk overhead is acceptable, and whether already-retained historical versions require retroactive acceleration. My starting recommendation is explicit schema intent, atomic maintenance for covered versions, and prospective coverage with an explicit build for existing heads.
