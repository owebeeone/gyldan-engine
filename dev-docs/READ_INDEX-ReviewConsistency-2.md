# READ_INDEX — CONSISTENCY-AXIS REVIEW, ROUND 2

**Review object:** two uncommitted draft documents in `gyldan-engine/dev-docs/`, revised after round 1, status draft (no implementation exists):
- `READ_INDEX_DESIGN.md`, sha256 `5232c1a190ee679433f647009677db781a465f2b7d9b218596a2751f71d82045` (482 lines)
- `READ_INDEX_IMPLEMENTATION_PLAN.md`, sha256 `5d90160b650ae58c0e373cb9ffd5680e1f4ef6e6488a137eefe790d6f47f5a88` (174 lines)
- Input: `READ_INDEX-RemPlan.md`, sha256 `3abf391e21e1eb5de077bae0b1d826b66d8d7444cd56b2c25f7c7a0135b5fa5c`

**Baseline:** workspace root HEAD `f73f0531f92e085e5653386cdc2402b9b80227b6`; gyldan-engine HEAD `5fe303c84f01839328d90dc72ebe8705488189ae`. Both HEADs and all three hashes were verified at the start and again at the end and did not move. `git -C gyldan-engine status --short` shows only the five `READ_INDEX*` files as untracked. Sources were read in place with read-only commands. Nothing was written, built or run.
**Date:** 26 November 2026
**Axis:** Consistency: the revised documents against their controlling requirements, the engine sources, the probe evidence and each other. Independent, adversarial, read-only. The other axis's round-2 report was not seen. Filed verbatim by the lane owner.

**Verdict: GO** — 0 P0, 0 P1, 0 P2, 3 P3. All nine round-1 findings are closed on the corrected text. The three P3 findings are new, bounded and text-fixable, and none is architectural.

---

## Prior-finding closure table

