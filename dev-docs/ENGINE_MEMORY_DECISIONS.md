# Engine and Memory: agreed decisions

17 November 2026. This records the decisions made in this Engine/Memory design
conversation. It is the decision baseline for the implementation plan. It does
not claim that Engine or Memory is implemented, that tests have passed, or that
the existing source APIs have changed.

Where an older requirement, design or provider sketch still describes a
different choice, that text needs reconciliation with this record. In
particular, the earlier direct, unjournalled change-0 baseline, global
cross-handle creation-order alternative and unvalidated merge alternative are
superseded by the decisions below. This document changes no provider implementation or
unrelated repository.

## One Engine, with Memory as its first driver

- Implement the complete nondeferred Engine behavior using Memory as the first
  assembly and test driver. Memory supplies heap-backed storage, unit ownership,
  UUID sources, writer authority and the journal collaborators.
- The model, reads, transaction building, application, history, schema checking,
  query execution and merge logic belong to Engine. Memory does not implement a
  second model.
- Shared will later supply its native collaborators to the same Engine.
  File, mapping, operating-system lock and native recovery behavior must not be
  embedded in Engine algorithms.
- Memory must implement normal publication and logical journal capture/replay
  semantics. Native durability, power-loss recovery, mapped reopening and native
  sealing proofs are **not Memory-completion gates**. Their interfaces must
  remain compatible with later Shared integration.
- No GitHub Actions runs or checks are part of this work. Cross-platform
  execution, when implementation is authorized, uses GCI.

Relevant existing contracts: [Engine requirements](REQUIREMENTS.md),
[Memory requirements](../../gyldan-memory/dev-docs/REQUIREMENTS.md), and
[Memory design](../../gyldan-memory/dev-docs/DESIGN.md).

## Recorded Core bootstrap is root change 1

The latest Core decision, agreed 17 November 2026, supersedes the earlier
direct, unjournalled change-0 baseline discussed in this conversation. Root
creation remains an unnumbered lifecycle operation. It is followed by an
ordinary transaction creating Core's fixed `concept`, `property` and property
definition instances through ordinary model records. This bootstrap commits as
root change **1**. A root request returns only after it completes, with ready
local version 1; the first changing caller transaction takes root change **2**.
A no-change caller transaction returns the current number and consumes none.

Builtin instance UUIDs still come from Core's fixed manifest rather than being
redrawn. Where records are captured, root creation precedes the numbered
bootstrap unit. Replay creates the built-ins from those recorded operations;
it does not initialize a second baseline from the current manifest or invent
missing builtin operations. Later application ontology and data use the same
ordinary transaction, record and replay path.

A child inherits the built-ins through its captured ancestry and runs no
separate bootstrap. Its initial local number is **0**, and its first changing
transaction takes **1**, independently of its parent's number. Child creation
and other unnumbered lifecycle operations do not consume a model change.

There is no additional baseline compatibility/version marker, fingerprint or
baseline-version record. If a required baseline UUID is missing, fail at the
appropriate validation boundary. Do not invent a replacement UUID or silently
manufacture the missing definition.

The superseding numbering/journalling choice does not reopen the marker
decision. Existing record-format or Catalog format mechanisms are not a reason
to add a new baseline marker.

Core's current baseline vocabulary is in
[builtins.h](../../gyldan-core/include/gyldan/core/builtins.h). CORE-77 and its
resolved open decision 5 specify the numbering in
[Core requirements](../../gyldan-core/dev-docs/REQUIREMENTS.md); ENG-80 in
[Engine requirements](REQUIREMENTS.md) carries the Engine rule.

The logical database UUID, handle UUID and runtime database identity remain
distinct concepts. No capture/replay envelope may infer the database UUID from
the root handle UUID merely because the two can be equal in an existing policy.
See [Core identities](../../gyldan-core/dev-docs/PROVIDER_API.md).

## Child creation and committed adoption

Creating a child while its parent has an open transaction is refused with
`core::StateError(core::StateFault::transaction_open)`. Check this before drawing
a UUID, opening a journal attempt, invoking the unit factory or changing any
storage. This resolves the earlier first-build open decision about child
creation during a parent transaction.

Successful child creation is an unnumbered parent lifecycle publication. The
parent's committed root atomically installs the child-adoption entry, ordered
child list and next-child ordinal. A failure exposes none of that candidate and
consumes no committed child label. Prepared child resources remain private
until the parent's adoption is committed.

Engine's published parent metadata determines which children exist and their
order. A factory registry or Catalog inventory may describe physical resources;
it is not child-existence authority and must not expose orphan prepared units.

## Transaction checkpoints and copy-on-write

Each published transaction checkpoint must retain the complete state needed to
read that transaction and start the next one. This includes:

- the allocator's allocation mark, with the provider metadata needed to
  interpret and restore it;
- the object-table radix top and its root metadata, including height, together
  with the next object ID;
- the UUID tree's root and the binding/directory state needed to resolve it,
  rather than only a bare top pointer;
- the corresponding roots/state of the other model structures; and
- a link to the previous transaction checkpoint.

