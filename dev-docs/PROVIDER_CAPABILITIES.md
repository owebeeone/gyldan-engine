# Engine provider capabilities

17 November 2026. Integration note for Memory and the parallel Shared assembly.
This documents the common provider boundary, including existing-unit adoption
and incremental replay. Native power-loss, sealing and recovery qualification belongs
to Shared; it is not a Memory completion gate.

## Database and session assembly

`BasicDatabase<Factory>` owns the common model implementation. `Factory::Storage`
is the unit storage adapter; `Factory::make(Uuid)` creates an independent unit.
The heap factory supplies `UnitStorage<GenerationStore<HeapSegments>>`. A native
factory supplies the same adapter over its admitted native provider and already
held writer authority. Engine contains no Files, Catalog or Journal-library
dependency and acquires no operating-system lock.

```cpp
BasicDatabase(Uuid logical_database, Factory factory);
database.open(uuid_source, journal, process_and_session_guard);
```

The returned Core storage owns a session. Copies of a live handle share its
endpoint transaction. Fixed views own captured roots. Session destruction closes
its guard and abandons private writers; retained handles do not keep a session
writable. Fork detection precedes model access and cleanup with external effects.

## Logical journal and opaque publication coordinates

The journal supplies `begin(handle, attempt)` and a movable attempt with:

```cpp
attempt.before();                   // native type remains opaque to Engine
attempt.publication_bytes();        // owning base::Bytes: exact prior coordinate
attempt.add(core_record);
attempt.add_batch(records);         // atomic admission of one successful call
attempt.make_durable(core_commit);  // JournalResult
attempt.rollback();                // noexcept; stopped attempts write nothing
```

`CaptureJournal` uses a unit-local ordinal for logical test capture. `NoJournal`
has an absent coordinate, represented by empty publication bytes. A native
adapter can retain its complete JournalPosition and return all its encoded
bytes; Engine never converts it to an ordinal or predicts a future endpoint.

`ModelLayout::publication(writer, own_attempt, prior_bytes)` writes the actual
attempt UUID and opaque prior coordinate into the candidate's indexed model
root. The row holds the UUID's sixteen bytes inline, then the prior
coordinate's length as a word and its bytes; unlike other model UUIDs, the
attempt UUID adds no canonical-pool entry. These writes precede the journal
durability hook and are published through the same Base anchor/object-table/tree
root. They are not a separately updated sidecar. `ModelLayout::publication(read)`
returns the represented coordinates. There is one row layout and no legacy
reader. An earlier alpha row held a pool ID where the UUID now starts. Engine
treats the prior as opaque, so whether such a row is refused depends on the
provider's prior. Shared's `JournalPublication` prior, the only persisted one,
follows its length-framed position with a flag byte, so an earlier alpha row
written with it fails this decoder with named damage rather than being read as
a UUID. A prior that is only its length and its bytes would not be caught.

`JournalResult` preserves confirmed/refused/unknown durability, ordinary versus
I/O failure, and the original and cleanup exceptions. `JournalError` also
identifies staging versus commit. A streaming I/O failure is allowed to prove
noncommit while still stopping the writer. Engine quarantines the session,
retains the pre-call base plus all earlier accepted pending edits, installs none
of the failed call, and releases private writers. Native collaborators release
their external writer/open authorities without invalidating retained read pins.

For a streamed `add`/`add_batch` I/O failure proven noncommitted, the clarified
human rule restores the transaction-start live view: pending-only instances
disappear and pending edits are no longer live. Immutable views captured before
failure keep their own snapshots. The original append error is immediate and
sticky at transaction end even if initially caught. Separate base-only backups
are prepared before I/O so failure cleanup can move them without constructing
a replacement model. Commit-I/O/unknown outcomes retain the separate pending
read-state contract; they cannot promise rollback.

The affected explicit transaction becomes rollback-only until one end
acknowledgment consumes the marker and rethrows the original error. Other units
remain healthy. The next begin in the same open session calls the optional
`journal.recover_after_staging_failure(unit, old_attempt)` hook under storage
writer authority, before drawing a fresh attempt UUID. A stopped native writer
is replaced rather than reused. Recovery refusal remains retryable without a
new attempt. Failed BEGIN and implicit lifecycle/merge operations auto-end.
Memory's supplied NoJournal/CaptureJournal do not generate native I/O failures;
these hooks do not constitute power-off recovery qualification by Memory.

## Apply, replay and catch-up

`replay.h` owns logical envelope validation and dispatch. The source type is
`BasicChangeRecords<Traits>`; its mark type is supplied by the traits.
`BasicReplayHeader<Mark>` retains that exact mark. Default logical ordinal
sources have their mark chain checked. Opaque sources must supply their
authoritative validation policy; there is no native mark arithmetic in Engine.

The receiver boundary is:

```cpp
receiver.prepare(header);                  // private candidate
receiver.apply(candidate, record, ordinal);
receiver.publish(candidate);
receiver.abort(candidate);                 // noexcept
receiver.finish();                         // expose completed owning database
```

`BasicDatabase::ReplayReceiver` is the default logical receiver;
`BasicReplayReceiver<MarkEncoding>` preserves another source's encoded marks.
Creation effects use the recorded creation order; remaining effective writes
use their recorded operation order. Dropped operations are not reapplied.
Historical UUIDs, decisions and full ancestry come from records. Root creation
is an unnumbered lifecycle unit, followed by the ordinary recorded bootstrap at
root change 1. A ready root is returned only after bootstrap completes, and the
first changing caller commit takes 2. A child inherits those built-ins, starts
locally at 0 and first changes at 1. Replay applies the captured builtin
operations exactly once; it does not draw replacement model UUIDs, replan
merges or generate a second bootstrap from the current manifest. No additional
baseline compatibility/version marker is required.

