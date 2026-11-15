# gyldan-engine design

Status: 16 November 2026. First-build implementation design. No code, runtime
tests or performance results are claimed. [Requirements](REQUIREMENTS.md)
remain authoritative; exact API names and the local choices below are proposed
design details. The unresolved sealing requirement conflict remains a native
integration gate, not a claimed implementation achievement.

## Responsibility and scope

The engine implements the model once: read a captured state, build a logical
transaction privately, and apply its normalized records to produce a new state.
It supplies templated implementations behind core's abstract storage/handle
interface. Both native databases instantiate this same code. It contains no
file, process, clock, random generator, lock primitive, Python object or YIDL
operation. A caller holding writer permission supplies that authority; the
engine does not acquire it.

Direct production dependencies and their owned contracts are:

| Provider | Consumed contract |
| --- | --- |
| [core](../../gyldan-core/dev-docs/DESIGN.md) | Model values/keys, conditions, errors, bootstrap manifest, logical codec, read/history identities and conformance. |
| [store](../../gyldan-store/dev-docs/REQUIREMENTS.md) | AllocationStore/CopyingStore, transaction-aware access, stored-field schemas, prepared nonthrowing field installation. |
| [generations](../../gyldan-generations/dev-docs/DESIGN.md) | Generation root slots, heap space, allocation-only binding, captured snapshots and before-visible publication hook. |
| [object-table](../../gyldan-object-table/dev-docs/DESIGN.md) | AllocationStore to CopyingStore adapter; complete table state is stored with each engine root. |
| [bplus-tree](../../gyldan-bplus-tree/dev-docs/DESIGN.md) | Byte-key and fixed-key ordered tables, caller-owned roots, scans and erase. |
| [grow-list](../../gyldan-grow-list/dev-docs/DESIGN.md) | Fixed-size creation sequences and keyed append-only histories. |
| [radix-map](../../gyldan-radix-map/dev-docs/DESIGN.md) | Dense directories, with explicit reference-valued storage policies. |
| [key-encoding](../../gyldan-key-encoding/dev-docs/DESIGN.md) | Canonical ordered tuples, decoding and prefix/range bounds. |
| [base](../../gyldan-base/dev-docs/DESIGN.md) | UUIDs/source contract, canonical fields/bytes, semantic quantities, stored-object rules and damage errors. |

GoogleTest and gyldan-testing are test-only dependencies. The engine's build
and include graph must have no path to files, catalog, mapped, journal, either
database assembly, or Python. BigInt is consumed through core's public value
contract; the engine does not introduce a separate bigint dependency.

An implementing agent may change this member's headers, tests, fixtures,
build metadata and developer documents when implementation is authorized.
Provider changes are coordinated with their owners. This task writes only this
design. See the [shared brief](../../dev-docs/DESIGN_BRIEF.md) and
[dependency contracts](../../dev-docs/DEPENDENCY_CONTRACTS.md).

Recovery, disk format membership, OS durability, lock acquisition and mapping
lifetimes belong to the assemblies/providers. Query indexes, a planner,
migrations, reclamation, journal compaction and a generic named-root addition
to store remain outside the first build. Necessary ordered slot/dictionary
tables below are primary storage, not the deferred property-query indexes.

## Contracts and module boundaries

The public template accepts one `Traits`. It supplies storage, UUID source,
journal sink and owner capabilities, including captured unit views and a
writer permit. All are substitutable; the engine never names the concrete
mapped or heap database. `AssemblyTraits` is an engine-owned convenience
builder that composes an allocation store with object-table and the engine
layout, so memory/shared do not duplicate the adapter's internals.

| Proposed header group | Responsibility |
| --- | --- |
| `traits.h`, `layout.h` | Required collaborator operations, engine layout version, root slot count and assembly builder. |
| `identity.h`, `stored_values.h` | Engine-owned dense numbers and address-free stored representations. |
| `roots.h`, `directories.h` | Runtime/stored root bundle, intern dictionaries, slot/instance/value directories. |
| `view.h`, `read.h` | Complete pinned ancestry, lookup precedence, raw reads and same-view PropertyContents/schema graph reads. |
| `schema.h`, `conditions.h` | Definition/inheritance resolution, write validation and prepared query evaluation. |
| `build.h` | Writer-private staged operations, atomic compound staging, cached facts, no-op normalization and record production. |
| `apply.h` | The sole persistent mutation algorithm, used for both commit and replay. |
| `commit.h` | Prepared journal ticket, fully built candidate, durability hook, publication and outcome state. |
| `history.h`, `handles.h`, `merge.h` | Unit lifecycle, history provenance, resolved merge effects and core facades. |
| `conformance/`, `tests/worlds.h` | Plain/checking root worlds, heap generation worlds, fake sinks and reference-model tests. |

All algorithms are header templates. File layout is a cohesion guide rather
than a mandate to create every header immediately. Interfaces use semantic
numbers, named states and core/base types. There are no platform sections.
Runtime caches and STL ownership never become fields in a stored object.

The owner supplies these capabilities without making the engine implement
their mechanisms:

