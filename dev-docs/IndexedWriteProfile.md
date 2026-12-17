# Indexed property writes and original values

18 December 2026. Gyldan Engine on `main` for the next alpha, with no backport.

Updating 100 fields took **11.0% less CPU on zt-rpi** and **13.1% less
on zt-dabeest**. At one sample per second, full headless CPU averaged
3.15% on the Pi and 4.92% on Windows, down 5.2% and 6.4% respectively.
Both machines still exceed the 1% requirement. Further performance
work is deferred.

## Recorder results

| Measurement | Pi before | Pi after | Windows before | Windows after |
| --- | ---: | ---: | ---: | ---: |
| Headless CPU, % of one core | 3.32 | 3.15 | 5.26 | 4.92 |
| Individual runs, % | 3.36, 3.27 | 3.18, 3.11 | 5.26, 5.26 | 5.21, 4.64 |
| Matched replay, CPU ms per append | 12.81 | 11.71 | 17.06 | 17.06 |
| Matched replay, wall ms per append | 25.69 | 24.46 | 19.27 | 17.83 |
| 100 fields, CPU ms per transaction | 25.51 | 22.70 | 13.93 | 12.11 |
| Metrics only, profiled, % of one core | 2.97 | 2.80 | 4.84 | 4.43 |

The replay isolates the writer by using identical captured samples.
The two live runs per build had different process activity and capture
costs. The percentages refer to one logical CPU, with one sample per second.
Each uninstrumented recorder run had zero gaps. The headless requirement
remains under 1%, or 10 CPU ms per second for the complete recorder.

## What changed

The [previous measurement](PropertyWriteProfile.md) covers reusing property
definitions and validation rules. This comparison starts from that code.
Validation now asks the [captured layer](../include/gyldan/engine/model_view.h)
for the instance concept through the same stamped read index used for
property values. When both entries are present and valid, the write needs
no storage reads for the instance or its original value. On a miss, the
first layer resolves its local instance ID once. Parents use their own
pools and indexes. Pending schema changes still take precedence.

The [transaction](../include/gyldan/engine/transaction.h) now records the
original value and final operation number in a single trie entry per slot.
An overwrite reuses the immutable original. Journal refusal discards the
proposed entry. These changes affect in-memory transaction state only.
The journal and database formats are unchanged.

## Remaining costs

| Separate protected live profile | Pi before | Pi after | Windows before | Windows after |
| --- | ---: | ---: | ---: | ---: |
| Processes at last sample | 243 | 244 | 513 | 513 |
| Capture CPU ms | 12.90 | 12.88 | 22.92 | 26.56 |
| Writer CPU ms | 19.96 | 19.37 | 28.65 | 22.92 |
| Overlay transaction start, ms | 0.47 | 0.48 | 0.91 | 0.83 |
| Set calls | 32.30 | 32.83 | 113.97 | 108.03 |
| Set CPU ms | 5.49 | 5.00 | 13.15 | 9.23 |
| CPU µs per set | 169.83 | 152.36 | 115.35 | 85.42 |
| Commit overlay, ms | 7.69 | 7.87 | 8.79 | 7.68 |
| Commit Main, ms | 1.57 | 1.56 | 0.94 | 0.80 |

Thread times are CPU milliseconds per sample from separate instrumented
30-sample runs. Each writer phase excludes nested phases. The set times
include crossing the binding and preparing the pending operation. Windows
uses cycle shares scaled to each thread's CPU time. Counts vary per run.

With identical input, the Pi writer used 8.6% less CPU on average,
improving in three of four pairs. Windows averaged 17.06 ms in both
builds. Its elapsed time fell by 1.44 ms per append. All replays ended
at version 36 with 243 process rows on the Pi and 514 on Windows.

In the separate live profiles, each property set cost about 10% less
on the Pi and 26% less on Windows. Windows also recorded fewer set calls
and spent more time in capture. The Windows replay showed no writer CPU
gain, so the improvement in overall live CPU cannot be attributed entirely
to the Engine change. Capture alone exceeded the full recorder budget on
both hosts. This pass left capture unchanged.

## Controlled transactions

| CPU ms per iteration | Pi before | Pi after | Windows before | Windows after |
| --- | ---: | ---: | ---: | ---: |
| Append 16 stable processes | 4.69 | 4.20 | 2.86 | 2.08 |
| Append 240 stable processes | 4.64 | 4.67 | 2.60 | 2.34 |
| Append 240, change 16 CPU fields | 8.98 | 8.54 | 4.17 | 4.95 |
| Append 240, change 100 CPU fields | 31.22 | 27.58 | 16.41 | 15.36 |
| Append 500, change 100 CPU fields | 34.36 | 30.45 | 17.71 | 16.15 |
| Append 240, replace 29 unknown lifetimes | 78.11 | 75.90 | 50.26 | 46.35 |
| Empty overlay transaction | 1.78 | 1.74 | 2.86 | 2.60 |
| Change one field | 1.37 | 1.24 | 0.78 | 0.65 |
| Change one field and update Main | 2.36 | 2.35 | 1.69 | 1.30 |
| Change 100 fields | 25.51 | 22.70 | 13.93 | 12.11 |
| Change 100 fields and update Main | 26.87 | 23.90 | 14.45 | 12.76 |