| ID | Disposition claimed | Verified on corrected text | Status |
|---|---|---|---|
| P2-1 | Property 2 restated as something to establish; bootstrap named; root rule; reader-side recognition; implementing step before serving | Design "Exactness" names the exception with `database.h:3144-3152` and `4302-4305`, and lists root creation, bootstrap, child registration, close and catch-up replay. Original sequence re-traced: a root view at change 0 "reads directly and selects no derived set" and the range "never includes change 0", so no absent entry is kept. A range that starts at change 1 never absorbs change 1. The reverse order puts the change-0 view below the range. Plan step 2.2 implements the rule, needs 0.4, and gates 2.3 to 2.5. Step 2.6 lists both orders. | Closed |
| P2-2 | Epoch defined only inside the range; selection conditions; restart generation in the state | Design "Schema state" defines the epoch "only for a change *n* inside the absorbed range". Original case (range [5, 9], view at 3) selects no derived set. Steps 3.2 and 3.6 carry the rule and the below-range and forced-restart tests. | Closed |
| P2-3 (a) | 1.2 s row relabelled; phase 3 alone unmeasured | Row reads "Layer index, derived facts and concept members". Plan states phases 3 and 4 were measured together at about 1.2 s and "Neither was measured alone". | Closed |
| P2-3 (b) | 4.2 corrected; run cited | Row cites `loop.out` at 4.6 / 4.3 s (file: 4.56, 4.348). "What was compared" says it "ran one mode and compared nothing". | Closed |
| P2-3 (c) | `handle.create` row reported | Findings 2 and 3 give 29 to 215 fetches for the five commits and 411 fetches, 75 computations for the last row. Figures match `engine_probe2.out`. | Closed |
| P2-3 (d) | Source of 2.8 times stated; level 2 alone unmeasured | Finding 1 attributes 2.8 times to "the binding's descriptor-graph cache". `binding_schema_only.out`: 42703 / 15209 = 2.81. The design states that derived facts were not measured without the layer index. | Closed |
| P2-3 (e) | Binding-only rows given files and read counts | 21-read row matches `binding_all.out` (9566, 763, 970 to 991 ms). 24-read row matches `binding_txn_live.out` (9470, 814, 1003 to 2256 ms). | Closed |
| P2-3 (f) | "Identical" restricted | "What was compared" limits equality to sections A and B and the binding runs. The watch and tracked selection are stated as uncompared, and the no-op rename is listed under "What was not tested". Row count is wrong by one: see P3-3. | Closed |
| P2-3 (g) | Per-call table and share re-sourced | `core_ops.out`, workstream folders read: 4044 ms, 1136 calls; reading 198 at 9.05 ms; find 46 at 20.81 ms; schema 82 at 9.48 ms. All match. Share is 79% on one read; see P3-3 for a rounding note. | Closed |
| P2-3 (h) | Coverage finding reworded | Finding 4 gives 28 to 30 times for live queries and 5.4 times for viewer reads, with 9.7 million unindexed lookups. Figures match `engine_probe.out`. | Closed |
| P2-4 | One scope list; step 0.1 relocated; plan authorises nothing | The two scope lists agree. Step 0.1 is a C++ benchmark in `gyldan-engine/tests` on a synthetic database. Plan line 10: "This plan authorises no work by itself." Residual scope gaps in other steps: P3-2. | Closed |
| P3-1 | Every ENG-48 clause listed; other requirements discussed; D1 covers ENG-73 | Design table lists `REQUIREMENTS.md:272-276`, `1083-1084`, `1040-1045`, `DESIGN.md:234`, `696`, `schema.h:1-2`, `requirements-coverage.md:1665`, and notes `MIGRATION_IMPLEMENTATION_PLAN.md:613`. This matches my round-1 workspace grep. ENG-10, 14, 44, 70 and 122 have rows. "Decision D1" states the alternative was not measured and that the tracked selection argues neither way. | Closed |
| P3-2 | "Relation to the storage study" added | Items 1.6, 1.9, 1.11, 3.7 and decisions D1, D5, D6, D7 each have a disposition. The four departures from study section 5 are listed; checked against study lines 718-752 and accurate. | Closed |
| P3-3 (a) | Created instances' concept read from storage | "Absorbing transactions" says the created list "holds identities only" and the row is read. "It reads no slot values" is now consistent. | Closed |
| P3-3 (b) | Property 1 restated for model rows | Stated for slot, instance and creation rows, with ENG-35, ENG-82 and `database.h:279-283`. | Closed |
| P3-3 (c) | Listing keeps pending after committed | "How a view uses the index" cites `model_view.h:454-460`. | Closed |
| P3-3 (d) | Key listing carries tombstones | Table row says "including tombstones and the unkeyed entry". Step 2.5 repeats it. | Closed |
| P3-3 (e) | Purpose reworded | "A commit invalidates nothing. A layer's index starts again only in the cases listed". | Closed |
| P3-3 (f) | Threads as an open Core decision | Stated with both citations. | Closed |
| P3-3 (g) | Exact identity test | "Schema state" cites `schema.h:50`, `62`. The derived-concept wording is gone. Step 3.1 matches. | Closed |
| P3-4 | Bound covers values, marks and derived sets | "Memory" and "Catching up" state the coverage, the growth rate and the restart on budget or gap. Step 5.3 implements it. | Closed |
| P3-5 (a) | Phase 2 inputs | Step 2.1 needs 1.1, 1.2, 1.4; diagram agrees. | Closed |
| P3-5 (b) | Phase 0 edges | 0.4 to 2.2; 0.2 to 2.6, 3.6, 4.3, 5.4; 0.3 to 6.1. | Closed |
| P3-5 (c) | 5.4 and 5.5 prerequisites | Both need phases 2, 3 and 4, in table and diagram. | Closed |
| P3-5 (d) | 1.3 after 1.2 | Stated in table and diagram. | Closed |
| P3-5 (e) | D1 gates 1.1 only | "D1 gates step 1.1, and step 1.1 gates phase 2." | Closed |
| P3-5 (f) | Default off; locking earlier | "The switch" section; per-layer lock in step 2.1; step 5.6 turns the default on. | Closed |
| P3-5 (g) | Open question 5 has a step; 6.1 bounded | Step 5.3 proposes the default. Step 6.1 is a written proposal. The new open question 6 has no step: P3-1. | Closed (same form recurs in P3-1) |
| P3-5 (h) | `has_slots` removed from the plan | Step 2.5 covers `keys` only. | Closed |
| §3 risk: derived prospective views | Exclusion extended | Design and step 1.2 name `committed()`, `class_schema()`, copies and staged-schema views. | Closed |
| §3 risk: restart under lock contention | Contention is not "unavailable" | Stated in "Restarting a layer" and step 2.2. A residual on the "waits" option is in section 3. | Closed |
| §3 risk: fork | Described | "Assemblies and processes" cites REQUIREMENTS.md lines 204 and 928. | Closed |
| §3 risk: "microseconds" | Removed | Purpose no longer makes the claim. | Closed |

