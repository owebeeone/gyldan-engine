# Engine/Memory testing checkpoint

This post-alpha checkpoint is for testing ordinary Engine/Memory behavior.
It does not require a power-off recovery or native storage rebuild. The local
`gyldan-alpha-0.0.0` tag remains the original development snapshot; subsequent
fixes are ordinary commits and do not move that tag.

## Available for testing

- Heap database ownership, fresh sessions, root bootstrap at change 1 and
  independent child change numbers.
- Schema and data writes, commit/rollback, overlay/COW children, retained
  snapshots, queries, history and validated merges.
- Logical journal capture and replay through the same Engine model.
- Configured allocation limits with named errors, including values larger
  than the former trusted-record decoder budgets.
- Known noncommitted staging-I/O rollback and a new transaction in the same
  open session. Only the failed unit is rolled back; other units remain usable.

An explicit failed transaction stays open and read-only at its starting view
until `commit()` or `rollback()` acknowledges it. That call ends the attempt
and rethrows the original failure once. A later begin uses a new attempt UUID.
BEGIN/lifecycle/merge failures end at the failing API call, without a phantom
transaction that the caller must close. Captured immutable views keep their
own snapshots. Commit-I/O uncertainty retains its distinct Core contract.

The optional `journal.recover_after_staging_failure(unit, old_attempt)` hook
runs under newly acquired storage authority before new UUID/journal-attempt
effects. Native journals replace a stopped writer internally; Memory's normal
NoJournal/CaptureJournal already create fresh attempts. Recovery refusal is
retryable and does not consume a new attempt. This is ordinary failure handling,
not a power-off recovery rebuild.

`JournalError` preserves phase, original/cleanup causes and diagnostic handle
and attempt UUIDs. A binding maps only staging + I/O + known noncommit to the
Python `StagingIOError` contract; a generic `OSError` is insufficient evidence.
Python wrapper fault-adapter tests are separate from native binding integration.

## Qualification and limits

The 16 provider regression groups pass strict MSVC Debug and Release, including
same-session retry, both end acknowledgments, independent unit writers, repair
refusal without UUID consumption, lifecycle failures and error context.
The complete local suite, source/install consumers and current platform matrix
are recorded in [VALIDATION.md](VALIDATION.md). Pending matrix results are not
represented as passed checks.

Native power-loss durability, crash-cut recovery, sealed restart, native
rebuilding and multiprocess qualification remain Shared/provider work. They
are not acceptance gates for this Memory testing checkpoint. Query indexes,
migrations and space reclamation remain the existing deferred features.