- A writer permit names the target unit, base publication and live session.
  Begin refuses a missing/stale permit. Taking locks and refreshing a working
  copy occur before that permit is handed to the engine.
- A publication owner opens the storage transaction, exposes the agreed root
  slots, prepares a final descriptor, invokes the before-visible hook, and
  performs an allocation-free, nonthrowing publication. Generations is the
  production implementation; an engine-owned plain-store test world supplies
  equivalent root ownership without adding roots to store's public concept.
- A unit directory resolves root names and immutable unit identities to
  owner-held units. It does not expose filenames. Its root registry is the
  assembly's responsibility; engine creates/reads the logical records that
  explain those roots and children.
- A journal adapter accepts core record bytes and exposes an opaque prepared
  mark. Its representation is a fixed, canonical stored value supplied by the
  adapter. Engine owns ordering, never journal framing or mark interpretation.

## Persistent state and roots

The initial layout uses **one generation root slot**, pointing to a fixed
`EngineRoots` object newly allocated for every nonempty commit. `LayoutConfig`
exports the root count, root slot, engine layout version and chosen structure
parameters to memory/shared. It includes canonical value layouts, tree/radix
widths and history chunk shape; replay uses the same configuration. Provider
headers, segment size and allocation metadata remain provider configuration.

`EngineRoots` holds the object table's complete stored state (root and next
object ID), the roots/references of the model tables, next dense-number states,
target unit identity and local change, immutable parent-view metadata, closed
state, and the opaque mark of the logical record covered by this generation.
It is an address-free registered StoreObject. Root meanings never move into
generations or the generic store definition.

On apply, create the new root holder first and prepare its writable field
authority. Open object-table on the prior generation's complete table state.
Every changing tree/map operation returns a root; install it in the sole
working holder before the next operation. Installation cannot allocate or
fail after preflight. Export the final table state only after all model
operations and all root-reachable allocations are complete. Freeze the holder
before the durability callback; no later mutation patches a published root.

### Model structures

The following are local layout choices. Dense numbers are scoped to one unit;
they are not UUIDs and never cross tiers or appear in core records.

| Structure | Representation and purpose |
| --- | --- |
| UUID dictionary | Fixed-key B+ tree maps canonical UUID to `UuidNumber`; a radix reverse directory returns its canonical 16 bytes. |
| Name dictionary | Byte-key B+ tree maps UTF-8 names to `NameNumber`; reverse radix entries locate immutable byte blobs. Intern one name once per unit. |
| Instance directory | UUID lookup yields `InstanceNumber`; dense radix entries locate immutable instance identity/concept descriptors and per-instance touch-history references. |
| Creation sequence | Grow-only list of fixed-size `InstanceNumber`; effective creations append in the order explicitly named by core's commit body. |
| Slot table | Byte-key B+ tree maps `(InstanceNumber, NameNumber, tagged Key)` to `SlotNumber`; keyed-property and whole-instance ranges are contiguous. |
| Slot directory | Radix `SlotNumber -> fixed SlotRecord`; SlotRecord owns a stored reference to its copied history head. The record's identity fields never change. |
| Slot history | GrowHistory keyed by target-unit ChangeNumber; value is a canonical fixed-size `HistoryCell` containing present/removed state and `ValueNumber` when present. |
| Value directory | Dense radix entries locate immutable tagged value records and any immutable bytes/chunks they own. |
| Schema summaries | Derived directory of schema-instance identities, local metadata revisions and outgoing ancestry/attachment/type identities; maintained from ordinary effective records, never extra journal truth. |
| Store properties | Separate ordered slot namespace keyed by `(NameNumber, tagged Key)`; no fake instance UUID leaks into core. |
| Local child registry | Ordered logical child identities/modes and creation provenance, updated only by parent lifecycle records. |

The engine deliberately puts a plain dense number in each B+ tree value.
Neither a runtime reference carrying an address/domain nor a noncopyable stored
reference satisfies that tree's ordinary fixed plain-value contract. Reference
edges live in registered engine objects or radix reference-storage policies.
GrowHistory supplies `StoredRef` and an `ObjectLayout` field policy. SlotRecord
uses its transaction/owner-lease-aware load and prepared assignment/clear;
zero-filled storage is null and installation is nonthrowing after preparation.
The private Head and encoding stay hidden. This noncopyable stored field is
not a PlainValue; its owner clones its meaning through the supplied field
policy rather than copying a runtime Ref's bytes into persistent storage.

`HistoryCell`, creation entries and UUID directory values have canonical fixed
field layouts, initialized padding and no addresses. Variable text/bigint
payloads use immutable length-delimited blob chains whose individual allocations
fit the provider's object-size bound. Chunk sizes depend only on layout config
and input length. Value records carry a tag; absence is a history tombstone,
not a model null. Number integer, number real, bigint, boolean, explicit null,
null reference and nonnull reference remain distinct according to core.

Instances inherited from a lower unit are resolved there using that unit's own
table and dense-number namespace. A local override uses a local identity shell
and local structures; it never stores an ordinary pointer into the parent.
Only the named tier-link/view mechanism crosses the boundary. Copying a root
does not make a second independently mutable tree or list.