## Changed-range analysis

Both documents were rewritten in full. I read them whole against the round-1 text.

**Changes that map to a disposition in the remediation plan.**
- Evidence section rebuilt around seven named files.
- "Restarting a layer" (five causes) and the restart generation.
- The root rule and the incomplete-publication recognition rule.
- Selection conditions for derived sets.
- "Storing after an unlocked fetch".
- The memory and catching-up paragraphs.
- New sections "Assemblies and processes", "Decision D1" and "Relation to the storage study".
- The requirements tables.
- The plan's "The switch" section, the "Needs" column, steps 2.1, 2.2, 5.6 and 6.5, and the redrawn diagram.

**Changes outside the listed dispositions.** One: open question 6 (damaged definitions). It arises from the storage-study comparison and is not named in the remediation plan. It is the subject of P3-1.

**Mechanisms added.** The restart generation, the recognition rule and the two budget restarts. Each traces to a round-1 finding from one of the two axes. None changes an operator decision, adds a dependency or changes the stored format.

**New-root-cause candidates.**
- P3-1: open question 6 against the Exactness rule. New, not architectural.
- P3-2: steps 1.1, 5.4 and 5.5 against the scope list and the switch default. New, caused by the revision's scope and default changes. Not architectural.
- P3-3: small evidence wording errors. One originates in my own round-1 report. Not architectural.

No new architectural root cause was found.

## 0. Evidence base

**Documents.** Both revised documents in full; `READ_INDEX-RemPlan.md` in full; `READ_INDEX-ReviewSafety.md` (round 1) in full.

**New evidence files**, in the session scratchpad `/private/tmp/claude-501/-Volumes-projects-limbo-gyldan-wz/c73b7cf3-e263-44b0-a815-97e20a9f7a9e/scratchpad/`:
- `core_ops.out` and its runner `core_ops.py`
- `binding_schema_only.out`
- `binding_all.out`
- `binding_txn_live.out`

Each was read in full. `engine_probe.out`, `engine_probe2.out` and `loop.out` are carried from round 1 and unchanged (modification times 03:14, 03:44 and 03:34).

**Runner checks.**
- `txn_live_probe.py` lines 24-25 define eight reads per handle, so 24.
- `native_probe_run.py` defines seven, so 21.

**Probe source.** Patched `schema.h` lines 452-480, for single-property lookup, read against engine `schema.h:418-432`.

**Controlling text re-read.**
- `dev-docs/STORAGE_EFFICIENCY_STUDY.md` lines 718-756.
- Engine `database.h` lines 650-682, 1380-1390 and 2334-2344.
- `REQUIREMENTS.md` lines 200-206 and 924-930.

**Not verifiable.**
- The arguments `1 0` given for `loop_suite.py`. The file's counters are consistent with them: no unindexed views and no derived counters.
- The explanations attached to findings 3 and 4. See P3-3.

## Problem, requirement provenance, and scope

**Requested outcome and authority.** Unchanged from round 1. The operator authorised a design and plan for an in-process, on-demand index extended by transactions. The revision keeps that outcome and now states that the plan authorises no phase.

**Observed problem.** Now traceable per call. `core_ops.out` shows nine single reads at 0.4 to 7.3 s, with native calls at 79% of one and about 98 to 99% of the others.

**Remedy fits the problem.** `engine_probe2.out` still shows 1.09 to 1.35 s against 43.6 to 50.0 s, with replies equal on every compared row.

