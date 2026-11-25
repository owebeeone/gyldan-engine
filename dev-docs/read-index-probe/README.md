# Read index probe

26 November 2026. The sources, runners and outputs of the probe that
[READ_INDEX_DESIGN.md](../READ_INDEX_DESIGN.md) takes its figures from.

This is reference material. It is not production code, it is not built by
any target, and it does not follow the coding standards. It is kept so that
an implementer can see what was measured and how.

## Baselines

The probe was built from scratch copies of repository files. Files that
existed are kept here as patches against these revisions:

- `gyldan-engine` `5fe303c`
- `gyldan-shared-py` `c7b475a`

Each patch was checked: applied to its baseline file, it reproduces the
probe's copy exactly.

## Contents

| Path | What it is |
|---|---|
| `engine/read_index_probe.h` | The layer index: per-layer entries, touch marks, values by segment, the registry by database identity. New file under `include/gyldan/engine`. |
| `engine/read_index_derived.h` | Derived schema facts keyed by schema state. New file under `include/gyldan/engine`. |
| `engine/model_view.h.patch` | Slot, instance, key-listing and concept-members lookups routed through the index. |
| `engine/schema.h.patch` | Ancestry, definition references, definitions and single-property lookup served from derived facts. |
| `engine/database.h.patch` | The history lookup given to `current()`, and the direct concept lookup. |
| `binding/read_index_probe.h` | The earlier binding-level result cache. New file under `native`. |
| `binding/core_provider.h.patch`, `binding/module.cpp.patch` | The binding cache wired in, and the operations that switch the probes and report their counters. |
| `build.sh` | The single-translation-unit build of the binding against the patched headers. |
| `runners/` | The Python scripts that drove each measurement. |
| `evidence/` | The outputs the design's Evidence section cites, one file per row. |

## Limits

- `build.sh` and the runners hold absolute paths to the session scratchpad,
  to a local build cache and to a local copy of the viewer catalog. They do
  not run as they are.
- The catalog copies the runners read are not kept. The outputs name that
  catalog's handles.
- Two sampling profiles, about 390 MB together, are not kept.
- The probe did not implement restart rules, schema epochs, the
  publication stamp, the lineage counter, locking outside the fetch, or a memory bound. The
  design's "What was not tested" section lists the rest.