### Ordered-key adaptation

The engine owns adapters between core and the dependency-free encoder. Encode
slot coordinates as encoder tuples, never concatenate a home-made variable
key format. Prefix scans use the encoder's bounds. Core Key's semantic tag is
an explicit leading numeric part, followed by the appropriate primitive.
Thus position 1, integer 1, boolean true and real 1.0 remain different slots,
and physical iteration can implement core's kind order exactly.

| Core key kind in order | Primitive payload after semantic kind-number part |
| --- | --- |
| No key | Encoder no-value marker. |
| Position | Signed-64-bit integer part. |
| Integer | Arbitrary sign/magnitude integer part. |
| Text | UTF-8 text part. |
| Boolean | Boolean part. |
| Real | Real part with core's negative-zero normalization and NaN refusal. |

The kind numbers are engine-owned layout tags, not core record enum ordinals;
freeze them with ordered slot vectors. Position and integer deliberately share
the primitive integer encoder only after their distinct semantic kind parts.

Bigint exports least-significant-first magnitude; the adapter explicitly
reverses it for the encoder's most-significant-first input and maps zero to
the encoder's named zero sign. This never imports bigint into key-encoding.
For a complete model Value tuple, prepend the semantic variant tag. Reference
payload uses a presence boolean followed by UUID only when present, preserving
null-reference, explicit null and reference-to-nil distinctions. Value tuple
capability is tested now; building derived property indexes remains deferred.
Derived ordered-key bytes never enter logical core records.

## Reading a view

A read consumes a complete immutable `View`: target unit plus its pinned
ancestor snapshots and core ReadVersion. The owner captures live views by
core's validated double-collect protocol; COW edges use creation-time parent
views and overlay edges sample parent publications. Unchanged monotone
identities and immutable descriptor lifetimes establish one coherent cut.
Retry when validation changes; do not take reader locks or claim wait-free
progress under continuous publishers. Engine read helpers never resample a
live publication halfway through a call.

For a slot, resolve the instance/name in the current unit without interning on
read, find the slot number, resolve its history, and select an entry. At that
snapshot's newest local state use `latest()`, whose cost is independent of
history length. For a genuinely older cutoff use history predecessor search.
If there is no local entry, continue through the view's parent edge; a local
tombstone stops fallback and returns absence. An explicit null is a present
Value. An unknown instance is a named core error, not an absent property.

Raw try-get reads stored slots without requiring a current property definition;
detaching a definition does not erase data. `reading` resolves raw value,
required flag and default from the same captured view and requires a visible
definition. Defaults are returned as metadata, not materialized as history.
The Python object facade applies its specified required/default behavior.

### Property contents and schema graph

Implement core's proposed
`read_property_contents(instance, name, selection, known_schemas)` as one
captured-view operation. Selection chooses the scalar, one typed entry, or
all keyed entries (excluding the no-key scalar). The owning `PropertyContents`
result contains its complete token and read-only result handle, raw selected
data, required/default definition metadata, referenced target UUIDs mapped to
their actual visible concept identities, and a finite `SchemaGraph` of logical
definitions, ordinary metadata and ancestry. It contains no Python class, YIDL
source, segment address or live handle that resamples state.

First pin the complete view (or immutable private transaction snapshot), then
resolve the instance, definition and selected slots in that same view. Collect
nonnull instance-reference targets from both raw values and the returned
default, deduplicate by UUID, and resolve their actual concept once each.
Build the schema graph from those concepts and the definition's required
schema roots, using an identity-keyed work queue. Each concept is represented
once; inheritance/definition/type links are graph edges, so cyclic reference
types do not recurse indefinitely. Traverse logical schema dependencies,
never properties of referenced target instances. Unknown targets or malformed
schema links retain core's named error behavior; null references add no target.

Schema stamps identify the complete logical schema version in this captured
view, including inherited/ordinary metadata that affects the result. A caller's
`known_schemas` permits omission only when both identity and exact stamp agree;
retain identity/stamp/edge references so the finite graph can be reconstructed
from the supplied cache plus delta. Never accept a local child change number
as proof an overlay parent's schema stayed unchanged. Cache misses return the
needed logical metadata in this result; the consumer does not repair an
incomplete envelope with per-target getters.

The engine's derived schema summaries supply the validation metadata without
rereading unchanged definitions. A summary records schema-instance identity,
latest local effective metadata revision and outgoing schema identities. For a
complete descriptor, the opaque stamp records its contributing identities'
revision/presence vector across the captured ancestry, including inherited
definition metadata. Compare that vector against the summaries in this view;
unchanged vectors reuse cached descriptors and graph links. A changed node
rebuilds only its required finite schema closure. Effective schema edits update
summaries deterministically during apply; staged edits use candidate summaries
in the private overlay. These summaries are derived from ordinary records,
can be rebuilt, and add no journal fields or query indexes. An empty known
cache produces a complete self-contained graph.

