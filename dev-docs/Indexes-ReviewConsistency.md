# Indexes — CONSISTENCY-AXIS REVIEW

**Review object:** gyldan-engine `dev-docs/Indexes.md` at `cae0949c1b3408c67b7fca70273bd8a7fcc40249`, proposed main alpha contract, 2027-01-01  
**Baseline:** Engine as above, Core `42a95900dc71ec4471f79875b89cdfe4cabf964e`, Shared `d6c8334f1d5cb89e8a2c1fa7f5fe59dc26690d1d`, Query `2acc9a6e1a669c3f8dd064178b1037b021b65cc2`  
**Date:** 2027-01-01  
**Axis:** Internal consistency, controlling contracts and operator surface. Independent, adversarial, read-only. The other axis runs in parallel. Nothing here relies on it. Filed verbatim by the lane owner.

**Verdict: NO-GO** — One P2 blocks. One P3 remains. I pre-commit to GO on a revision that resolves P2-1 as specified.

---

## 0. Evidence base

`git rev-parse HEAD` verified the exact four-SHA baseline above at start and end. Read via `git show HEAD:` under `dev-docs/` each member’s `REQUIREMENTS.md`, especially Engine 270–315, 405–421, 1151–1179, Core 421–488, Query 70–139 and 247–272, Shared 215–264 and 544–569. Checked Engine `DESIGN.md` 661–679, Shared `DESIGN.md` 623–639 and 892–898, `Indexes.md` 1–157 (§1 first), `Indexes-DRAFT.md`, `PROPERTY_INDEX_DESIGN.md` and `LIVE_POPULATION_QUERIES.md`.

## Problem, requirement provenance, and scope

The original directives request phased schema-independent indexes, inheritance and deadlock-safe demand. Repeated whole-population candidate construction and page reselection motivate T2–T3. Existing scans remain the correctness oracle. Both remedies are local to Engine documentation targeting main (alpha). Other members are reference-only. No implementation, infrastructure or release prerequisite follows.

## 1. Findings

### [P2-1] Cost fallback contradicts retained search guarantees

`Indexes.md` 68–70, 127, 142, 156. Query QRY-20 requires indexed equality search and QRY-25 deterministic index selection. Give a covered scalar equality query one ready exact index. IX-8 permits scanning every instance whenever the planner estimates lower cost. T3 only constrains plans already classified selective. This permits incompatible execution under a claimed retained contract. Define when cost may override Query’s rules and identify any proposed contract amendment, or restrict fallback to unsupported or unproved cases. Test an exact covered equality with deliberately unfavorable estimates and require the specified access path.

### [P3-1] First-use example omits Main cleanup

`Indexes.md` 20–31, 40, 99. Enable Main, let a Main writer build, then execute the illustrated undo. Bucket reconciliation cannot retire Main’s root. Explain lazy retirement and include `main.indexes.reconcile()` for physical cleanup. Walk through both populated directories and verify neither head retains an obsolete reference.

## 2. Invariant analysis

Local OFF masks inherited ON, reversing parent order preserves resolution, and frozen data remains independently captured. T4’s override counterexample defeats parent-only seeks. Reverse unwind and nonwaiting lease acquisition agree with Shared’s merge and rebuild protocols. T8’s lifetime and edit arithmetic checks out.

## 3. Risks and next action

Revise the planner contract and operator walkthrough before approval. Storage feasibility and measured write budgets remain later gates.
