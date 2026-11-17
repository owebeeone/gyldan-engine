# Engine/Memory testing checkpoint

This post-alpha checkpoint is for testing ordinary Engine/Memory behavior.
It does not require a power-off recovery or native storage rebuild. The local
`gyldan-alpha-0.0.0` tag remains the original development snapshot; subsequent
fixes are ordinary commits and do not move that tag.

## Pinned sources

- Workspace lock: `268ca689da662f6f16bbd7c85f1592d576e65c82`.
- Engine: `091ffe24ff80642522bb7da375a9b7099ab35795`.
- Memory: `1f6d7da0cd32b7f2e0fb263d36f9daff60f106a1`.
- GCI source snapshot: `b5e310b9d812010c349d289ed70a9ecbe729143c32f72fb153467ca3e0d4d20c`.

The 505-file GCI input contains committed sources and their pinned dependencies.
Later concurrent Shared/provider changes are outside this checkpoint. The local
isolated copy is at `gyldan-memory/build/wcp/source`, with dependency sources in
`_gci_deps` and the commit inventory in `../checkpoint.json`. From that source
directory, using an installed C++23 toolchain and CMake 3.25 or newer:

```sh
cmake --preset debug -DGYLDAN_DEPENDENCY_ROOT=E:/projects/limbo/gyldan-wz/gyldan-memory/build/wcp/source/_gci_deps
cmake --build --preset debug --parallel 2
ctest --preset debug
```

If relocated, use the new absolute path to `_gci_deps`. Use `release` for the
corresponding Release configuration. On the Pi, one
compiler job avoids competing with other builds. The test configuration can
fetch its pinned GoogleTest dependency; an existing cache also works.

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
GCI passed all 13 profiles: 24 configurations and 1,360 CTest cases, with no
failures, errors or skips. This covers Windows 10/11, WSL GCC/Clang, Raspberry
Pi and macOS arm64/x86_64, plus GCC/Clang ASan+UBSan. The macOS x86_64 profile
uses Rosetta on Apple Silicon. Exact compilers, source/install consumers,
JUnit artifacts and report directories are recorded in
[VALIDATION.md](VALIDATION.md).

Native power-loss durability, crash-cut recovery, sealed restart, native
rebuilding and multiprocess qualification remain Shared/provider work. They
are not acceptance gates for this Memory testing checkpoint. Query indexes,
migrations and space reclamation remain the existing deferred features.
