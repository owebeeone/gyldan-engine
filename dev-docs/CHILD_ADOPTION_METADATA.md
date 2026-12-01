# Parent-owned child definitions

17 November 2026. A committed parent checkpoint now retains the complete
`UnitDefinition` of each child it creates. Shared can use this as birth and
mode authority when restarting from a sealed checkpoint, without reading older
parent journal records or opening unrelated child files.

`UnitMetadata<Storage>::child_definition(parent_view, child_uuid)` returns an
owning optional definition. It reads the fixed parent descriptor, the selected
child's keyed definition, its ordinal adoption row and its indexed birth
coordinates. It does not enumerate other definitions or open a child store.
Absent proof returns `nullopt`; callers must obtain another admitted proof or
fall back to full replay. Invalid ownership, ordinal, mode or birth metadata
throws named `base::Damaged`; storage I/O retains its original error.

Live creation, complete child replay and adoption-only parent replay pass the
actual Engine creation definition to `write_adopting_child`. The parent
transaction appends its ID, definition and birth rows together. It validates
the unchanged parent identity/change, exact next ordinal and creation view.
The definition stores the real child mode, ordinal-derived label and complete
parent-through-root birth view. Later reads require its birth coordinates to
remain within the parent's own and ancestor history bounds.

Normal numbered publications and close operations preserve the existing rows
without loading or rewriting them. A private candidate or staging failure
cannot publish a definition or consume the committed ordinal. Historical
parent views retain their original registry and definitions.

The fixed descriptor has an explicit version:

| Format | Fixed descriptor | Definition proof |
| --- | --- | --- |
| Legacy v1 | Original 90 bytes | Existing ordered child UUIDs remain readable; no definition is invented. |
| v2 | The original fields followed by an eight-byte version word with value 2; 98 bytes total | Separately indexed, canonical-pool-backed definition and birth rows. |
| v3 | The original fields, version 3 and two eight-byte history block counts, 114 bytes total | The v2 child registry layout and packed creation and touch history. |

Existing descriptor offsets and ordered UUID rows remain unchanged. Each new
definition is keyed by the child's parent-local UUID pool ID. Its one-based
ordinal is checked against the authoritative UUID row before returning proof.
Names and UUIDs use the parent's canonical pool; a variable-size label or
ancestry is not embedded in the fixed descriptor.

An ordinary rewrite of a legacy descriptor remains v1. A later real adoption
uses the current version and stores the new child's definition. Existing
legacy children retain their UUID adoption authority. Birth proof is absent
for those children. The immutable alpha checkpoint retains its original
descriptor and history.

Focused validation passed the complete Engine database executable, unit
metadata executable and source rules on MSVC 19.44 Debug (about 59 seconds
for the two executables) and local WSL GCC 14.3 Debug (3/3, about 26 seconds).
The regressions cover actual live/full/adoption-only replay publication,
fresh-owner reopen, blocked unrelated child files, commit/rollback retention,
known staging-I/O failure and same-session retry, indexed lazy reads, mixed
legacy/current metadata, ordinal ownership and ancestor birth bounds. The full
platform/filesystem GCI matrix remains to be run from the final shared source.