The call can perform work proportional to selected entries, unique reference
targets and uncached schema graph nodes. PY-3/PY-24 require a bounded number
of public calls, not a constant amount of backend work independent of returned
data. The engine performs batched lookup using its existing read/schema
helpers and returns owned values. It does not generate classes, interpret
Python metadata as executable behavior, or traverse an instance object graph.
Core owns the exact result/selection/stamp types; core-py and the native wrapper
carry this one logical envelope without a variable sequence of getter calls.

Key enumeration scans each relevant layer's property prefix, merges identical
logical keys with newest-layer precedence, removes tombstoned keys and yields
core key order. Interned numeric IDs can differ between layers, so never merge
their physical keys directly. Decode to logical identity at this boundary.

Published views pin the owner lifetime privately. Returned public values own
their bytes. Native cursors own the captured view and do not leak a stored
pointer. A query cursor created inside an open transaction retains an immutable
copy of the pending overlay, definitions and creations at that revision, in
addition to its pinned committed ancestry. Later edits, commit or rollback do
not change the cursor's result view. Its token includes transaction UUID and
revision, is session-local, and cannot be reopened as a durable history point.
The cursor exposes its read-only result view to the native wrapper so yielded
objects read the same snapshot that selected them. `fixed()` remains a capture
of committed state and is not used to implement this transaction query path.

## Building a transaction and validating schema

Begin receives writer permission and captures the complete ancestor view once.
Only the target unit is protected by that writer lock; an overlay parent may
commit independently. The transaction continues using its captured parent
state. This is the necessary interpretation of ENG-73 under independent-unit
concurrency, not a claim that locking the child freezes its ancestors.

All build state is process-private: operation ordinals, created UUIDs, cached
instance/concept facts, schema resolutions, initial slot values, and final
pending slot effects. No persistent allocation occurs merely because a caller
sets a property. UUID requests go through the supplied source while building;
records carry the result, and apply/replay never calls that source.

Use a writer-private byte trie keyed by canonical logical identities for staged
slots and cached lookups. Its lookup cost depends on key/input length, not the
number of prior writes. A chronological **bounded-chunk operation buffer**
supplies explicit ordinals; its iteration, rather than trie/hash traversal,
determines replay order. Appending allocates at most one fixed-capacity chunk
and links it through writer-private pointers; it never grows a vector by copying
all earlier events. Ordinal metadata uses the same chunked strategy, and trie
branches have fixed bounded fanout, so no successful mutation hides work
proportional to the existing staged-event count. No set operation scans that
collection. Allocation latency itself is not a portable constant-time promise.

On first touch of a slot, capture its original value and resolved schema facts.
Repeated sets update its pending final value and append their logical ordinal
without rereading committed storage. Validation resolves the instance concept,
its inherited definitions, the named property's type and any reference target
concept through the pinned base plus pending state. Cache by concept/definition
identity and a transaction-local schema revision. A schema edit invalidates the
affected cache paths, not unrelated records or all staged writes. Cycles and
conflicting same-name definitions are named errors. The same definition UUID
reached through multiple ancestor paths deduplicates; different definition
UUIDs under one name conflict, including an own attachment against an inherited
definition. Changes to `extends` or `properties` validate affected descendants
as well as the edited concept, so a local edit cannot silently introduce an
ambiguous inherited schema elsewhere.

Each individual mutator prepares validation and private allocations before
installing a staged effect. Invalid input leaves pending model state unchanged.
Required properties/default application follows core/Python helper contracts.
First-build schema edits do not scan existing instances or require a migration:
ENG-51/52 are deferred. The read boundary remains separate so a future evaluator
can be added without rewriting storage structures.

### Atomic compound model operations

Core's `create_instance_with_values`, `define_property` and `attach_property`
are one-call compounds over ordinary model operations. They require an existing
open transaction and preserve all earlier staged work on validation or
allocation failure. They neither commit nor open a nested store transaction.

Prepare a private `StagingDelta`: candidate trie paths for changed entries,
candidate schema/cache revision, new identities, and the compound's ordered
ordinary events. Read validation through a temporary view combining this delta
with the prior pending state, so successive steps in the compound see one
another without becoming visible in the actual pending root. Allocate and
validate all replacement paths and required bounded event-buffer chunks before
installing anything. Commit the delta by nonthrowing pointer/length/revision
installation. On failure discard it; the original pending roots, event count,
revision, identities and usable transaction remain intact. Work depends on the
compound's affected keys/events, not a copy or scan of all earlier staged work.

`create_instance_with_values` validates concept and ordered initial assignments,
resolves defaults/required rules from core, draws an identity from the injected
source, and stages ordinary create/set effects together. `define_property`
stages the built-in property instance, its specified metadata, and its concept
attachment together. `attach_property` validates the existing definition and
the resulting inherited schema before installing that attachment, returning
the named attached/already-attached result. All three
perform normal type/reference/definition-conflict checks through the candidate
view; they do not bypass schema validation through privileged storage writes.

A failed compound may consume a UUID-source draw, but exposes no new model
identity, operation record or partial instance/property. No persistent
allocation has occurred. Successful compounds enter the normal no-op
normalization and sole apply path; there is no new logical record format or
store savepoint API. Exact duplicate-assignment/default rules belong to core's
compound contract and its conformance vectors, not a second engine policy.