For native catch-up the source, not Engine, validates its fixed-end native
reader, performs any required durable-input barrier, verifies the represented
attempt against the loaded anchor, and skips only that proven represented
attempt. Each subsequent authoritative committed unit uses the same apply path.
An unexposed receiver may publish internal replay checkpoints; callers receive
the owner only after `finish` succeeds.

## Existing-unit loading and isolated admission

Native opening must adopt a trusted existing unit, not instantiate an empty
database or replay an entire trusted journal. The selected factory lookup shape
is `lookup_root(name) -> optional<Storage>` and `open(Uuid) -> Storage`, with
native admission/recovery authority outside Engine. Heap factories need only
`make`; their database owner already retains its unit registry.

The storage adapter's persistent Base anchors retain the previous anchor, final
object-table state, model-root object ID and generation. `View::previous()`
provides an owning view of an earlier indexed root. Engine's stored unit
descriptor must contain its identity, parent/mode/label, birth ancestry, local
change/current base and lifecycle state. Loading these descriptors reconstructs
metadata and retained root coordinates without replaying model operations.

Child creation refuses an open parent transaction with
`StateError(transaction_open)` before drawing a UUID, opening a journal attempt,
or invoking factory/storage work. A successful unnumbered lifecycle candidate
atomically commits adoption, ordered child metadata and next-child ordinal in
the parent root. Factory or Catalog inventory is physical-resource information,
not authority to list/open an unadopted child; prepared orphan units remain
unexposed.

Parent loading does not open its children. `ensure_required_unit(id)` (also
spelled `adopt_required(id)` for adapters) opens only a selected required unit,
checks its persisted ancestry, and verifies the parent's committed adoption
registry. A damaged or missing unrelated sibling must not break a parent read.
Live refresh compares the supplied storage's latest generation; fixed views
continue to own their original roots. Storage admission, writer authority and
current readiness remain the supplied provider's responsibilities.

Shared reuses these Engine entry points and must not implement a second
model evaluator, schema checker, merge planner or record-application algorithm.

## Factory hooks and authority

The optional factory hooks are expression-detected; the minimal heap factory
needs only `Storage` and `make(Uuid)`. Native adapters can supply:

| Hook | Meaning |
| --- | --- |
| `root_uuid()` | Root identity independent of the logical database UUID. |
| `read_only()` | Refuse mutations and incomplete-bootstrap resumption. |
| `check_write()` | Validate live write admission before authority or UUID effects. |
| `check_new_handle()` | Validate admission before opening a new public handle. |
| `mark_stale()` | Withdraw the actor's future write admission after uncertainty. |
| `retire_writing() noexcept` | Release external open/write authority after private writers are gone, retaining read pins. |
| `ready(definition, view)` | Notify successful complete bootstrap or committed child adoption, never speculative file creation. |
| `begin(storage, definition)` | Optional binding-specific writer acquisition/error translation. |

Merge holds both source and destination authorities in stable UUID order.
It publishes only the destination; the source candidate is abandoned without
a source journal operation. Engine itself introduces no OS locking primitive.

For isolated reconstruction of a parent's journal, a receiver can select
`ChildReplayPolicy::adoption_only` (the default is `full`). It installs the
parent's authoritative child adoption metadata without opening, creating or
rewriting the child's independent model storage. Later
`initialize_required_unit(UnitDefinition)` can establish that selected child's
birth checkpoint after verifying parent adoption and the recorded birth view;
it does not republish the parent. Healthy selected children use
`ensure_required_unit` instead. A native scheduler still proves every required
merge/source journal version before mutation: `header.source` is preserved.
Avoiding a source model load is not permission to omit its required journal
provenance proof. Resolved merge records supply the effects; replay never
replans the source merge.

`validate_change(records)` produces an owning validated single-change plan.
`apply_change(receiver, source, plan)` verifies the same source before creating
a private candidate; the two-argument overload uses the plan's owned source.
Neither calls `finish()`. The receiver's read-only
`required_dependencies(header)` and `validate_dependencies(header, witness)`
support dependency preflight before a native durable-input barrier. They open
no writer, draw no UUID, and mutate no model. Opaque-position validation stays
with the source policy. A child lifecycle envelope names its parent journal
owner separately from its child target.

## Publication outcome boundary

All fallible candidate/model/owner-metadata preparation precedes the durability
hook and visibility transition. A native provider must preprepare its return
state or preserve a known-published outcome if later return/admission work fails.
In particular, a fallible `latest()` after publication cannot be reported as an
ordinary unpublished rollback. Native sealing/protection completion is a
separate fact and cannot undo an already visible model commit.
## Native Python view captures

Core's `SnapshotState::visible` capture pins the immutable `PendingDelta` and
base roots already used by Engine query captures. `SnapshotState::committed`
retains only the transaction-start roots. Neither capture copies a model into a
Python-side database. Their `ViewIdentity` preserves the actual transaction UUID
and accepted-operation revision for Core-Py freshness tokens.

The provider also exposes persisted unit closure and effective changed-property
selectors. Historical selectors are loaded through the publication's existing
lazy metadata path, so reopening does not require retaining live-only vectors.

