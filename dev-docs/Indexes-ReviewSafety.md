# Indexes — SAFETY-AXIS REVIEW

**Review object:** Engine `dev-docs/Indexes.md`, proposed design for main (alpha), candidate 0.1.0rc3, 2027-01-01  
**Baseline:** Start and end `git rev-parse HEAD` matched exactly for all four repositories. Sources read with `git show HEAD:`.

| Repository | Start and end SHA |
|---|---|
| gyldan-engine | `cae0949c1b3408c67b7fca70273bd8a7fcc40249` |
| gyldan-core | `42a95900dc71ec4471f79875b89cdfe4cabf964e` |
| gyldan-shared | `d6c8334f1d5cb89e8a2c1fa7f5fe59dc26690d1d` |
| gyldan-query | `2acc9a6e1a669c3f8dd064178b1037b021b65cc2` |

**Date:** 2027-01-01  
**Axis:** Safety under contention, failure, recovery and mixed versions. Independent, adversarial, read-only. The other axis runs in parallel. Nothing here relies on it. Filed verbatim by the lane owner.

**Verdict: NO-GO** — Three P2 findings block. I pre-commit to GO on a revision that resolves P2-1 through P2-3 as specified.

---

## 0. Evidence base

Read `dev-docs/Indexes-DRAFT.md`, `Indexes.md` §§1–9 including T1–T8, relevant sections of `PROPERTY_INDEX_DESIGN.md`, `LIVE_POPULATION_QUERIES.md`, Engine and Shared `DESIGN.md`, and `REQUIREMENTS.md` covering ENG-32–39, 51a, 62–63, CORE-40–48, 143–146, 151, SHR-21–28, 52, 62–65, 72–74, 100, 102 and QRY-10–15, 20–26. No builds or mutations.

## Problem, requirement provenance, and scope

The brief requests independent index administration, inheritance, phased demand building and safe reservation sequencing. Repeated candidate construction for 523 live owners among 33,157 supports selective access. Cursor reuse alone leaves the first scan. The fixes below require only Engine design clarifications. Other components supply existing contracts. No infrastructure or implementation prerequisite is added.

## 1. Findings

### [P2-1] Deletion lacks a shared publication fence

`Indexes.md` lines 99, 107, 111–113 assume existing deletion exclusions. SHR-72 specifies durable Main authority and file removal, without naming a victim reservation. B can pass final validation, Main commit deletion, then B publish policy or a directory after cleanup. Require Shared deletion to exclude victim publication through durable deletion and require subsequent writers to see durable deletion even before Main republishes, or defer concurrent deletion support explicitly. Extend T7 by pausing B after final validation and crashing Main after journal sync. Verify no orphan resurrection or post-deletion success.

### [P2-2] Retained reads depend on fresh administrative capture

Lines 51, 68 and 76 require policy capture even before scanning. After uncertain commit, fresh recovery can replace the incarnation while the old session retains pending creations. A fresh policy lookup can fail or require resolving new publication state, defeating ENG-38, CORE-143 and SHR-52/100. Specify Engine retained reads using captured base plus pending delta without live policy or root lookup. Extend T6 with uncached stale reads during rebuild and after allocation reuse. Verify old pending answers survive and mutations refuse.

### [P2-3] Callback mutation guard misses writer-free assessments

Lines 43, 108 and 112 prohibit transaction widening and additional writers during prepare. ENG-51a assessment opens no writer. Its report callback can therefore satisfy the stated admission checks for `enable` or `ensure`, violating CORE-151 and ENG-51a. Require Engine to reject every index mutation during runner or report execution before provider state changes or acquisition. Extend T4 with both callbacks attempting policy and maintenance operations outside transactions. Verify unchanged revisions, directories and leases.

## 2. Invariant analysis

Opposing acquisition and late maintenance contention unwind without waiting under IX-15. Non-repeating revisions defeat policy ABA. IX-9 rejects parent-only coverage after overrides. IX-12 preserves journal truth across publication failure. The compatibility gate excludes concurrent legacy writers during upgrade.

## 3. Risks and next action

Administrative durability and capability negotiation remain implementation gates. Revise the three safety rules and associated acceptance cases in Engine `dev-docs/Indexes.md` for main (alpha).