### Build and no-op normalization

`build` consumes the open transaction and freezes an ordered logical record
batch. Compare each final staged slot with its cached starting value using
core Value identity, not numeric query equality. A set followed by restoration,
or a remove of an already absent slot, has no effective slot change. Keep
explicit effective/dropped ordinal decisions in the core commit body, as well
as assigned identities, ancestor read vector and creation order. Do not ask
replay to decide whether an operation is a no-op.

Within the effective batch, use core's validated ordinal/dependency order and
append only one final history entry per slot at the new change. Effective
instance creation remains an effect even if later values are removed. Model
lifecycle operations have their own administrative batches. If the whole batch
is empty, return the starting local change and publish/append nothing.

Hints carry the cached resolution work: base View identity, slot/instance/name
coordinates and validated schema facts. They are runtime values, never part of
records or persistent state. Apply checks their base identity, object kind,
logical key and live binding before use; a wrong/stale hint is discarded and
normal resolution used. Valid hints avoid repeating the lookups already paid
for while building (ENG-72); checking identity does not rescan schema or history.
Hints cannot alter allocation order, no-op decisions or canonical bytes.

## Applying records: the sole persistent mutation path

Apply accepts a validated core batch, a base View and one unpublished storage
transaction. It checks target/base identity, prior/new local change and all
logical record structure before installing state. A replay without hints uses
the same code. Malformed/inconsistent persisted input is named damage, not a
new policy choice made during recovery.

The deterministic apply order is:

1. Allocate and initialize the new EngineRoots holder from the base using
   stored-field adapters; open the table adapter with the matching prior state.
2. Traverse effective records in their recorded order. Intern each newly used
   name/UUID at its first deterministic encounter, assigning local dense IDs.
   Never order these insertions by hash iteration or pointer value.
3. Materialize effective creations and immutable descriptors, then append the
   exact creation sequence supplied by the commit body. Dependencies in the
   batch have explicit order; unsupported forward references are validated
   through an initial logical identity pass without persistent allocation.
4. For each final effective slot effect, create its local slot/history if
   absent, encode immutable value payloads when present, and append one present
   or tombstone cell at the new change. New local override metadata is local
   even when identity/concept information comes from the pinned parent.
5. Append the change once to each touched instance's own touch history. Process
   touched instances in the first-effective-touch order recorded/derived from
   the ordered batch, never a set's iteration order. Update store-property and
   lifecycle state through the same operations; update affected derived schema
   summaries in deterministic schema-identity order.
6. Export final table state, all current roots, dense next counters and the
   exact prepared journal mark to EngineRoots; validate ownership and freeze
   all canonical fields before descriptor preparation/publication.

All allocations and mutations pass the correct transaction. Mutable leases
do not escape their callbacks. Node/object cloning uses provider field schemas,
never raw copies of noncopyable relative references. Preflight root holders
before structure mutations, then perform returned-root installation without
allocation. A failed persistent apply abandons the **whole** unpublished
generation. A structure's logical failure guarantee may leave unreachable
private allocations; allowing later work to commit that layout would violate
ENG-21 because those failures are absent from the journal. Retry starts from
the original published mark and complete root state.

For the same canonical starting state, record sequence and layout config,
all persistent allocation calls, intern assignments, object numbers, zeroed
padding, descriptors and logical segment bodies match. Checked and unchecked
policies preserve the same bytes. Runtime maps, diagnostics, OS control state
and capture-buffer capacity are excluded because they are not segment payload.

## Commit ordering, marks and failures

The requirements' illustrative `make_durable` returning a newly discovered mark
is insufficient for an immutable descriptor already containing that mark.
The coordinated **proposed** ChangeJournal adapter instead supplies:

- `prepare(batch) -> PreparedCommit`: freeze frame payload decisions and reserve
  the exact opaque candidate position under writer ownership. Engine may store
  this candidate before durability. Preparation is allowed to fail safely.
- `make_durable(prepared) -> confirmed position`: complete the provider's durable
  operation and confirm the same position, or report definite failure/unknown
  outcome. The ticket cannot be reused for another batch or unit.
- `cancel(prepared)`: finish a definitely uncommitted preparation according to
  provider semantics. It does not purport to undo an unknown commit.

The journal library owns prediction/framing; shared adapts that API without
making engine include journal headers. NoJournal supplies a constant absent
mark and immediate successful confirmation. An optional memory record capture
sink has its own private buffer and capture ordinals; those do not change the
canonical engine state. Replay against a real journal uses the original opaque
position, not a new position invented by a replay sink.

The engine commit sequence is build/normalize, prepare ticket, apply/finalize
all state and descriptor, invoke durability in the provider's before-visible
hook, then publish with one release operation. No public reader can observe
the candidate before successful durability. Journal preparation may append
uncommitted frames; logical commit durability still occurs only after the full
new state exists. The owner guarantees exclusion throughout.

