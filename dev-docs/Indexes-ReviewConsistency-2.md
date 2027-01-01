# Indexes — CONSISTENCY-AXIS REVIEW

**Review object:** Engine `dev-docs/Indexes.md` at `d3dba5bf839b9d7cf425dad03d3bf9b4d3022310`, proposed main alpha contract, 2027-01-01  
**Baseline:** Engine as above, Core `42a95900dc71ec4471f79875b89cdfe4cabf964e`, Shared `d6c8334f1d5cb89e8a2c1fa7f5fe59dc26690d1d`, Query `2acc9a6e1a669c3f8dd064178b1037b021b65cc2`  
**Date:** 2027-01-01  
**Axis:** Internal consistency, controlling contracts and operator surface. Independent, adversarial, read-only replacement reviewer. The other axis runs in parallel. Nothing here relies on it. Filed verbatim by the lane owner.

**Verdict: GO** — Both prior findings closed. No new findings.

---

## Prior finding closure

| ID | Result | Counterexample replay |
|---|---|---|
| P2-1 | Closed | IX-8 and T3 require explain and execution to choose the sole exact covered equality index despite adverse estimates. QRY-25 retains priority over cost. |
| P3-1 | Closed | Starting with both directories populated and no previous rules, the §1 walkthrough removes both overrides and reconciles Main and bucket independently. T1 checks both head references disappear. |

## 0. Evidence base

`git rev-parse HEAD` matched all four exact baseline SHAs at start and end. Engine object and brief had clean path status. Read via `git show HEAD:` under `dev-docs/` the object 1–164 (§1 cold first), `Indexes-DRAFT.md`, `Indexes-ReviewConsistency.md`, `Indexes-RemPlan.md`, relevant sections of `PROPERTY_INDEX_DESIGN.md` and `LIVE_POPULATION_QUERIES.md`, and each member’s `REQUIREMENTS.md` clauses cited below and in §9. Checked Engine `DESIGN.md` 661–679 and Shared `DESIGN.md` 623–640, 892–898.

## Problem, requirement provenance, and scope

The brief’s original directives request phased schema-independent indexes, inheritance and deadlock-safe demand. Repeated full candidate construction and page reselection motivate T2–T3. Existing scans remain the correctness oracle. Only Engine documentation is authorized. Other members supply reference contracts. No infrastructure, implementation or release prerequisite blocks design acceptance.

## 2. Invariant analysis

`git diff cae0949c1b3408c67b7fca70273bd8a7fcc40249 HEAD -- dev-docs/Indexes.md` showed no new architectural root cause. The publisher gate spans final validation through writer release. Reversing T7 forces durable Main evidence before publication, including after a crash. Nonwaiting ordered reservations preserve SHR-21–28 and SHR-62–65. T6 retains uncached pending effects independently of replacement storage under CORE-143 and SHR-100. T4 rejects all six callback mutations before acquisition under CORE-151 and ENG-51a.

Reversing parent order preserves ON precedence. Local OFF masks it. Frozen links preserve captured data. Override removals defeat parent-only seeks as IX-9 requires. T8 arithmetic holds. §9 identifies the schema-setting amendment while preserving derived rebuildability.

## 3. Risks and next action

Proceed to the design verdict. Phase 0 still needs the lock inventory, storage contract and measured feasibility before implementation promotion.
