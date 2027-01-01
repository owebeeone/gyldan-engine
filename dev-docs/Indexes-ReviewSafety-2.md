# Indexes — SAFETY-AXIS REVIEW

**Review object:** gyldan-engine `dev-docs/Indexes.md`, proposed design for main (alpha), candidate 0.1.0rc3
**Date:** 2027-01-01
**Axis:** Safety under contention, failure, recovery and mixed versions. Independent, adversarial, read-only replacement reviewer. The other axis runs in parallel. Nothing here relies on it. Filed verbatim by the lane owner.

**Baseline:** Start and end `git rev-parse HEAD` matched exactly. Engine’s reviewed file was clean at both checks.

| Repository | Start and end SHA |
|---|---|
| gyldan-engine | `d3dba5bf839b9d7cf425dad03d3bf9b4d3022310` |
| gyldan-core | `42a95900dc71ec4471f79875b89cdfe4cabf964e` |
| gyldan-shared | `d6c8334f1d5cb89e8a2c1fa7f5fe59dc26690d1d` |
| gyldan-query | `2acc9a6e1a669c3f8dd064178b1037b021b65cc2` |

**Verdict: GO** — All three prior blockers closed. One P3 clarification remains.

## Prior finding closure

| ID | Result | Replayed counterexample |
|---|---|---|
| P2-1 | Closed | IX-15/T7 excludes deletion after B’s final check. Durable Main evidence defeats publication after a crash before visibility. |
| P2-2 | Closed | §4/T6 requires retained uncached pending reads during rebuild and after allocation reuse without fresh policy. |
| P2-3 | Closed | §1/T4 rejects all six mutations from either writer-free callback before acquisition. |

## 0. Evidence base

Read committed sources with `git show HEAD:` including `dev-docs/Indexes.md` §§1–9, DRAFT, original Safety report, RemPlan, both historical papers, Engine and Shared DESIGN, and REQUIREMENTS covering ENG-20–22, 30–39, 51a, 62–63, CORE-40–48, 143, 146, 151, SHR-21–28, 45–48, 52, 62–65, 72–74, 100, 102 and QRY-10–15, 20–26. Compared `cae0949c1b3408c67b7fca70273bd8a7fcc40249` to HEAD with `git diff`. No builds.

## Problem, requirement provenance, and scope

The brief requests independent administration, inheritance, phased demand building and safe sequencing. Reusing cursors still leaves initial candidate enumeration for 523 active owners among 33,157. The deletion fence addresses a concrete publication race. Only Engine documentation is authorized. Other components remain reference-only. No new prerequisite.

## 1. Findings

### [P3-1] Replay allocation boundary is implicit

IX-5, IX-12 and §9 leave placement unspecified. Allocating maintenance trees within replay-deterministic model segments would shift later offsets. Replaying without coverage could then break ENG-21 and SHR-45/48 sealed-segment reconstruction. A separate derived allocation domain already fits the proposal. Document this invariant and extend T6 to compare model bytes after intervening maintenance and isolated sealed-segment repair.

## 2. Invariant analysis

The amended admission lifetime introduces no new architectural root cause. Nonwaiting ordered acquisition unwinds partial reservations. Revision checks defeat ABA. Neither mandatory ranking nor reconciliation relaxes coverage. Legacy writers remain excluded during upgrade.

## 3. Risks and next action

Carry the replay clarification into phase 0 on main (alpha). Design acceptance grants no implementation or release approval.