| Failure point | Engine/owner result |
| --- | --- |
| Build, ticket preparation or apply before durable commit | No publication; abandon all persistent candidate work; cancel any proved-uncommitted ticket. |
| Durability reports definite abort | Old publication retained; abandon; terminal attempt may be retried as a new transaction. |
| Durability reports unknown outcome | No publication from this attempt; poison all session writes until owner reopen/recovery; do not claim rollback undid it. |
| Durable confirmation returned but process stops before publication | Journal remains authority; owner recovery applies the committed batch later. |
| Publication succeeds | Return new local change; no subsequent fallible cleanup converts success into an ordinary failure. |
| No-op build | Return original local change, no ticket, allocation, new history or publication. |

Every published root stores the mark for its unit's own journal. This is how
the shared owner compares covered/end positions without an engine rescan.
One current per-unit journal is sufficient for the first assembly; an adapter
with multiple logical streams must provide a canonical fixed-size/bounded
mark collection through the same contract. Engine never opens those streams.

## Handles, history, queries and merge

The factory creates the initial named root (`main` by default, optional name
spelling agreed with the assemblies). `get_handle(name)` is lookup-only; an
unknown name raises a core error and never performs hidden journal writes.
Root bootstrap applies core's finite versioned manifest using the ordinary
create/set machinery in its explicitly scoped bootstrap validation mode,
then validates the complete schema before publishing the root.

`create_handle`, `close` and `merge` are administrative operations requiring
no active caller transaction. Each performs its own atomic logical change.
Closing an already closed unit is a no-op; it stops later writes but preserves
reads. Creating a child records UUID, mode and exact parent ReadVersion in the
parent's batch. The owner prepares a usable empty child before parent
publication; shared additionally establishes durable child genesis before its
parent journal commit. The engine sees no filenames or journal roles. A child
is externally discoverable only through committed parent lifecycle state.

An overlay resolves uncovered slots against the parent's captured current
view for each live operation. A COW child retains its creation-time parent
view. Its first write records a local effect; no parent structure is shared
or copied as a second mutable root. At an old local change, reconstruct the
ancestor vector recorded with that change. `fixed()` may have a newer overlay
ancestor at the same local counter; ReadVersion distinguishes them.

### History provenance

Scalar version/commit/`at(n)` coordinates belong to the target unit. An
inherited change needs core's proposed `HistoryPosition {unit UUID, change}`;
its history entry also retains the complete ReadVersion needed to reopen that
event view. `last_change` returns the defining unit's position, not its number
mislabelled as a child change. `previous` and selected-property history use
the same provenance-aware contract. This revises illustrative scalar history
signatures explicitly, without inventing a global counter shared by writers.

Each local instance has a touch history, appended once per nonempty effective
change, so last/previous touch never scans every property history. Selected
slot histories merge and deduplicate HistoryPositions. Inherited histories
use the captured ancestry cutoff. Deterministic presentation is ancestor-first
then ascending local changes within each unit; it is not a global temporal
order. The complete event token is needed where a Python iterator returns a
fixed handle rather than a bare local integer.

### Queries

PY-37 through PY-41 require the Python layer to build/validate expressions
eagerly from cached class/view metadata, then submit a core condition tree;
the object layer does no result filtering. The engine receives that tree, not
Python callables. The documented lowering uses core comparison/range leaves,
any-entry equals for `contains`, keyed-entry exists for `has_key`, and negated
exists for `missing`. Under core's proposed rule, `!=` is negated equality and
therefore includes absent values; conformance fixtures make that choice explicit.
A reference range and mixed class/view expression fail at the Python build
boundary before any store read. Engine also rejects malformed condition trees
defensively without adopting a second set of expression meanings.

A query runs when iteration starts, and every run captures a fresh result
view. Inside a transaction, the Python facade flushes its dirty object edits
into the storage transaction first (PY-40); only then does the engine capture
the immutable pending overlay described above. This snapshot may require work
proportional to pending state; query start is not the constant-cost point-read
path. The cursor's result view retains all schema, created identities and
values needed after later edit/commit/rollback. No-condition query uses the
same captured-view candidate listing, and `first` consumes at most its first
match without changing view semantics. Concrete query API spelling is owned
by core/core-py; the generated-class builder remains in gyldan-python.

Prepare a query once per captured view: validate the condition tree, resolve
the target concept's ancestry tests, interned name lookups and typed comparison
operands. Do not repeat layer/schema/name work for every candidate. Candidate
creation order is ancestor-first local creation sequence, followed by local
new creations, deduplicated by logical UUID with child data precedence. This
defines presentation across independent units without inventing a shared
creation clock; within each unit recorded creation order is preserved.

Enumerate the target concept and its derived concepts, including pending
creations inside a transaction. Evaluate core's all/any/not and leaf look modes
against raw visible stored values. Default metadata is not a query value.
Numeric query comparison is exact across integer/real/bigint as core defines;
bool remains separate and NaN is not ordered/equal in queries. This is distinct
from Value identity used for no-op detection. First-build queries scan all
candidates; no index selectivity or planner promise is made.

### Merge

The owner acquires source and parent writer permissions in canonical unit-UUID
order, refusing without partial acquisition effects if either is busy. Capture
both complete views. A readable closed child may be merged into a writable
parent; an active caller transaction or closed/read-only destination is refused.

