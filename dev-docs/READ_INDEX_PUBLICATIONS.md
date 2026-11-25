# Read index: what each publication's change lists hold

26 November 2026. Target `main`, alpha. This is step 0.4 of
[READ_INDEX_IMPLEMENTATION_PLAN.md](READ_INDEX_IMPLEMENTATION_PLAN.md).

The read index learns what a transaction changed from the publication's
lists of created instances and touched slots. This records every place
`database.h` constructs a publication, whether its lists are complete, and how
the index recognises one that is not. Line numbers are those of
`include/gyldan/engine/database.h` at the commit that adds this file.

## Operations

| Operation | Publishes at | Lists | How the index treats it |
|---|---|---|---|
| Ordinary commit (`commit`) | a new change | Complete: every prepared creation and write. | Absorbed. |
| Merge to parent (`merge_unit`) | a new change of the parent | Complete: the merged creations and the planned writes. Store-property writes are not listed, and the index holds no store properties. | Absorbed. |
| Replayed commit (the replay receiver's publish step) | the recorded change | Complete: the candidate's creations and writes. | Absorbed. |
| Root bootstrap, local and replayed | root change 1 | **Empty by requirement** (ENG-122), although it creates the built-in instances. | Never absorbed. See below. |
| Root creation | root change 0 | Empty, and nothing is written. | A root's change 0 is in no range. |
| Child creation, the child's publication | child change 0 | Empty, and nothing is written, so the lists are complete. | A child's range may start at change 0. Its change 1 is an ordinary commit. |
| Child creation, the parent's publication | the parent's current change again | Empty. It writes the child registry, which is metadata. | Not a new change, so nothing is absorbed. |
| Close | the unit's current change again | Empty. It writes metadata only. | Not a new change. |
| Adoption-only replay of a child, and the replayed parent publication | a current change again | Empty, metadata only. | Not a new change. |
| Hydration from storage | each stored change | Read from the lists stored with the generation that first published the change. | Absorbed, except the oldest retained generation. See below. |

A unit's history keeps one publication per change: the first one hydrated or
published at that change. Later publications at the same change carry empty
lists and change metadata rows only. They do not enter the history, so the
index never reads their lists. This is the design's property 1: generations at
one change differ only in metadata.

## Publications the index must not trust

Three cases have lists that do not describe what the change did. Each is
recognised from the publication itself, with no stored-format change.

1. **Root bootstrap.** A unit with no parent, at change 1. The history source
   reports its lists as incomplete (`State::index_history`).
2. **The state before the root's first change.** A root layer's range never
   includes change 0, and a root layer at change 0 reads directly
   (`LayerIndex::admit`, by the stamp's `FirstChange`). A root's range
   therefore starts at change 1 or later and never needs the lists of
   change 1. A child's first change is an ordinary commit with complete
   lists, so a child layer at change 0 is indexed like any other.
3. **The oldest retained generation of a reloaded history.** When a unit is
   hydrated non-incrementally, the oldest generation found may stand in for
   one that was pruned, and its stored lists may be those of a later
   metadata-only publication at the same change. Hydration marks that one
   publication's lists incomplete (`Publication::lists`).

A created instance whose row cannot be read from the publication's storage
also makes that publication's lists incomplete, because the index cannot
learn the instance's concept.

Absorbing a change whose lists are incomplete restarts the layer at the
requested change. The layer then holds nothing from before it.

## Whether a reloaded history can differ

The design asked whether any storage provider can replace a live unit's
history with one whose rows differ from it. In `gyldan-engine` the only
non-incremental path is `hydrate_unlocked` finding that the stored chain no
longer reaches the generation the unit last admitted. Whether a provider can
produce that for a unit that is open and has been read was not established
here: it depends on the storage libraries and the assemblies, which are
reference-only for this work.

The index does not depend on the answer. A reload starts a new lineage, and a
layer captured from the earlier history can neither fill nor be served from an
index of the later one.

## Not covered by the lists

- **Store properties.** They are written by their own record kind and read
  from the front layer only. The index does not hold them.
- **Migration batches.** A staged migration is committed through the ordinary
  commit path, so its creations and writes are in the prepared lists. The
  engine's migration suites run with the index on.
