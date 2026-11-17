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
Use the later working checkpoint commits for Engine/Memory testing. The GCI
input below includes the revised same-session policy and portable test oracle.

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

## Archived local evidence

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

## GCI working checkpoint

Pinned sources:

- Workspace lock: `268ca689da662f6f16bbd7c85f1592d576e65c82`.
- Engine: `091ffe24ff80642522bb7da375a9b7099ab35795`.
- Memory: `1f6d7da0cd32b7f2e0fb263d36f9daff60f106a1`.
- GCI snapshot: `b5e310b9d812010c349d289ed70a9ecbe729143c32f72fb153467ca3e0d4d20c`,
  505 committed-source files including pinned dependencies.

Machine groups ran concurrently; profiles within each host ran sequentially.
GCI's normal workers checked the source, compiler identity and architecture,
configured C++23, built, ran CTest and installed the packages. The suites include
standalone public headers, structure models, Core conformance and four
source/installed-package consumer checks per configuration. Login and compiler
configuration remains outside the tracked source.

| Profiles | Compiler | Configurations | Result |
| --- | --- | --- | --- |
| `win11-x64-ntfs`, `win11-x64-refs` | MSVC 19.44.35228 | Debug, Release | Passed |
| `win10-x64-ntfs`, `win10-x64-refs` | MSVC 19.33.31630 | Debug, Release | Passed |
| `wsl-gcc` | GCC 14.3.0 | Debug, Release | Passed |
| `wsl-clang` | Clang 18.1.8 | Debug, Release | Passed |
| `macos-arm`, `macos-x86` | Apple Clang 21.0.0 | Debug, Release | Passed |
| `rpi-xfs`, `rpi-btrfs` | GCC 14.2.0, aarch64 | Debug, Release | Passed |
| `rpi` | GCC 14.2.0, aarch64 | Debug, Release | Passed on retry |
| `wsl-gcc-sanitize` | GCC 14.3.0, ASan + UBSan | Sanitize | Passed |
| `wsl-clang-sanitize` | Clang 18.1.8, ASan + UBSan | Sanitize | Passed |

The actual CTest JUnit artifacts confirm **1,360 passed test cases across 24
configurations and 13 profiles**, with **zero failures, errors or skips**.
There are 56 cases per Windows configuration and 57 per POSIX configuration.
These totals include 22 Debug/Release configurations and two sanitizer
configurations; they do not count the earlier failed primary Pi build.

The macOS x86_64 binaries ran through Rosetta on Apple Silicon; this does not
qualify native Intel hardware. Filesystem profiles exercise heap Engine/Memory
builds and tests, not native database persistence. Concurrent Shared/provider
edits made after the pinned commits are outside this checkpoint.

Report directories under `~/.gci/runs/`:

| Directory | Evidence |
| --- | --- |
| `20261117-174301-accept-cwxnv5sw` | Windows 11, WSL GCC/Clang and both sanitizers |
| `20261117-174302-accept-twe6mhsq` | Windows 10 NTFS/ReFS |
| `20261117-174302-accept-s8we25ow` | macOS arm64 and Rosetta x86_64 |
| `20261117-174305-accept-3q7ik0b3` | Pi XFS/Btrfs and failed initial primary attempt |
| `20261117-175328-accept-fa7v2zb5` | Primary Pi retry |

The initial primary Pi build exhausted compiler temporary space on the SD
filesystem. Its retry uses the identical snapshot, a roomier lab-disk cache
and one compiler job. The failed log is retained; it is not counted as a pass.
Raw JUnit XML is collected locally in `gyldan-memory/build/gci-junit/`, with
the parsed inventory in `gyldan-memory/build/gci-junit-summary.json`.

Earlier snapshots `bc6881ba45fb` and `f216f6b887f0` exposed portable-header,
test-warning and consumer-example issues that were corrected before this
checkpoint. Their results do not qualify the revised same-session policy.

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
