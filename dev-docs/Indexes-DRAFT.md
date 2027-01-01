# Indexes review brief

Status: DRAFT for dual peer-blind document review. Reviewers judge design readiness only. This package contains no implementation, deployment, release, freeze or change to the existing requirements. Reference target is main (alpha), candidate first slice 0.1.0rc3.

## Original direction

> no - it's time to design and understand the implications

> Why should indexes be part of the property definition? Shouldn't we be able to add and remove indexes independently of the schema?

> So if I create an index on Main, what happens to existing and future overlays? How should index inheritance work?

> What happens with multiple inheritance if one parent explicitly disables an index and the other enables it?

> write a very clear index spec and have it review looped - don't skimp on features but tier them in phases. We could also rebuilt index only on demand on a handle transaction - we'd need to have an index for indexes for each handle. It does being up the issue of cross handle transactions which may cause deadlocks if not resolved in correct order which means we need to have the sequence very closely managed

## Scope and test

Only Engine dev-docs are editable. Review Indexes.md against these directions, the two earlier investigations in this directory and the controlling rules in Engine, Core, Query and Shared. The earlier papers are historical proposals, not binding decisions. The earlier discussion suggested local override, ON winning among parents and administrative independence. These are design choices open to challenge, as are build timing and deployment scope. The observed issue is repeated candidate scans for selective queries. A faster recorder alone does not bound selection work.

Check lifecycle and API semantics cold, then trace T1–T8 as design scenarios. Check physical coverage, durable state, competing writers, queue waits, deletion, crash and restart. An executable implementation and benchmark runs belong to later work. Do not treat them as required evidence of design acceptance. No changes to other components or pushes. Follow workspace AGENTS.md, AGENTS_GWZ.md and the review-loop skill. This workspace has no CurrentProgramCheckpoint or AgentProcessRules. Indexes-ReviewVerdict.md will serve as this document's ledger.