The final state reuses unchanged copy-on-write roots and subtrees. A root or
object that needs a new version is copied before mutation; later mutations of
the transaction's own copy reuse it. Previously published checkpoints are not
patched into new states. Rollback returns to the prior published allocator and
root/state checkpoint, with the provider's abandonment rules.

These are logical contents of the transaction checkpoint. Their exact physical
packing is not settled here. Provider-owned reference types and field operations
must remain valid across any indirection used to store the complete bundle.
For example, the proposed Base anchor plus object-table engine-root ID remains
a composition to prove, not an already supplied conversion between wrapped and
unwrapped fixed references.

Current implementation boundaries to use when refining that composition:

- [Generations API](../../gyldan-generations/dev-docs/API.md): allocation marks,
  roots, immutable generations and the prepared publication boundary.
- [Object-table API](../../gyldan-object-table/dev-docs/API.md): complete table
  state export, owner publication, `complete` and `discarded`.
- [B+ tree API](../../gyldan-bplus-tree/dev-docs/API.md): tree StoredRoot plus
  binding StoredState and its reservation/domain information.
- [Grow-list API](../../gyldan-grow-list/dev-docs/API.md): explicit domain and
  typed stored list/history references.

Sharing those libraries' physical directories is not established by this
decision. Do not assume that their different ID reservation and slot-value
contracts already provide a common binding.

## Capture full ancestry when a transaction starts

At transaction start, capture the complete ancestry view: the nominated
handle's state and the relevant state of every ancestor, not merely its direct
parent. Retain that capture in the persistent transaction/checkpoint metadata
and in the logical journal information required for replay.

Later commits in any layer do not retarget the transaction. Its validation,
reads and eventual application use the view it captured, together with its own
logical pending changes. A fresh operation or transaction can capture a newer
view according to the handle's mode.

The journal contains logical operations, transaction identities and the
captured ancestry required to reproduce the chosen effects. Replay does not
redraw UUIDs, reconsider merges or no-op decisions, or substitute whatever
ancestor state happens to be current when replay runs.

Memory must support the logical recording and replay route even when its
default journal discards records. Capturing and scripted-failure journals use
the same semantic Engine boundary. Native record framing, durable file writes
and crash recovery remain later Shared/Journal validation.

See ENG-20 through ENG-39 and ENG-130 through ENG-133 in
[Engine requirements](REQUIREMENTS.md), the current
[Core record encoding](../../gyldan-core/dev-docs/RECORD_ENCODING.md), and
MEM-6/MEM-7 in [Memory requirements](../../gyldan-memory/dev-docs/REQUIREMENTS.md).

## Alternating publication slots

The agreed publication layout uses the first two 4 KiB regions as alternating
publication slots. The first region also contains the stable Catalog file
header. The Catalog header has integrity protection independent of each
mutable publication record; publishing a transaction does not rewrite the
stable identity header.

Each publication record needs a valid sequence, transaction/checkpoint address
and integrity check. Validation must distinguish the stable file header from
the alternating publication records, reject invalid addresses/records, and
identify the newest valid publication. Do not treat an unvalidated address as
the current transaction.

Memory may use the same scheme. Exercising that representation and normal
publication in heap memory establishes no claim of atomic disk writes or
native durability. The native write/sync/crash protocol is validated when
Shared exists.

Exact record offsets, covered bytes and format-fitting checks remain
implementation details to prove against the
[Catalog common header](../../gyldan-catalog/dev-docs/COMMON_HEADER.md).
Catalog's general header limit is larger than 4 KiB; it does not itself prove
that the chosen publication-file header and first slot fit their reserved
region. Do not truncate a valid header or overwrite it to make the scheme fit.
This record does not amend Catalog's generic header contract.

## Instance creation and combined listings

The chosen order is local creation order, combined layer by layer, rather than
a global creation sequence across independently written handles:

1. Retain the existing concept-by-concept listing rule. Within each concept,
   enumerate the nominated child's committed local instances first, in the
   order of their local creation calls.
2. Continue through ancestors in turn, preserving each ancestor's local
   creation order.
3. Yield each logical instance UUID once. A child overriding an inherited
   instance's properties does not create a second instance or move it to a new
   creation position. Duplicate local/ancestor representations introduced by a
   merge also yield one instance at the first applicable position.
4. Yield pending new instances after all committed instances, preserving their
   local creation-call order.

New instances introduced into a parent by a merge append to that parent's
existing local sequence. Among themselves, they preserve their relative child
creation order. They do not move earlier parent instances and do not require a
database-wide creation clock. An instance the parent already sees keeps its
existing position.

This supersedes the global cross-handle ordering alternative and original
child-position-preservation alternative in Core open decision 10 / Engine open
decision 3. It does not use object IDs, allocation addresses or independently
numbered changes as a global clock.

The rule concerns instance listings; it does not newly promise an index-driven
query result order. The existing query/result API must retain its agreed
behavior when execution later gains indexes.

Existing references: CORE-40/121 and CORE-109 in
[Core requirements](../../gyldan-core/dev-docs/REQUIREMENTS.md), and ENG-44/60/112
in [Engine requirements](REQUIREMENTS.md).