**New mechanisms and their necessity.**
- The restart generation is required by the unlocked-fetch rule.
- The recognition rule is required because absorption is a reader-side pull.
- The budget and gap restarts are required by the memory bound and ENG-70.

None is a preference presented as a requirement.

**Prerequisites.** Still only the ENG-48 and ENG-73 amendment, left to the owner. The decision is now presented with its unmeasured alternative, the four departures from the study's cache conditions and the dependency on the study's D1.

**Component authorisation.** The scope lists agree. Step 0.1 now sits inside `gyldan-engine` with a synthetic fixture. Three steps still reach outside the list or rely on an unstated mechanism (P3-2). None blocks phases 0 to 4.

**Conclusion.** The remedy is authorised as a design and plan, addresses the observed problem, and introduces no unsupported prerequisite. No blocking gap remains.

## 1. Findings

### [P3-1] Open question 6 leaves open an outcome that the Exactness rule already forbids, and no step owns it

**Location.**
- Design "Open questions" item 6.
- Design "Relation to the storage study", row 1.6.
- Design "Exactness".
- Plan step 3.4 and the phase 6 milestone.

**Violated invariant.** "The index returns what the direct path returns" and "Errors always come from the direct path."

**State sequence.**
1. A concept has two property definitions; one is damaged.
2. The direct `property_definition` decodes only the named definition (`schema.h:422-429`) and returns the intact one.
3. A level 2 that serves single-property lookup from the whole definition list must decode the damaged sibling first. The probe did exactly this (patched `schema.h:460-466`).
4. If that failure reaches the caller, the read raises `Damaged` where the direct path returns a value.

**What the text says.** The design describes this as "open" and asks "whether level 2 should keep definitions singly … so a damaged sibling definition does not fail a single-property read". Step 3.4 ("Property definitions and single-property lookup") does not say how the lookup is served. No phase 6 step answers the question, though the milestone says each remaining open question gets a recorded answer.

**Impact.** An implementer may read the outcome as a design choice and ship a changed error on damaged schema. The damage must already exist, so the exposure is narrow.

**Required correction.**
- State under Exactness that a single-property lookup never fails where the direct path succeeds. A failed list computation is not kept, and the call takes the direct single-definition path.
- Reduce open question 6 to the cost question (keep singly or fall back).
- Give it an owner: step 3.4, or a phase 6 step.
- Add a damaged-sibling case to step 3.6.

**Closure test.** The Exactness text decides the outcome; step 3.4 or 3.6 names the case; every open question has a step.

### [P3-2] Three steps reach outside the scope list or depend on a mechanism the plan does not provide

**Location.** Plan "Scope", "The switch", steps 1.1, 1.3, 2.1, 5.4, 5.5; design "Verification".

a. **Step 5.5** runs "the existing Engine and Shared suites with the switch on". The switch is per database, off by default, and stays off until step 5.6, which needs 5.5. `gyldan-shared` is reference only. The plan gives no way to turn the switch on for suites that open their own databases without editing them. An example of such a way would be a process-wide default override in Engine.

b. **Step 5.4** tests "a second process committing, read-only opens and fork". Engine's tests run on heap segments in one process (REQUIREMENTS.md, Deferred, "Tests on the plain store"). The plan does not say where these tests live. The assemblies that supply processes and files are reference only.

c. **Step 1.1** amends "the clauses the design lists". That list includes the workspace root's `dev-docs/requirements-coverage.md:1665`, which is not in `gyldan-engine`.

d. **Phase 2** is tested "with the switch on", but step 2.1 does not need step 1.3, and the diagram has no edge from 1.3 into phase 2.

e. **The derived-set lock.** The design gives each derived set its own lock. No plan step adds it. Step 2.1 adds the per-layer lock only, and step 5.1 assumes both exist.

**Impact.** Step 5.6, the owner's decision to turn the default on, rests on 5.4 and 5.5, which cannot be run as written without an unstated mechanism or an out-of-scope edit. Phases 0 to 4 are unaffected.

**Required correction.**
- Name the override mechanism for 5.5 and assign it to a step.
- State where 5.4's cross-process tests live, and whether they are simulated in Engine or need a separately authorised change elsewhere.
- Add the workspace root `dev-docs` to the scope list for step 1.1, or mark that line as a follow-up.
- Add the 1.3 edge into phase 2.
- Add the derived-set lock to step 3.2.