Build resolved creates/sets/removes for all child effects or the explicit
selection. Include child-only instance identities, required schema/reference
dependencies, and tombstones. Selected child state overwrites those destination
slots under core's proposed conflict policy; incompatible dependencies fail the
whole merge. Preserve child creation order for instances newly visible in the
parent. Destination dense numbers and storage references are newly local.
The parent record includes source provenance but contains every resolved
effect, so replay never opens a child to decide the merge. Commit that batch
through the normal path as one parent change; the child is not mutated.

## Costs and rationale

A newest-value read performs UUID/name/slot lookup plus bounded directories
and one history-tail lookup. Its cost may depend on table size, key length and
ancestry depth, but not the number of commits or that slot's history length.
Historical predecessor queries are logarithmic in the relevant history.
Key enumeration and queries pay for their candidates/results; they are not
constant-time point reads. No successful storage pointer resolution allocates
or formats diagnostic text, although returned owning public Values may allocate
for their own text/bigint contents.

Write validation pays for input and affected schema, not a scan of all prior
staged writes. Cached original slots make no-op normalization linear in the
distinct affected slots; commit applies each effective effect once. Valid hints
avoid duplicate resolution. Count operations in tests; do not set unmeasured
nanosecond budgets or hide map/trie buffer allocation in a pointer-cost claim.

Complete creation/effect records preserve identity, removals and creation order
during replay (CORE-61, ENG-21). Writer-private caches avoid work proportional
to staged writes and repeated lookup at commit (ENG-71, ENG-72). Once-per-query
preparation avoids repeating candidate-independent work (ENG-61).

Every pointer follow multiplies the cost of a table walk, so successful-path
allocation and text-construction counters test the required hot-path behavior
directly. Complete pinned views give multi-call readers a consistent state;
independently pinning each call does not. These structural properties are
acceptance criteria, not numeric timing promises. See the workspace
[design rationale](../../dev-docs/DESIGN_RATIONALE.md).

## Requirement coverage and acceptance

Engine owns the following tests. Core owns the semantic suite; memory/shared
run it again through actual assembled databases. Provider implementation tests
are not duplicated here. Plain/checking worlds exercise roots through a small
engine-owned owner adapter; heap worlds exercise the real generations roots
and object table. The same model operations and apply algorithm run in both.

| Requirement | Design coverage and decisive acceptance |
| --- | --- |
| ENG-1 | Compile every public header and full engine tests with only the listed dependencies; audit no include/target path to files, journal, mapped or assemblies. |
| ENG-2 | Instantiate alternate store, UUID source, publication owner and journal sink through one Traits; no hard-coded collaborator type in algorithms. |
| ENG-3, ENG-4 | Fake permit/source count calls; engine calls no lock, time or entropy primitive; replay calls UUID source zero times. |
| ENG-10 | Pure reads on retained snapshots while later states publish; PropertyContents values/defaults/target concepts/schema graph share one view; cached stamps omit only exact schema matches. |
| ENG-11 | Staged validation, read-your-writes and pending creations; each compound fails without altering earlier pending work; query cursor owns its immutable start revision. |
| ENG-12, ENG-20 | Run one apply implementation on built records and replayed bytes; prohibit a second persistent mutation path in review. |
| ENG-21 | Long seeded runs compare complete canonical roots/segments for live apply, replay, varied addresses/hash seeds/check policies; failure then full-abandon retry also matches. |
| ENG-22 | Correct, absent and deliberately wrong hints produce identical bytes/results; valid hints reduce lookup counts and invalid hints never bypass ownership. |
| ENG-23, ENG-24 | Set/restore, absent remove, mixed effective/dropped batch, typed integer-to-real change, and full no-op; replay consumes encoded decisions and no-op allocates/publishes nothing. |
| ENG-30, ENG-31, ENG-32 | Instrument exact build/prepare/apply/freeze/durable/publish sequence; fail every point; definite failure retains old state, unknown poisons all session writes. |
| ENG-33 | Candidate mark frozen before callback, returned mark matches, mark survives reopen/replay; healthy owner can compare marks without reading record history. |
| ENG-40 | Present/tombstone/null histories at every cutoff, newest constant path, old snapshots stable across later writes. |
| ENG-41 | Byte-key property/instance prefix scans with long names and every tagged Key kind; cross-layer intern numbers differ without changing results. |
| ENG-42 | Distinct unit stores/object-ID namespaces; no ordinary stored edge crosses tiers; one unit commit never mutates another's roots. |
| ENG-43 | Repeated names/UUIDs consume one local dictionary identity; replay assigns same numbers; read misses do not intern. |
| ENG-44 | Explicit creation-order fixtures including merge child-only creates and instance UUID present in different tiers; replay/listings agree. |
| ENG-45 | Overlay follows new parent between calls; COW remains at creation view; transaction/fixed view remains coherent while parent commits. |
| ENG-50 | Wrong property/type/reference target, inherited definitions, cycles, staged schema changes and atomic failure fixtures; detached-definition raw reads remain available. |
| ENG-51, ENG-52 | Deferred: no existing-instance migration scan or evaluator in first build; read/schema boundary remains explicit. |
| ENG-60 | Descendant concepts, duplicate inherited UUIDs and pending creations yield each visible instance once in defined creation presentation order. |
| ENG-61 | All condition shapes against an independent small model; candidate-independent preparation once per query; PY-37..41 lowering, dirty-flush-before-capture and stable transaction query objects after edits/commit/rollback. |
| ENG-62, ENG-63 | Deferred: query tests expect scans; derived indexes are neither required nor authoritative. |
| ENG-70 | Grow commit count and one slot's history while holding table/ancestry shape constant; newest read store-operation count stays bounded. |
| ENG-71 | Grow prior staged writes while repeating a fixed-key operation; count trie/schema/storage work and force every event/ordinal buffer chunk boundary to prove no old-event copying or linear scan. |
| ENG-72, ENG-73 | Valid hints reuse resolved facts; no commit-time schema/slot relookup; parent writes during child tx do not change its captured view. |
| ENG-74 | Missing slot returns absence, no exception/message construction; null/null-reference remain present and wrong instance still errors. |