The first six rows include the recorder's sample and directory updates.
The isolated transactions use a 240-process overlay. The smallest Windows
cases have few CPU clock ticks, which makes them noisy.

A longer Windows check repeated the one-field and 100-field transactions
450 times per pass and the 16-field append 300 times per pass. Each
variant ran twice in opposite orders. The one-field case averaged 0.94 ms
before and 0.97 ms after. The 16-field append averaged 4.53 and 4.48 ms.
For both, the direction reversed between pairs. The short-run slowdown
for 16 fields did not repeat consistently. The 100-field case fell from
13.96 to 12.17 ms, improving in both pairs.

## Local validation check

A separate Apple Clang Release probe on macOS measured just the set loop
using heap storage and NoJournal. Each transaction updated one numeric
property on 100 distinct existing instances. A second fixture required
nonnegative values. Each build ran twice in opposite orders, with two
warm-up and 100 measured transactions per case. Every preparation produced
100 writes. The timed section excludes preparation and rollback. This
checks transaction work in isolation and does not measure disk performance.

| CPU µs per set | Before | After |
| --- | ---: | ---: |
| Numeric, direct reads | 26.56 | 26.24 |
| Numeric, warm read index | 19.71 | 6.11 |
| Nonnegative rule, direct reads | 26.90 | 27.16 |
| Nonnegative rule, warm read index | 19.74 | 6.10 |

With a warm read index, both cases used about 69% less CPU per set.
Direct storage reads changed little in this probe.

## Reproduction

- Both remote builds used Gyldan Shared `c88e208` with the retained overlay
  writer. The benchmark used the same pinned Gyldan 0.0.0a15 source set on
  both sides. The baseline includes the Engine header changes through
  `e8dd40d`. Only `model_view.h` and `transaction.h` differed between the
  builds. Local Engine checks and the heap probe used `main` at `e8dd40d`
  and the same candidate changes.
- zt-rpi ran GCC Release `-O3 -DNDEBUG` on XFS. zt-dabeest ran MSVC Release
  `/O2` on ReFS with best-effort directory sync. Both selected the provider
  by process in disposable environments. No global installation changed.
- Used the platform-specific Gadren release collectors and the tools from
  Gadren `8164aa0`. Both variants on a host used identical collector code.
  The protected workload used synthetic details and an ephemeral key.
  Neither a viewer nor SSH ran inside the recorder.
- For the live CPU runs, start a fresh monitor in a temporary catalog, wait
  four seconds and measure process CPU divided by elapsed time for 30 seconds.
  Verify the fresh system sample and sequence after the interval. Run in
  before, after, after, before order. Run `profile_headless.py --samples 30`
  with and without `--metrics-only` between pairs.
- For the replay, feed the same 34 captured batches to independent recorder
  processes in that order twice. In each fresh catalog time the last 30
  appends after four warm-ups. Verify sequence 33, no gaps and matching
  final versions and row counts. Keep the captured samples in memory.
- Run `profile_transactions.py` in both orders and average the results.
  Each execution measures 30 complete appends or 60 isolated transactions.

## Checks and separate findings

- All 60 macOS Engine checks passed with the warning adjustment below.
  All 27 selected checks with the read index compiled out passed too.
  The transaction fixture verifies a slot miss with a cached concept,
  zero extra storage accesses when both entries are warm and preservation
  of accepted writes after journal refusal. The source checks and
  changed-line formatting checks passed.
- On Windows 28 Gadren tests passed and four platform cases skipped.
- On the Pi 27 Gadren tests passed and two macOS cases skipped. The
  four Shared Python test processes passed 362 tests. Seven opt-in
  performance cases and one ReFS case skipped. The fork test emitted
  a deprecation warning about forking a multithreaded Python process.

The standard macOS build and subdirectory consumer treat four existing
signed iterator offset warnings in `model_view.h` as fatal. The test builds
kept the diagnostics visible with `-Wno-error=sign-conversion`. The Engine
build also kept its existing missing-field initializer warning exemption.
A separate cleanup could convert offsets in binding and placement code
to the iterator difference type. The warnings did not block the remote
Release builds.