**Closure test.** Every step's files fall inside the scope list, and every step that needs the switch on names how.

### [P3-3] Four small statements in the Evidence section are not what the files show

**Location.** Design "Where the time goes today", "What was compared", "What the measurements show".

a. **"Equal on all sixteen rows of `engine_probe2.out` sections A and B."** The file has eight rows in section A and seven in section B, fifteen in all, each compared in two modes. The figure sixteen comes from my round-1 report, which was wrong.

b. **"98% or more in the other eight."** The grandchild concepts read is 3045 of 3108 ms, which is 97.97%.

c. **"The cost per call does not depend on the size of the answer."** `core_ops.out` does not measure answer size, and property-reading cost per call ranges from 2.61 to 11.44 ms across the nine reads.

d. **Two inferences stated as observations.** No per-state or per-view counter in the retained files distinguishes them.
- Finding 3 says the 75 computations are because "the new handle is a new layer stack".
- Finding 4 says the unindexed views are "the views Engine builds for queries and captured reads".

In that same configuration live-handle queries improved 28 to 30 times, so "for queries" needs qualifying.

**Impact.** No decision turns on these. They are the remaining gap between the text and the cited files.

**Required correction.**
- Say fifteen rows.
- Say "about 98% or more", or give the range.
- Drop sentence (c) or mark it as an inference.
- Mark the two explanations in (d) as likely causes.

**Closure test.** Each statement matches the named file.

## 2. Invariant analysis

Attacks on the revised text that failed:

- **Root rule against the first-view rule.** "The first view of a layer sets the range" could seed a root range at 0. The root rule overrides it: a change-0 root view never uses the index, and a restart sets the range to a requested change that cannot be 0.
- **Restart and state collisions.** The schema state now carries each layer's restart generation, so a set computed before a restart cannot be selected after it.
- **Late store after a restart.** The generation-and-range check before keeping a fetched value closes the interleaving. The no-restart case is argued correctly: marks are appended only above the absorbed high.
- **Switch transitions.** Off holds nothing, so turning it on starts a fresh range. No stale range survives.
- **Property 1 as restated.** Unnumbered lifecycle publications write metadata and publication rows only. This agrees with the other axis's round-1 trace of the four model-row write sites.
- **Study characterisations in "Decision D1".** All four conditions and the "what not to do" entry are quoted accurately from study lines 720-752.
- **Handle-level checks.** `database.h:655-679`, `1384-1387` and `2337-2342` are as cited: the session, guard and materialisation checks sit above the view.
- **Every figure in the evidence tables and the plan.** Checked against the named file and mode, with only the P3-3 exceptions.
- **Diagram against the "Needs" column.** They agree, with only the 1.3 edge missing (P3-2 d).
- **Scope lists.** The same components appear in both documents.

## 3. Risks and next action

Residual risks below the finding bar:

- **An unrecognisable incomplete publication.** The design requires that an incomplete publication be recognisable from the publication itself, and step 0.4 is to define the rule. If step 0.4 finds an operation whose incompleteness cannot be recognised without a stored-format change, the design has no stated fallback. The plan should say that this outcome returns to the owner.
- **"The history lookup waits."** The probe used a try-lock on the database metadata mutex. Waiting is safe only if no thread reads through an indexed view while holding that mutex. The design offers the direct path as the alternative. A lock-order sentence would settle it.
- **Evidence durability.** The design says the scratchpad "is not durable". If the files are lost, the Evidence section becomes unverifiable again. Step 0.1's benchmark is the durable replacement, and until it exists the figures rest on files that can vanish.
- **Benchmark continuity.** Phase acceptance moves from the viewer workload to a synthetic Engine benchmark. The viewer figures are re-measured only in step 6.5, on a separate go-ahead. The owner should expect that the 44 s to 1.2 s result is not re-established by phases 0 to 5.

Next action: the documents may proceed on this axis. P3-1 to P3-3 can be corrected in the same edit that records the verdict, without a further review round.
