# Engine validation

17 November 2026. See the current [testing checkpoint](TESTING_CHECKPOINT.md).
Validation of the first Engine implementation with Memory
as its heap driver. No GitHub Actions run or check is part of this work.

## Working post-alpha checkpoint

The corrected checkpoint passes **52/52** complete local MSVC Release tests
(23.23 s), **4/4** source/installed-package consumers (39.43 s), and the
provider/journal focus under GCC Release (**2/2**, 3.43 s). The provider's
16 regression groups also pass MSVC Debug (49.12 s) and Release (3.93 s).
This includes unit-local known-staging rollback, one end acknowledgment,
same-session retry, stopped-writer recovery under authority, independent
writers and diagnostic context. Power-off recovery/rebuild is not a gate.

The original `gyldan-alpha-0.0.0` tag is preserved as a development snapshot.
Use the later working checkpoint commits for Engine/Memory testing. The
cross-platform rerun for that correction is separate from the older archived
runs below; those older runs do not qualify the revised same-session policy.

## Implementation exercised

- Real Generations heap storage, object table, B+ tree, radix and Grow bindings;
  persistent model roots and immutable retained views.
- Core bootstrap at root change 1, independent child numbering, both child
  modes, transaction-start ancestry, publication and rollback.
- Schema-as-data, inherited reference validation, scan queries with owned
  descriptors, layer-relative history and atomically validated merges.
- Logical capture and resolved replay, streaming single-change validation,
  trusted adoption, lazy child isolation and provider capability hooks.
- Named outcomes, retained failure reads and fault/refusal cleanup. Merge
  authority is held on both participating units.
- Counted cost regressions: zero provider reads during transaction preparation,
  first-use schema caching, no ordinary-value read cache, and incremental
  foreign publication refresh independent of older history length.

## Local evidence

MSVC Release passed the combined 51-case Engine/Memory CTest suite before the
last isolated merge-staging regression was added. This includes the current
16 Core provider cases and 16 exported structure-model cases on checked and
unchecked heap stores. The final GCI snapshot below includes that last
regression and reruns the complete suite.

The provider's 13-group focused MSVC Debug test passed after the merge-staging
fix (45.52 seconds). All four source/installed consumer checks passed after
correcting the typed payload example (37.66 seconds). These results do not
stand in for the acceptance rerun after the remaining review corrections.

Focused checks also passed with MSVC Debug and WSL GCC 14, including real
parent/child/grandchild fork refusal and destruction, public Memory
capture/replay with writable continuation, source/install consumers, independent
header compilation and source rules. Individual structure-model oracles are
reused from their owner repositories; they are not copied into this project.

## GCI

Checkpoint snapshot: **f216f6b887f0**, 487 files. Machine groups run concurrently;
profiles within each host run sequentially. The matrix includes Debug and
Release, package/source consumers, and GCC/Clang ASan+UBSan profiles. Machine
login/compiler configuration stays outside the tracked source.

This snapshot exposed a typed-integer mistake in Memory's consumer example;
the corrected example subsequently passed all four local source/install
consumer checks. It also precedes the final review corrections for lifecycle
outcomes, trusted Core record-construction budgets, storage-limit diagnostics
and accepted no-op record delivery. It is not the final acceptance snapshot.
Record the replacement snapshot and completed report IDs before claiming
platform acceptance.

The preceding checkpoint `bc6881ba45fb` passed WSL GCC/Clang. It exposed and
led to fixes for a Mac entropy declaration, an older-MSVC test include and an
MSVC Release test-hook warning. Simultaneous Pi filesystem builds hit their
deadlines under load; the final run serializes those profiles.

## Limits

Memory establishes model and in-process publication semantics. Native power-loss
durability, sealing, file recovery and multiprocess qualification belong to
Shared and its providers. Query indexes, migrations, reclamation,
multiple-parent handles and automatic larger segments remain deferred under
the requirements. Known noncommitted staging-I/O now follows the human's
base-visible rollback and one end-error acknowledgment, separately from
commit-I/O uncertainty. Same-session retry uses internal stopped-writer recovery;
the supplied Memory journals do not generate native I/O failures. Native
power-off recovery/rebuild qualification is outside this testing checkpoint.