Additional seam tests cover root-slot/table-state publication, oversized value
chunking, failed root-holder preflight, bootstrap schema graph, lifecycle
operations during active transactions, merge lock-order assertions via fake
owner, multi-unit HistoryPosition presentation and complete Python read-token
semantics. Core's independent oracle must not reuse engine lookup/apply helpers.
Use reproducible operation traces, failure indices and fixed seeds.

PropertyContents fixtures include scalar/keyed/default references to derived
concepts, duplicate targets, recursive reference-type schemas, cached/uncached
graphs and concurrent overlay schema changes; consumers must need no target
lookup after the call. Compound fixtures fail every private allocation and
validation step after unrelated successful writes, then verify those earlier
writes remain usable/committable and no failed compound's identity/event leaks.
The fixed SlotRecord fixture uses GrowHistory::StoredRef without naming Head.

Syntax-aware checks inspect every source/header for braced control-flow bodies,
forbidden preprocessor conditionals, stored address-bearing fields and direct
OS calls, including inactive source alternatives. This is fast source checking,
not a claim to compile or run all target platforms during this design task.

## Implementation sequence and completion

1. Freeze core's logical fixtures, builtin manifest, ReadVersion/HistoryPosition
   semantics and engine/provider root/lease/stored-reference seams. Compile a
   minimal plain-root world and heap AssemblyTraits world first.
2. Implement canonical roots, dictionaries, directories, value blobs and slot
   histories, with no-op read and field-layout tests before model mutation.
3. Implement pinned read/definition/query/history functions and PropertyContents
   schema graph batching, including parent fallback/tombstone precedence and
   exact known-schema omission, against independent model fixtures.
4. Implement private builder, atomic compound deltas, validation caches and
   deterministic normalization. Prove no persistent allocation before apply,
   no staged-write scans and unchanged earlier work after compound failure.
5. Implement apply, hints and failure abandonment, then compare replay bytes
   before adding a durability sink. Exercise all structure allocation failures.
6. Add prepared tickets, publication hook/outcome state, NoJournal and failing
   sinks; verify no fallible work after durable confirmation/publication.
7. Add bootstrap, child modes, close and resolved merge batches; run core
   conformance and random layered histories on plain/checking and heap worlds.
8. Memory/shared instantiate unchanged engine; shared supplies real marks and
   lifecycle ownership. Python runs the same semantic surface through both.

The engine is complete when every nondeferred ENG row passes on isolated
worlds, canonical byte replay is demonstrated, dependency boundaries hold,
and memory/shared require no duplicated model algorithm. Native integration
also needs the documented rollover/sealing decision to pass; isolated plain
store results cannot establish it.

## Remaining contract gates

- **S-01 sealing:** a transaction may revisit its own object after allocation
  crosses a segment. STORE/TABLE/RADIX same-copy guarantees conflict with literal
  immediate irreversible GEN sealing. The proposed provider resolution freezes
  completed segments only at finalization/publication, but it requires a
  requirement clarification. The engine does not cap transactions, recopy own
  objects or suppress this fault. Force revisit/abort/retry across rollover in
  native integration tests. Async seal backlog versus bounded recovery remains
  a mapped/shared issue recorded in the workspace contract.
- **Provider spelling:** store leases/schema, radix reference value policy,
  generation root owner and prepared journal mark
  require tiny provider-consumer compilation fixtures. Their semantics above
  are specified; GrowHistory's required StoredRef capability is now supplied.
  Uncertainty is not permission for new dependencies.
- **Core fixtures:** fixed builtin UUIDs, record tags/limits, numeric comparison,
  history entry shape and merge dependency closure are frozen with core and
  the Python reference before independent implementations assert conformance.
- **Snapshot capture/progress:** the optimistic full-chain capture needs an
  adversarial writer test and explicit retry behavior. It is not a guarantee
  of bounded acquisition time under infinite concurrent writes.

No external package or infrastructure defect has been demonstrated to block
this engine design. Optional caches, index planners, migration evaluators and
reclamation are follow-up work, not hidden prerequisites for this deliverable.
