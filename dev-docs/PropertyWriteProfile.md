# Property write costs

18 December 2026. Gyldan Engine on `main` for the next alpha, with no backport.

Updating 100 properties used **9.3% less CPU on the Pi** and **11.3% less
on Windows**. On identical recorder inputs, CPU per append fell by 2.5% on
the Pi and 9.8% on Windows. The Pi replay improvement was small compared
with run-to-run variation. The full headless recorder used 7.1% less CPU
on the Pi. Windows was essentially flat, with the two pairs pointing in
opposite directions.

## Recorder results

| Measurement | Pi before | Pi after | Windows before | Windows after |
| --- | ---: | ---: | ---: | ---: |
| Headless CPU, % of one core | 3.44 | 3.19 | 4.74 | 4.77 |
| Individual runs, % | 3.50, 3.37 | 3.13, 3.26 | 4.69, 4.79 | 4.64, 4.90 |
| Matched replay, CPU ms per append | 13.30 | 12.96 | 21.22 | 19.14 |
| Matched replay, wall ms per append | 26.24 | 25.73 | 22.92 | 21.48 |
| 100 fields, CPU ms per transaction | 27.87 | 25.28 | 14.97 | 13.28 |
| Metrics only, profiled, % of one core | 3.05 | 2.86 | 5.47 | 4.74 |

The replay isolates the writer by using identical captured samples.
The two live runs per build had different process activity and capture
costs. The percentages refer to one logical CPU, with one sample per second.
Each uninstrumented recorder run had zero gaps. The headless requirement
remains under 1%, or 10 CPU ms per second for the complete recorder.

## What changed

A transaction reuses resolved [property definitions and prepared validation
rules](../include/gyldan/engine/schema.h). It checks each incoming value and
resolves reference targets against the current pending view. Accepted schema
changes disable definition reuse. Candidate and staged schema validation
use their own view.

[Previous-value reads](../include/gyldan/engine/transaction.h) reuse the
first layer's instance and property IDs. A missing local slot still goes
through [layer resolution](../include/gyldan/engine/model_view.h). Parents
have independent intern pools. A root or one distinct parent needs no
temporary map to eliminate repeated handles. An ordinary scalar assignment
also avoids constructing a view to calculate keyed placement.

## Remaining costs

| Separate protected live profile | Pi before | Pi after | Windows before | Windows after |
| --- | ---: | ---: | ---: | ---: |
| Processes at last sample | 244 | 244 | 514 | 514 |
| Capture CPU ms | 13.07 | 12.76 | 28.12 | 22.40 |
| Writer CPU ms | 21.33 | 19.90 | 25.52 | 27.60 |
| Overlay transaction start, ms | 0.47 | 0.47 | 0.75 | 0.83 |
| Set calls | 34.27 | 32.37 | 104.70 | 114.80 |
| Set CPU ms | 6.54 | 5.49 | 11.96 | 11.73 |
| CPU µs per set | 190.87 | 169.59 | 114.26 | 102.14 |
| Commit overlay, ms | 7.98 | 7.72 | 7.83 | 9.61 |
| Commit Main, ms | 1.49 | 1.57 | 0.88 | 0.92 |

Thread times are CPU milliseconds per sample from separate instrumented
30-sample runs. Each writer phase excludes nested phases. The set times
include crossing the binding and preparing the pending operation. Windows
uses cycle shares scaled to each thread's CPU time. Counts vary per run.

The cost of a set fell about 11% on each host. The Windows candidate run
also issued more sets and spent more CPU committing the overlay, so the
writer as a whole took longer in that live profile. On identical inputs
the Windows writer improved in three of four pairs. The Pi cases also
improved in three of four pairs. All four replay passes per build ended
at version 36 with 245 process rows on the Pi and 509 on Windows.

Capture by itself exceeded the full 10 ms budget on each host. For the
next Engine experiment, measure encoding and storing ordinary updated
slots together at commit. The live profiles show 7.72 and 9.61 ms for
the entire overlay commit. They do not establish how much of that cost
batching could remove. No capture or commit implementation changed here.

## Controlled transactions

| CPU ms per iteration | Pi before | Pi after | Windows before | Windows after |
| --- | ---: | ---: | ---: | ---: |
| Append 16 stable processes | 4.38 | 4.26 | 3.39 | 2.86 |
| Append 240 stable processes | 4.76 | 4.62 | 2.60 | 2.60 |
| Append 240, change 16 CPU fields | 9.46 | 8.95 | 4.69 | 5.21 |
| Append 240, change 100 CPU fields | 33.07 | 30.85 | 17.19 | 14.84 |
| Append 500, change 100 CPU fields | 36.52 | 33.52 | 20.83 | 17.45 |
| Append 240, replace 29 unknown lifetimes | 80.26 | 78.09 | 48.96 | 45.83 |
| Empty overlay transaction | 1.73 | 1.71 | 2.86 | 2.73 |
| Change one field | 1.28 | 1.27 | 1.17 | 1.04 |
| Change one field and update Main | 2.38 | 2.35 | 1.04 | 2.21 |
| Change 100 fields | 27.87 | 25.28 | 14.97 | 13.28 |
| Change 100 fields and update Main | 29.47 | 26.47 | 16.80 | 13.28 |

The first six rows include the recorder's sample and directory updates.
The isolated transactions use a 240-process overlay. The smallest Windows
cases have few CPU clock ticks, which makes them noisy.

Two Windows cases that appeared slower received additional runs in both
orders. With 900 iterations per pass, a one-field overlay change plus
the Main update averaged 1.73 ms before and 1.78 ms after. The direction
reversed between pairs. With 300 iterations per pass, appending 240
processes with 16 CPU changes averaged 4.95 ms before and 4.66 ms after.
The larger slowdown suggested by the short runs did not repeat.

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
| Numeric, direct reads | 61.17 | 29.41 |
| Numeric, warm read index | 28.73 | 21.09 |
| Nonnegative rule, direct reads | 60.63 | 28.80 |
| Nonnegative rule, warm read index | 27.62 | 21.40 |

## Reproduction

- Both remote builds used Gyldan Shared `c88e208` with the retained overlay
  writer. The benchmark used the same pinned Gyldan 0.0.0a15 source set on
  both sides. Only the three modified Engine headers differed. Local
  Engine checks and the heap probe used the current `main` base `e656cbe`.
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

- On macOS all 60 Engine checks passed after the warning accommodation
  below. All 27 selected checks with the read index compiled out passed
  too. The transaction tests count local intern lookups, exercise different
  parent and child intern IDs and check that cached references and validators
  still reject invalid writes. The source rules and changed-line formatting
  checks passed.
- Windows passed 28 selected Gadren tests with four platform skips.
- On the Pi 27 selected Gadren tests passed, with two macOS-only skips.
  Four isolated pytest processes passed 362 Shared Python tests. Seven
  opt-in performance cases and one ReFS case skipped. A fork test emitted
  a Python deprecation warning for forking a multithreaded process.

The standard macOS build and subdirectory consumer treat four existing
signed iterator offset warnings in `model_view.h` as fatal. Reran the
checks with `-Wno-error=sign-conversion` while keeping the warnings visible.
The offsets are in binding and placement code outside the changed lines.
A separate cleanup could convert offsets to the iterator difference type
before addition. These warnings did not block either remote Release build.