## Local transaction navigation and view-relative item history

Default previous/next **transaction** navigation stays within the nominated
handle. A parent or child transaction is not silently returned as the next
transaction of that handle. A source-layer change number is never interpreted
as a local number of the nominated handle.

Instance and property history are separate, view-relative operations. Each
history cursor owns its captured nominated view and the resources required to
reconstruct item states. Later parent or child commits do not enter an already
captured cursor.

Each history entry provides both:

- the originating `LayerChange`: source handle UUID and its local change
  number; and
- an immutable reconstructed item snapshot at that position in the captured
  mixed ancestry view.

The implementation must consult recorded transaction bases even for
transactions that did not touch the selected item. A touch index alone does
not establish the ancestor frontier or reconstruct the right mixed view.

For the agreed overlay example, walking backward can yield:

`B20 (title) -> A11 (author) -> B15 (title) -> A5 (creation)`.

An A-sourced entry can still need a B/A mixed item state. Its state is not
obtained by treating A's change number as B's. A COW view whose frozen ancestor
base precedes A11 omits A11.

Additional agreed boundaries:

- This is visibility-relative chronology from recorded ancestry, not an exact
  wall-clock ordering of independent concurrent commits.
- Before the nominated child existed, an inherited entry uses an ancestor
  projection. It does not fabricate a historical child handle or an invalid
  synthetic version. The cursor still records which handle was nominated.
- Only committed history is included. Pending edits, rolled-back operations
  and no-op commits do not become history events.
- A parent write hidden by the applicable child override is omitted. If that
  parent transaction also changes a visible part of the selected item, its
  contributing event can appear once.
- A property removal has an absent value in its item snapshot. Absence is not
  the end of the cursor.
- A `PropertyRef` selects its exact instance/property/key slot. It does not
  silently select every entry of a keyed property.

### Additive API spelling is a proposal

The agreed behavior above does not change source declarations by itself. The
proposed additive names are `previous_transaction`, `next_transaction`,
`instance_history` and `property_history`. Proposed history entries expose
`source_change()` and `state()`; cursors retain their nomination and capture.
Exact signatures, cursor types and snapshot classes still belong to the API
draft and implementation plan.

Keep `LayerChange` as an identity type. The current `last_change`,
`change_before` and `changes_touching` functions still return their currently
declared types until deliberately reconciled; do not claim that they now return
snapshots. Do not require callers to manufacture an arbitrary `Version` and
pass it to `Handle::at` to read a history entry.

Current declarations: [Handle API](../../gyldan-core/include/gyldan/core/handle.h),
[LayerChange and Version](../../gyldan-core/include/gyldan/core/identities.h),
[PropertyRef](../../gyldan-core/include/gyldan/core/definition.h), and
[captured query-view ownership](../../gyldan-core/include/gyldan/core/cursor.h).
The previous open history-order choice in
[Core requirements](../../gyldan-core/dev-docs/REQUIREMENTS.md) needs alignment
with this decision.

## Merge validation and current topology

A merge carries the selected logical contents and the required concept/schema
and reference dependency closure. Validate the destination result as a whole,
including required schema changes and the ordinary constraints on the merged
values. If that result is invalid, refuse the whole merge before installing any
partial destination change. The source remains unchanged.

This is schema validation, not a replacement of the existing overwrite merge
with conflict detection. Compatible required dependencies are brought with the
selected contents; incompatible schema evolution must not be silently repaired.
Migrations remain deferred and are not an implicit merge side effect.

The current operation remains a child merging to its own direct parent.
Arbitrary source/destination-handle copying is not silently added under that
name; a broader transfer operation would need its own identity, selection,
schema and topology contract.

This settles the unvalidated-merge alternative in Core open decision 4 and the
required-schema treatment discussed with open decision 3. See
[Core merge requirements](../../gyldan-core/dev-docs/REQUIREMENTS.md), ENG-90
through ENG-95, and the explicit
[migration deferral](REQUIREMENTS.md#deferred).

## Reference targets use transitive concept compatibility

A reference-valued property constrained to Person accepts a target whose actual
concept is Person or any transitively derived concept. For example, an instance
of Manager is accepted when Manager extends Person, including through more than
one inheritance edge. Merely being visible is not sufficient for an unrelated
target concept.

Validation uses the transaction's current schema, including schema and target
instances already staged in that transaction. An invalid target is rejected
atomically: no partial value/compound-operation change is installed. This does
not relax the existing visibility, null-reference or inheritance-cycle rules.

This settles the target-enforcement choice in Core open decision 12 / Engine
open decision 4. See CORE-89 and ENG-50/53/55 in the
[Core](../../gyldan-core/dev-docs/REQUIREMENTS.md) and
[Engine](REQUIREMENTS.md) requirements.

## Reconciliation and implementation boundary

These decisions must be reflected in the Engine/Memory plan, requirement
cross-references, provider fixtures and tests before implementation is claimed
complete. API spellings and physical packing described as proposals above are
not additional settled behavior. Other open decisions are not resolved by
silence in this document.

No existing provider's implementation, native durability status or completed
test evidence is changed by recording these agreements.
