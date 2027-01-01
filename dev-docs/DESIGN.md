# gyldan-engine design

Status: 17 November 2026. Reconciled against the current
[requirements](REQUIREMENTS.md). This is a documentation design, not an
implementation or a report of passing runtime tests. Requirements govern;
proposed type names and local layouts below do not amend them.

## Replay from a record stream

`ReplayEffects<Traits>::read` builds an owning application plan from
Core's incremental unit check. It keeps the opening document, original
commit, original operation numbers and either the effective records
or a provider for their exact contents. A backing provider keeps selected
records in physical order and loads by that ordinal. Each application gets
a private cursor. Failure to load a selected record aborts the unpublished
candidate. Validation borrows candidate creations and writes through
read-only spans. Physical application then takes those buffers by move. A later write
to a slot already declared effective invalidates the change even if that
later write is dropped. Creations follow commit order. Apply only after
the assembly establishes durability and dependency eligibility. Callers
needing complete historical records continue to use `ValidatedChange`.
After moving a replay plan, call observers and apply on the destination.
The source may only be destroyed or assigned a new plan.

## Responsibility and scope

Engine implements the model for both native database assemblies: read a
captured view, build a transaction, and apply its records to a store. Its
templated implementations sit behind core's Storage and Handle interfaces.
Engine knows no files, processes, clocks, operating-system locks, Python
objects or YIDL. Shared owns recovery and file coordination; memory supplies
heap-backed collaborators.

The accepted [Engine/Memory decisions](ENGINE_MEMORY_DECISIONS.md) and
[implementation plan](ENGINE_MEMORY_IMPLEMENTATION_PLAN.md) govern the current
work. This document does not claim implementation or platform acceptance.
See the [shared brief](../../dev-docs/DESIGN_BRIEF.md) and
[dependency contracts](../../dev-docs/DEPENDENCY_CONTRACTS.md).

| Direct production provider | Contract used |
| --- | --- |
| [core](../../gyldan-core/dev-docs/REQUIREMENTS.md) | Model API, values/keys, versions, conditions, errors, generated record codec and semantic conformance. |
| [store](../../gyldan-store/dev-docs/REQUIREMENTS.md) | Transaction-aware allocation/copying, stored references, held values and checked access. |
| [generations](../../gyldan-generations/dev-docs/REQUIREMENTS.md) | First-build roots, heap segment spaces, immutable generations and publication. |
| [object-table](../../gyldan-object-table/dev-docs/REQUIREMENTS.md) | Copied-object identities and one table transaction per underlying store transaction. |
| [bplus-tree](../../gyldan-bplus-tree/dev-docs/REQUIREMENTS.md) | Ordered slot and identity lookup. |
| [grow-list](../../gyldan-grow-list/dev-docs/REQUIREMENTS.md) | Creation sequences and histories with bounded newest-entry access. |
| [radix-map](../../gyldan-radix-map/dev-docs/REQUIREMENTS.md) | Dense directories over the appropriate fixed/copying store. |
| [key-encoding](../../gyldan-key-encoding/dev-docs/REQUIREMENTS.md) | Canonical keys, tuples and prefix/range bounds. |
| [base](../../gyldan-base/dev-docs/REQUIREMENTS.md) | Semantic quantities, UUID source, stored fields and damage errors. |

GoogleTest and gyldan-testing are test-only dependencies. There is no include
or target path from engine to files, catalog, journal, mapped or either
assembly. BigInt is consumed through core's value contract; the encoder
remains independent of core and bigint. Core owns taut schema generation;
engine consumes its generated C++ API and introduces no second codec or new
direct tool dependency.

First-build engine tests use generations over heap segments. Direct use of
gyldan-store alone, and engine tests on its plain/test stores, remain deferred
as the engine requirements specify. Also deferred are migrations, query
indexes, reclamation and multiple-parent handle inheritance.

## Collaborators and modules

One Traits parameter supplies the unit's copying store, UUID source and
journal adapter. Assembly-supplied capabilities provide published views,
writer authority and publication without exposing their mechanisms.
Proposed cohesive modules are layout/roots, views/reads, schema/conditions,
builder, record application, commit, and handles/history/merge. All model
algorithms are templates, with no platform sections.

- Conditions are evaluated, and later indexes searched, by [gyldan-query](../../gyldan-query/dev-docs/DESIGN.md).
  Engine directly consumes the Query-owned condition exposed by Core, supplies the values of
  one view, and checks what needs the schema (ENG-65); gyldan-query owns what
  a condition means (QRY-10 to QRY-15).

- Writer authority identifies the target handle/unit and live session. After
  receiving it, engine rechecks the newest published state for root existence,
  closed state and other lifecycle preconditions (ENG-5).
- The owner starts the underlying store transaction, supplies generations'
  roots, and publishes the complete result. Engine never takes a lock.
- The journal adapter accepts core record bytes when each successful operation
  produces them. It supplies the prior durable mark, a fresh transaction
  identity and the eventual durability result. Its concrete implementation
  may be NoJournal or shared's journal adapter.
- Unit lookup and handle creation identities come from the assembly. Engine
  draws instance identities from its supplied UUID source; it does not draw
  handle identities.
- The owner gates current-state access during rebuild and owns the backing
  leases needed by retained snapshots. Writer capabilities and read ownership
  have separate lifetimes.

Exact facade and capability spellings are proposals. A small consumer/provider
compilation fixture must verify them before implementation depends on their
shape. No additional dependency is justified merely by a proposed interface.

## Persistent representation

The proposed layout uses one generations root slot pointing to an EngineRoots
object. Each published model state records:

- the unit identity, local change number and its complete captured ancestor
  version;
- the object-table state, including its root and next identity, and roots of
  the model structures;
- direct-parent UUID list, child metadata and closed state;
- the journal's durable mark from **before** this change, plus this change's
  own transaction UUID (ENG-33/36).

For a state produced by an operation in its own journal, the last two
journal coordinates distinguish that operation from a
different operation that later reused its change number. There is no guessed
future journal endpoint in a descriptor and no post-durability descriptor
patch. A root also exists for lifecycle operations that publish state without
taking a numbered change.

An initial empty state needs a distinct proposed representation: it has no
own journal transaction to name. This includes a newly adopted child whose
creation is recorded in the parent's journal before its first own operation.
The assembly validates the empty own history and the parent's adoption record;
engine never fabricates an own-journal record or substitutes the parent's
transaction UUID. Optional/sentinel spelling remains a provider proposal; the
initial-view representation must satisfy the provider check recorded below.

All stored numeric fields are big-endian. Runtime ownership, process addresses,
STL containers, caches and object representations never enter stored bytes.
Semantic initialization/cloning uses the provider's stored-field operations,
not memcpy of position-sensitive references. Prepare the containing object's
writable lease before installing a new structure root.

| Structure | Proposed layout |
| --- | --- |
| UUID/name dictionaries | Ordered logical identity to dense-number maps, with reverse directories. Names and UUIDs are interned once per unit. |
| Instance directory | Concept identity, visibility/creation metadata and a touch-history reference for each instance held by this unit. |
| Creation sequence | Fixed-size instance identities in the required creation presentation order. Unresolved ordering/ordinal decisions are listed below. |
| Slot table | Tuple of instance number, property-name number and canonical core key, mapping to a local slot identity. |
| Slot directory/history | A slot descriptor and grow-only history of local change number to value or removal. |
| Value storage | Immutable value payloads reached by the slot history. |
| Store properties | Separate slot namespace, without an instance UUID or schema definition. |
| Handle metadata | Direct-parent list, modes, child sequence, captured versions and closed state, as ordinary lifecycle state. |

Trees, lists and maps that copy objects use object-table (ENG-15). There is one
object-table transaction per underlying store transaction; it begins from the
last published state and exports its state before publication. The table and
underlying store checking policies remain independently selectable. Different
units have different tables and structures.

B+ tree values can hold plain dense identities, with reference-bearing fields
kept in registered slot/directory objects. The grow-list design's proposed
opaque stored-reference facade can hold a history reference without exposing
its head. That is a provider integration seam, not an engine-defined copy of
the provider's layout. Immutable list payloads cannot be appended into bytes
reachable by an older published transaction.

Schema is ordinary instance/slot data (ENG-106). There is no persistent
schema-only structure or schema-specific journal record. Process-private
schema caches derive their stamps from ordinary instance/slot histories and
the captured ancestor vector. They are disposable optimizations.

### Publication history metadata

Each publication descriptor carries the number of creations and touched slots
in its change. History readers use that publication's descriptor version and
load the lists on demand. Descriptor versions 1 and 2 store each entry in a
separately indexed row. The history of those published views stays available
when a later publication uses version 3.

Version 3 concatenates entries in order into indexed blocks, with separate
block sequences for creations and touched slots. Blocks use distinct index
keys from the earlier row-wise format. A creation entry is an
eight-byte interned instance ID. A touched slot entry is an interned instance
ID and property name ID, followed by one self-delimiting canonical key part.
An encoded entry that exceeds the 4 KiB block target occupies a block by
itself. The entry carries its existing representation, so this leaves the
maximum supported encoded selector size intact.

The descriptor carries separate entry and block counts. The block counts bound
hydration, including when a predecessor's extra blocks still exist in storage.
The decoder checks each consumed block for complete entries and verifies that
the decoded entry totals match the descriptor. The journal encoding is shared
by all three versions. Journal replay derives the publication history in the
segment format used by the rebuilding Engine.

### Values, validation and allocation limits

Engine storage preserves core Value type and content: arbitrary text bytes
including zero bytes, signed integers, all float bits including negative zero
and NaN, big integers, booleans, explicit null, references and null references.
A removed slot is a history state, not an explicit null. Stored-state
discriminants needed for validation are internal layout fields; they do not
become extra type tags in core's logical record encoding.

Big integers stored in engine memory use BIGINT-13's most-significant-first
magnitude API directly. Every numeric length/sign/coordinate has its defined
canonical stored form. Reads check state/type combinations, lengths, counts,
header marks and reference bounds before using bytes. Damage raises
base::Damaged (ENG-14), never absence or a guessed value.

A variable value uses a bounded immutable allocation with its length and
contents. The first-build tier uses one configured fixed segment capacity and
the uniform advertised allocation payload maximum of GEN-37. That maximum
accounts for segment headers, allocation metadata and all supported alignments.
Compute the engine value's complete representation size, including its own
metadata, against that maximum; do not treat physical capacity as payload or
advertise a larger limit for weaker alignment. No additional numeric or
fractional cap is chosen here.

Size and overflow checks precede an allocation request. A request above the
maximum produces the provider's named too_large refusal without changing its
mark, used extents, roots or segment state or creating a segment. Engine reports
the value limit under ENG-116 and publishes no partial transaction state. It
does not automatically request a larger segment or introduce chunk chains to
bypass this limit. Each stored value retains ENG-114's logical form and exact
content; arbitrary byte/number forms do not promise unlimited physical
allocation.

Individually fitting allocations can roll through any number of same-capacity
segments in one transaction. Automatic larger segments for oversized objects
and all sealed unused-tail trimming are deferred under
[Deferred storage features](../../dev-docs/DEFERRED_STORAGE_FEATURES.md).
Sealed files retain their original physical length. Deterministic replay,
multi-segment publication and retained-read guarantees remain first-build
requirements. Native sealing/protection qualification belongs to Shared and
its providers; Memory validates ordinary heap publication and compatible hooks.

### Ordered keys

Use key-encoding's tuple API for slot coordinates and its bounds for scans.
The provider already has the required order; engine adds no alternate
position tag or hand-built tuple delimiters.

| Core key order (CORE-54) | Encoder part |
| --- | --- |
| No key | No value |
| Boolean | Boolean, false before true |
| Integer, including position and arbitrary-size integer | One canonical integer part |
| Float | Float; negative zero normalizes to zero, NaN is refused |
| Text | Text |

Position 1 and integer 1 are the same slot. Integer 1, float 1.0, true and text
"1" remain distinct. BigInt's least-significant-first magnitude and two-way
sign pass directly to KEY-2; **the caller does not reverse bytes**. The encoder
owns its internal ordered representation and returns the same interchange form.
Stored Value floats retain their bits even though float keys normalize/reject
specific values.

Key enumeration merges logical keys, because local dense numbers differ
between units. It excludes no-key scalar values and removals. A list has no
stored length; shortening or insertion is the caller's sequence of ordinary
position writes/removals (ENG-118). Reference-valued index keys and index-owner
encoding remain deferred, with gyldan-query (its open decision 2); they are
unnecessary for the first-build slot table.

## Views and reads

A View captures its own unit and the complete parent chain, with one local
change number for each. Overlay views capture current parent state when the
operation starts; COW children retain their creation-time parent version.
A transaction keeps its original captured view even if a parent commits.
Historical local changes retain their recorded full ancestor base. A child
fixed before its first change uses its creation-time base (ENG-131–133).

The proposed capture algorithm double-collects monotone publication identities
and pins the corresponding immutable generations. It retries if the collected
vector changed. It must pass adversarial concurrency tests; no bounded retry
or wait-free guarantee is claimed. All reads within the operation use the
captured vector, never a partly refreshed chain.

For one slot, look in the handle's unit, then each captured ancestor until an
entry is found. A removal masks lower values. Newest access uses the history's
latest entry, so work does not grow with that slot's history length; historical
access uses predecessor lookup. A missing slot returns absence without an
exception; an unseen instance is a key error. Reading one property does not
gather the other properties of its instance (ENG-48/74). ENG-48 permits a
disposable, process-private read index over published state;
[READ_INDEX_DESIGN.md](READ_INDEX_DESIGN.md) designs it, and it is not
implemented.

Raw reads do not require the property's definition still to be attached.
Reading with definition metadata returns value, definition presence, required
and default from one view. A missing definition produces absent metadata;
an instance whose concept is not a concept produces the required value error.
Engine returns neither a default in place of absence nor a required-value
refusal (ENG-56/115).

Keyed reads merge each layer's property prefix with nearest-layer precedence,
deduplicate logical keys and remove tombstones. Store-property reads use only
the owning handle's history; children and merges never inherit them.

### Query results with class metadata

ENG-69 and CORE-122 require a C++ query/listing result that the object layer can
wrap directly. The proposed core-owned QueryResult carries the instance UUID,
actual concept UUID, captured query-view token and a reference to its schema
descriptor. Query results identify actual derived concepts, not merely the
concept named by the query. There is no per-result concept lookup or follow-up
schema read by the consumer.

The proposed cursor owns a finite identity-keyed descriptor graph shared by its
results. A descriptor contains the concept identity/name, inherited definitions,
property types/shapes, required/default metadata and the logical class metadata
needed by the wrapper. Type targets and inheritance edges refer to graph nodes.
Include default-reference target identity/concept metadata when class
construction needs it, without loading the target instance's property values.
Every descriptor has its class-schema view and stamp, distinct from the query's
matching view. No Python class, YIDL program or physical address is returned.

Prepare descriptors once per distinct concept/stamp, using a worklist and
visited identities. Recursive reference types form graph backreferences rather
than recursive object loading; the consumer can prepare class shells before
connecting those references. Inheritance validation retains its ordinary cycle
rules. The complete descriptor closure required for a result must be available
before exposing that result, even if the cursor builds graphs lazily as new
actual concepts appear. An empty class cache needs no additional reads.

Schema stamps cover the selected schema view's contributing ordinary metadata
histories and ancestor versions. Reuse a cached class only on an exact matching
identity, schema-view context and stamp; a local change number alone cannot
prove that an overlay's inherited schema is unchanged. Descriptors and their
references have owning lifetime independent of one cursor-advance call. Their
storage is process-local and derived from ordinary schema instances; engine
introduces no persistent schema-only index or second database (ENG-106).

A query started in a transaction captures its immutable base plus pending
values, creations and schema for matching. Its class-construction metadata uses
the separate starting committed schema required by the object-layer contract;
later schema edits do not regenerate those transaction classes. If a matching
instance's actual concept has no descriptor in that permitted schema, the
result makes that condition explicit so materialization refuses without another
lookup. Do not hide the match or substitute its staged schema.

Cursor membership and result metadata stay stable after later edits, commit or
rollback. They do not change the owning ObjectHandle's canonical registry:
Python wraps through that original handle and its classes, creates no sibling
handle, and does not permanently rebind an existing object to a query snapshot.
Later object reads follow the owning handle's normal rules. A query's pending
view is session-local, not a durable historical change or a new definition of
fixed().

Result construction reads identity and class metadata, not every property of
each matching instance (CORE-19). Conditions may read the properties they test;
ordinary properties remain on-demand reads. This contract adds richer query
results, not a new scalar property-batch getter. Engine evaluates conditions;
Python performs no query evaluation or result filtering.

### Rebuilding current state

Until the assembly completes rebuilding and publishes the final state with its
known handle-local change number, the facade cannot provide a new current view
or start a transaction on it (ENG-39, CORE-145). It reports named unavailability;
candidate roots and intermediate replay states remain private.

Already captured immutable views, including retained stale views, stay readable
without rebinding to the rebuilding state. Shared owns the filesystem barrier
and recovery mechanics. Engine exercises the contract through a fake owner and
adds no file or lock dependency.

## Building, validation and records

One transaction may be open per handle; distinct handles in one database may
have transactions simultaneously (ENG-75). Begin requires live writable state
and writer authority, rechecks the latest unit state, captures the full view
and obtains a fresh transaction UUID. The writer permit is held for the entire
transaction by the assembly.

The logical pending state contains each written slot's final value/removal,
created instances and the information needed to validate them. It keeps no
copy of values merely read. An original value is retained when a slot is first
written so commit can compare its final state without rereading it. Schema and
resolution facts are cached once per transaction and updated by that
transaction's own schema changes.

A proposed bounded-fanout byte trie indexes pending logical identities.
Lookup work depends on input/key length, not the number of preceding writes.
Append-only bounded chunks hold operation ordinals and required record bytes
without copying an ever-growing event vector. This record stream records
writes, rather than a second current-value cache. A setter never scans all
prior writes (ENG-71).

### Operation validation

Validate the visible concept, property definition and declared type against
the base plus earlier pending changes. A definition declared unknown accepts
any Value; absent definition/type and empty property names refuse. References
must be visible or null. Valid references to the declared target concept or
its descendants are accepted. Whether other visible target concepts refuse
remains engine open decision 4; do not silently settle that policy.

Concept inheritance walks the concept first, then parent keys in order, depth
first, visiting each concept once. Extends requires the correct parent UUID
key, visible concept target and an acyclic result. Extends/properties updates
also validate affected descendants for conflicting definition names. Reaching
one definition by two paths is one definition; two distinct definitions with
one name conflict.

Concept names are nonempty and unique among visible concepts. Concept lookup
returns the first match in the specified concept-list order (ENG-104).
Property definition metadata is single-valued; its name/type/default obey ENG-105.
A default requires a declared type and must agree with it whichever is written
second. These checks validate schema data; they do not apply defaults or
required flags to instances. The property attachment-key/name relationship
remains core's open decision.

A transaction can reuse a property definition by concept UUID and property
name while the captured schema remains current. It prepares a validator on
the first value that needs it, after the type and empty-name checks. Every
value still runs the validator. Reference checks use the pending view each
time. Prospective schema edits, staged schemas and transactions that have
accepted schema edits bypass this cache. A rejected edit cannot put its
candidate definition into the cache.

For the first write to a slot, validation and the previous-value lookup
can reuse the captured layer's read index when its stamp matches the
handle and change. A hit on both the instance and slot avoids resolving
local intern IDs. If either needs storage, resolve the instance ID once
for the first layer, including a missing ID. Property IDs also belong to
that layer alone. Each parent resolves its own IDs. Tombstones and causal
winner rules still determine the previous value and its owner.

One transaction-local trie entry per slot pairs its first original with
the last accepted operation number. Repeated assignments read the pending
delta and share the immutable original. Materialization can require local
ownership even when the final value matches the original. Install the
candidate trie only after journal admission so a rejected overwrite leaves
the earlier assignment effective. Scalar assignments without a move
request need no placement calculation.

Each mutator validates and prepares private state before installation. A
refused call leaves the transaction unchanged and emits no record. Atomic
create-with-initial-values validates the concept, name and each supplied write;
a failed creation leaves no instance or partial write. Proposed compound
define/attach helpers use the same private-delta mechanism and ordinary
create/set records. They introduce no privileged schema path or implicit
transaction. A nonempty creation name is an ordinary write of name, requiring
that property to be defined; an empty name writes none and refuses for a new
concept. Defaults are not materialized by engine helpers.

Instance UUID generation retries while the candidate exists locally, in the
captured ancestors or among pending creations (ENG-111). Source draws need not
rewind after refusal. Keeping UUIDs distinct from unseen child/sibling units is
a current assembly/source decision, not a claim that local checks prove global
uniqueness. Creation order is established at the successful creation call,
not commit time; a later rollback consumes its place (ENG-112). How that place
is represented durably remains the unresolved ordinal contract below. It is
distinct from a dense storage allocation ID.

### Immediate record delivery and no-op handling

Every successful mutating call produces core's record at that call and gives
it to the journal adapter immediately (ENG-11/28, CORE-68). Delivery does not
wait for durable I/O; only commit waits. The adapter's record queue may buffer
bytes while engine retains the logical delta. The single record stream and
commit body drive both live application and replay.

Core owns the taut-generated deterministic CBOR encoding. Engine constructs
its generated records and uses core's codec; Value and Key type are the
schema choice arm, with no extra engine type tag. Record big integers use
core's most-significant-first stored-magnitude path. The format version lives
once beside the records in the owning adapter's metadata, never in every
record (CORE-62/75/76). Encoded ordered keys, local IDs, child labels and
creation-place numbers never leak into records (ENG-28).

At commit, compare each final written slot with its start value using core's
type-and-content equality. Integer and float values differ; set-then-restore
and absent-at-both-ends slots have no effect. Creation is itself an effect.
The commit body records the dropped writes and all replay decisions.
Intermediate overwritten writes remain in the operation record stream;
applying only their final selected effect creates one history entry per slot.

A no-op transaction is ended in the journal as rollback (ENG-26); it publishes
nothing, consumes no change number and returns the handle's existing number.
It is not a committed transaction for outcome lookup. Ordinary explicit
rollback likewise applies no records. Removed absent values are rejected at
the call; no-op normalization does not make that invalid operation legal.

## Applying records and publishing

Applying accepts core records, the commit body and one complete starting
state. The same code runs for live commit and replay (ENG-20/21). Optional
hints from building retain resolved identities, schema and base coordinates;
they are validated before use. Bad hints fall back to normal resolution.
Hints affect work only, never allocation order or persistent bytes.

During replay, consecutive ordinary transactions can share validated
property definitions when the new base matches the last published capture,
including its inherited coordinates. The receiver invalidates this cache
on a changed capture, a concept or property edit, or a failed ordinary
publication. It checks every incoming slot, value and reference even on a
cache hit. Instance types are local to the prospective transaction.

Proposed deterministic application order:

1. Start the underlying generations transaction and matching object-table
   transaction from the published base; prepare the new root holder.
2. Process records in their prescribed order. Intern first-seen logical names
   and UUIDs deterministically, independent of hashes and addresses.
3. Create the recorded instances and lifecycle metadata, validating record
   identity, ancestry and required ordering. Apply only effects selected by
   the commit body; replay never decides no-ops or recomputes a merge.
4. Append effective slot histories and each affected instance's touch history
   once at this handle's local change. Apply store-property and lifecycle
   records through the same model path.
5. Export all roots, object-table state, counters, captured ancestor base,
   prior durable journal mark and own transaction UUID. Freeze the complete
   candidate before invoking durability.
6. Ask the adapter to finish the journal transaction with the commit body.
   After confirmed durability, perform the publication release operation.

All allocation, validation and candidate preparation precede durable
confirmation. Failed persistent application abandons the whole unpublished
generation, including unreachable allocations left by a failed structure
operation. It never later publishes holes caused by unjournaled failures.
The next attempt starts from the old published mark; canonical live/replay
bytes must agree for the same records and layout configuration.

The prior journal mark is captured before this change's durable end. The
operation's UUID is chosen at its start. Those are sufficient under ENG-33/36;
no prepare-ticket API predicts a future endpoint. Shared adapts the journal's
durability protocol. NoJournal supplies the same semantic calls and immediate
durability without framing or I/O; its exact absent-position representation
is a proposed provider type.

GEN-90–96 seal completed segments at publication, not allocation rollover.
An open transaction can revisit or abandon its own allocations across
rollovers. A failed publication seals nothing. Engine does not limit a
transaction to one segment or recopy objects merely because allocation moved.
The space owns seal recording and durability after publication; that work
cannot reinterpret a published model change as an ordinary aborted change.

| Result | State and next action |
| --- | --- |
| Ordinary build/apply rejection or definite non-I/O journal refusal | No publication; end the attempt and abandon candidate state. The old state remains usable. |
| Commit I/O failure, definitely uncommitted or uncertain | No publication from this attempt; permanently stale this storage session and preserve readable logical state. |
| Unknown durable outcome | The same stale transition; no rollback claim or automatic retry. |
| Durability confirmed, process stops before publication | Assembly recovery applies the committed records; engine has not exposed partial state. |
| Publication succeeds | Return the new local change; later cleanup cannot turn it into an ordinary abort. |
| No-op | End journal attempt as rollback and return the unchanged local number. |

A durability result must preserve the failure cause as well as durable,
definitely uncommitted or unknown: an I/O failure stales the session even when
absence of commit is certain (ENG-37). Error/result spellings remain provider
proposals. The assembly implements core's per-handle outcome lookup; the
engine facade does not infer it from a change number alone.

### Retained state after commit I/O failure

ENG-38 applies to C++ concept instances and Python objects equally. Freeze each
affected handle's captured published base and existing pending logical delta
into a read-only provider view, including other open transactions in the same
failed session. Preserve creations, values and removals, including previously
unread properties, collections, reference targets and schema. Do not reduce
this to cached Python values or claim the retained edits were durable.

Retained reads must not depend on candidate persistent allocations that
cleanup can reuse. Keep the logical delta and base ownership available before
commit can fail; do not depend on allocating a full object copy after an I/O
error. The assembly releases writer and writable-open capabilities after
required cleanup while retaining read leases. Fresh recovery, rebuilding and
allocation reuse cannot alter the old read view.

Every unit in the failed session becomes permanently stale. Mutations, new
transactions, public handle opening and in-place reopen refuse with the
proposed reason stale_after_io_failure. Following a retained reference for a
read remains possible; it is not a new writable handle open. A fresh session
never revives or silently rebinds old objects. Explicit close, destruction and
fork restrictions retain their separate existing rules. An arbitrary read I/O
error or normal validation failure does not invoke this commit-failure rule.

A handle transaction is the transaction recorded by that handle's journal.
After recovery confirms non-commit, retry starts a new UUID and can take the
same next local change only if no intervening numbered change consumed it.
Parent and child numbers are independent.

## Handles, histories, queries and merge

### Lifecycle and direct ancestry

The first root request names and creates the single root (ENG-81/CORE-24).
Later requests with that name return it; another name is a key error. Do not
invent a factory-default root label or a lookup-only first request. Root
creation is an unnumbered lifecycle operation, followed by the ordinary
recorded bootstrap transaction. Its built-ins use core's fixed identities.
The bootstrap commits as root change 1, and the first root request returns
only after it completes. The initial ready root reports local change 1; the
first changing caller transaction takes 2, while a no-op returns the current
number. Replay creates only the built-ins its records contain and does not run
a second manifest bootstrap. No extra baseline compatibility/version marker
is required. This supersedes the earlier direct, unjournalled change-0
alternative; Core's bootstrap numbering is resolved.

Root creation, child creation and closing each have their own recorded
transaction identity but no numbered model change (ENG-35). Child creation
records in the parent's unit. The assembly supplies the child UUID and
prepares the child before exposing the committed parent lifecycle state.
Shared owns its dual-lock and durable-child-journal protocol.
A child inherits built-ins through its captured ancestry and performs no
separate bootstrap. Its local number starts at 0 and its first changing
transaction takes 1, independently of the parent's number.

Child creation first rejects an open parent transaction with
`StateError(transaction_open)`, before drawing a UUID, starting journal work,
calling a unit factory or changing storage. The parent's unnumbered lifecycle
candidate installs the adoption entry, ordered child list and next-child
ordinal atomically in its root. Prepared physical child resources remain
private until this adoption commits. Factory registries and Catalog inventory
are not authoritative child lists and cannot expose orphan units.

Handle ancestry is a list in memory, stored metadata and lifecycle records:
empty for a root and one direct-parent UUID for a first-build child. It is
distinct from a Version's full ancestor/change vector and from concept
inheritance. Resolve parents in the same logical database; reject self-links,
indirect cycles and unsupported multiple-parent lists before publication,
metadata use or replay exposure. Never silently select the first parent.

Each handle has its own UUID. A root handle may use the logical database UUID;
that equality is permitted. Persisted UUID equality does not merge copied
directories or runtime instances. Multiple-parent handle precedence, capture,
labels and merge destinations remain deferred.

Child labels use the parent's label and its next committed child position,
and child listings preserve creation order. A failed child creation consumes
no committed label. Closed marks persist; closing an already closed handle is
a no-op, and closing with an active transaction refuses. Closed handles remain
readable but permit no new child, transaction or merge in either direction.
Fixed handles exclude pending changes and refuse all mutations/transactions.
Child creation during a parent's active transaction is refused as specified
above; that first-build policy is resolved.

Fixing at a local change must find that change. A supplied full version must
name the exact ancestor chain and existing changes. Additional base-consistency
restrictions on arbitrary full versions remain core's open decision. Instance
visibility comes from the handle's local creations, its captured ancestors and
its own pending creations; another holder never sees those pending objects.

### History and creation order

Each instance has a history of committed changes that created or effectively
touched it. Dropped and pending writes add none. An uncommitted new instance
has no last committed change. Selected-property histories deduplicate local
changes, omit the bootstrap transaction, and respect captured ancestor cutoffs.
A parent change retains its parent's UUID and local number.

Item history follows recorded visibility through the nominated handle. Use
all intervening transaction bases to place inherited effects between local
changes, retaining source handle/change and an owned mixed item snapshot.
Overlay history includes applicable later parent effects; copy-on-write is
bounded by birth ancestry. Omit parent effects hidden by overrides. A source
event before a child's birth uses an ancestor-backed item projection, not a
fictional Handle.at version. Separate previous/next transaction navigation
stays local to the nominated handle. No global clock is introduced.

### Queries

A listing includes instances of the requested concept and its derived
concepts, concept by concept in concept-list order. Within the specified
layer order it preserves instance creation order, deduplicating identities
held by child and parent. Within a concept, list child-local committed creations
first, then nearest-to-farthest ancestors, then pending creations. An inherited
override does not move the instance. New identities merged into the parent
append in relative child order. Whether every query promises listing order is
separate; there is no global creation clock.

At query start capture one immutable view. The Python wrapper may flush its
dirty objects before making that call; engine owns no Python buffering.
Prepare candidate-independent condition work once. Before reading candidates,
validate the entire tree: concept and property existence/type, ordered bounds,
reference-range refusal and empty property names. A malformed leaf anywhere
refuses the whole query.

Use the Query-owned tree received through Core directly; do not translate
it into a second AST. Prepare schema/slot access once per query, then
evaluate with Query against each candidate's stored values: what
all/any/not, the looks, missing values, numbers and ranges mean is designed
there (QRY-10 to QRY-15). Engine supplies the values of the captured view,
including the keyed entries an any-entry look reads.

First-build queries scan candidates; indexes are deferred for alpha, and the
index key layout, including the part that names the owner, is gyldan-query's
open decision 2. A cursor owns the view that selected its results and
supplies the complete identity/class metadata described above; its matching
set and metadata do not change when another transaction publishes. Raw
condition semantics come from core, not a second expression language or Python
callback evaluator. Canonical object reads remain governed by their owning
handle rather than by permanent rebinding to the cursor.

A per-concept instance B+ tree or other instance index is an undecided
optimization, not an alpha requirement. Query indexing is a near-term
post-alpha priority and is expected to be needed for product release; this
expectation does not create an approved hard release gate. Existing required
ordered slot/history structures and the B+ tree library remain in alpha.
Keep the query/result API stable so later indexes change execution cost,
without changing matching, views or object construction. With indexes, engine
keeps each index current as it applies records and binds it to gyldan-query
through `IndexTraits` over the B+ tree and the captured view's root;
gyldan-query plans the condition, chooses among the concept's indexes and runs
the skip-scan (QRY-20 to QRY-25).

### Merge

Merge reads child and parent at complete captured states, and changes only the
parent. Root, fixed or closed child, closed parent and an active transaction
on either refuse before effects. Selected properties of unseen instances and
empty property names have their specified errors. The owner supplies the
necessary permissions; engine performs no lock operations.

For selected effective child values/removals, overwrite the corresponding
parent values even if the parent changed them: CORE-106 specifies no merge
conflict detection. Equal values are skipped. Merge-all includes the child's
own slots and created instances. Store properties are excluded.

Bring missing owning instances, concepts and referenced targets according to
ENG-91 and CORE-104/105, preserving identities and the required creation
order. An instance brought only to own a selected merged value receives those
selected values; a newly needed concept or reference target receives the slots
its child unit holds. A visited-identity worklist avoids repeating dependency
creation when references form a cycle. Validate the complete prospective parent
result against its destination schema and refuse the whole merge on an
incompatibility, including absent required schema dependencies. How to select
additional definitions for an already-visible concept remains a separate
closure detail; it cannot license an invalid merge. Migration-aware repair is
deferred. Ordinary value overwrite is preserved rather than converted into
conflict detection.

The parent journal starts with the merge record, not a transaction-begin
record, followed by resolved ordinary creations/writes/removals and the commit
body. Replay applies them without recomputing the merge or fetching the child
to decide its effects. A repeated empty merge consumes no change number,
publishes nothing and gives the journal no operation. A successful merge takes
only the parent's next local number and leaves the child unchanged.

## Costs and test ownership

Point-read work may depend on table size, key length and ancestry depth, but
not the database's commit count or the slot's history length. Writes may depend
on their inputs and affected schema, but not prior transaction write count.
Cached resolution facts supply commit hints without repeated schema lookups.
Queries and key listings pay for the candidates/results they inspect.
Counting tests establish these bounds; no unmeasured timing claim is made.

Engine owns isolated tests over generations with heap segments and substitutable
journal/UUID/owner collaborators. Store and object-table checking policies are
varied independently. Core owns the reusable model conformance suite, which
memory and shared run on their assembled backends; engine does not claim to
run that suite itself.

Export the ENG-140 typed-world random suite with the model suites of every used
structure. Shared runs it again on its mapped store. A run must cover every
listed operation kind, several concurrently open handle transactions, rollback,
rejected writes, both child modes, merges, closes and retained historical views.
Compare independent model results and canonical live/replay bytes. Keep source
and oracle algorithms independent.

| Requirement | Design section and decisive acceptance |
| --- | --- |
| ENG-1, ENG-2, ENG-3, ENG-4 | Collaborators and scope: dependency audit, alternate traits, fake writer/source counters; no files, locks, clocks or replay UUID draws. |
| ENG-5, ENG-6 | Recheck latest lifecycle state after writer permission; golden big-endian stored fields on all supported hosts. |
| ENG-10, ENG-74 | Views and reads: coherent captured ancestry, absence without exception, unseen instance key error. |
| ENG-11, ENG-27, ENG-28 | Builder/records: successful call delivers one record immediately, refusal/read delivers none; only changed slots in logical delta; UUID/name record identities. |
| ENG-12, ENG-20, ENG-21, ENG-22 | Applying: one path, canonical live/replay bytes, valid/bad/absent hints, complete abandon after apply failure. |
| ENG-13, ENG-14, ENG-15 | Persistent state: restart same store, corrupted type/count/header fixtures, exported object-table root/next state and independent checking choices. |
| ENG-23, ENG-24, ENG-25, ENG-26 | No-op handling: last write per slot, set/restore, typed integer/float difference, creation effect, rollback journal ending and unchanged number. |
| ENG-30, ENG-31, ENG-33, ENG-36, ENG-37 | Commit ordering: complete candidate before durable call, prior mark plus own UUID, cause/result failure matrix, durable before visible. |
| ENG-32, ENG-34, ENG-38 | Stale state: all-unit write refusal, uncached retained reads, fresh recovery/reuse, lock-capability release by owner, retry UUID/number rules and ordinary failure distinction. |
| ENG-35 | Lifecycle: root/child/close each record one unnumbered unit; close-again is no-op. |
| ENG-39 | Pause rebuild replay: current reads/transactions unavailable, final publication exposes final number, older immutable snapshots stay readable. |
| ENG-40, ENG-41, ENG-43 | Slot layout: append-only histories and prefix locality; repeated names/UUIDs intern once; reads never intern. |
| ENG-42, ENG-45, ENG-130, ENG-131, ENG-132, ENG-133 | Unit/view isolation: overlay and COW parent changes, independent numbers, full recorded bases, fixed states before/after first child change. |
| ENG-44, ENG-112, ENG-122 | Child/ancestor/pending creation presentation, append-on-merge placement, captured visibility-relative item history, qualified provenance and rollback-consumed private presentation places. |
| ENG-46 | Store properties: own-layer-only values/history, pending changes, no child inheritance or merge. |
| ENG-47, ENG-48 | Slot reads/removal: tombstone masks ancestors, earlier value retained, absent remove refuses; one-property read does not gather other properties; reads with the read index on and off agree. |
| ENG-50, ENG-53, ENG-54, ENG-55, ENG-56 | Validation: pending schema, missing definitions/types, unknown type, empty names, visible/null references, enforced target concept and transitive subclasses, unrelated-target refusal, no default/required application. |
| ENG-51, ENG-52 | Deferred migration checks/evaluator; first-build schema edits do not scan old instances. |
| ENG-60, ENG-65, ENG-67, and QRY-10 to QRY-15 of gyldan-query (moved from ENG-61, ENG-64, ENG-66, ENG-68) | Queries: inheritance/deduplication, once-only preparation, exact mixed numbers, whole-tree refusal, missing/negation/entries, stable cursor and every range type/bound. |
| ENG-69 | Direct result wrapping: actual derived concept, owned deduplicated descriptor graph, complete metadata before each result, recursive types and cold/stale class caches; no per-result identity/schema calls or eager property gathering; pending matching and starting-schema classes remain distinct, with canonical object-handle rules preserved. |
| ENG-62, ENG-63 | Deferred indexes; first-build scans remain the only query path. Their search is gyldan-query's (QRY-20 to QRY-25). |
| ENG-70, ENG-71, ENG-72, ENG-73 | Counting tests grow history/prior writes separately; bounded-chunk boundaries, reused resolution facts and parent publication during child transaction. |
| ENG-75, ENG-76, ENG-77, ENG-78, ENG-79 | Independent per-handle transactions, complete captured views, read-your-writes for every read form, every state refusal and unchanged transaction after rejected write. |
| ENG-80, ENG-81, ENG-82, ENG-83, ENG-84, ENG-85, ENG-86 | Ordinary bootstrap capture/replay at root change 1, ready-root receipt, first changing root caller change 2, child local 0/first change 1, first-root naming, stable child labels, atomic child adoption/list/ordinal, early transaction-open child refusal without source/journal/factory effects, fixed-version validation, close semantics and visible-instance checks. |
| ENG-87, ENG-88 | Root/child identity and ancestry lists: root/database UUID equality, empty/singleton list, foreign/self/cyclic/unsupported parents, separate full versions and concept inheritance. |
| ENG-90, ENG-91, ENG-92, ENG-93, ENG-94, ENG-95 | Merge: overwrites/removals/dependency creation, child unchanged, all named refusals, repeated no-op, parent-only numbering and resolved replay records. |
| ENG-100, ENG-101, ENG-102, ENG-103, ENG-104, ENG-105, ENG-106 | Ordinary schema records: inheritance traversal/cycles/descendant conflicts, shared definition deduplication, unique names, metadata type/default checks and historical schema visibility. |
| ENG-110, ENG-111 | Atomic instance creation and local/visible/pending UUID collision retries; unrelated-unit uniqueness remains a source/assembly decision. |
| ENG-113, ENG-114, ENG-115, ENG-116, ENG-117, ENG-118 | Canonical key order and integer/position identity; all successfully stored Value bits/bytes, absent definition metadata, maximum fitting value and too_large refusal before allocation-state changes, multi-segment transactions of fitting values, list removals and position histories. |
| ENG-120, ENG-121 | Committed instance touch histories, no pending/dropped changes, no last change for a pending creation, strict previous-change cutoff. |
| ENG-140 | Exported typed-world run and each structure's model suite; heap execution here and mapped execution by shared. |

Additional integration vectors cover core's generated CBOR record/commit forms,
MSF stored bigint versus direct LSF key interchange, float/text preservation,
a format version beside the stream, and the required query-result metadata.
An invalid transaction or unknown record cannot be partially applied.

Syntax-aware source checks must inspect disabled platform alternatives for
braced control flow and explicit conditional boundaries. Engine has no platform
code. These are future implementation checks, not claims that source migrations
or all-platform builds have already run.

## Implementation sequence and completion

1. Freeze supported core record fixtures and the resolved semantic decisions;
   compile the traits/root/reference seams with generations over heap segments.
2. Implement canonical roots, object-table integration, slot histories and
   allocation limits; validate corrupted-state handling before model mutation.
3. Implement complete captured views, raw/metadata/keyed reads and immutable
   cursor views, then query/schema validation against an independent model.
4. Implement private deltas, atomic creation/compounds, immediate journal
   delivery and commit no-op bodies; count repeated-write and chunk-boundary work.
5. Implement the sole apply path and prior-mark/own-UUID descriptors; compare
   exact live/replay bytes under allocation failures and rollover/abandonment.
6. Connect durability/publication, retained stale views and rebuild gating through
   fake collaborators, then exercise lifecycle, history and merge semantics.
7. Export the typed-world suite. Memory/shared instantiate the same engine and
   run core conformance, with Python consuming their shared semantic surface.

For the alpha milestone, scans satisfy the query requirement and the
per-concept instance index remains optional. After alpha, prioritize query
index design and implementation toward expected product-release needs; choose
the instance-index structure then. This roadmap does not defer the existing
ordered storage requirements or turn an undecided optimization into a release
acceptance gate.

Completion requires every nondeferred requirement's checks to pass and every
decision affecting its behavior to be resolved. No isolated heap result proves
filesystem durability. No direct-store test world or query index is a hidden
first-build prerequisite.

## Decisions and integration checks still required

These are current requirement questions or provider proofs, not permissions to
change requirements or dependencies.

- **Creation positions and replay:** ENG-112 says a rolled-back creation uses
  its place permanently; ENG-28 forbids the place in records, and ENG-21 requires
  identical replay bytes from committed records. A persistent consumed ordinal
  cannot simply be reconstructed from records that omit rolled-back work.
  Distinguish logical presentation places from physical dense IDs and settle
  the required representation/observability before claiming deterministic
  creation placement. This is a requirement interpretation issue, not license
  to journal rollback effects or reuse a prohibited place.
- **Initial state without an own journal operation:** ENG-36 describes every
  published unit state as carrying its own journaled change UUID. Initial
  empty states and a child adopted by its parent's transaction need an explicit
  no-own-operation case. One proposed representation is an empty layer with
  no own published journaled generation yet, plus its adopted parent base.
  Confirm that representation against generations' roots and shared's
  readiness checks; this is a provider proof, not an established contradiction
  or permission to add a synthetic child transaction.
- **Cross-layer presentation:** apply the agreed child/ancestor/pending creation
  order and append-on-merge placement. Item history follows captured visibility
  and retains provenance/mixed states; transaction navigation stays local.
  These decisions do not introduce a global clock.
- **Unseen-unit UUID collisions:** engine open decision 1 needs an assembly/
  source agreement. Per-handle visibility checks alone cannot prove database-wide
  uniqueness under concurrent sibling creation.
- **Schema/merge choices:** property attachment name consistency and selection
  of newly added definitions for visible concepts remain separate details.
  Strict whole-merge validation and transitive reference-target enforcement are
  settled. Preserve ordinary child-wins value overwrite and defer migration
  repair; an invalid destination result never becomes an accepted merge.
- **Lifecycle choices:** permitted arbitrary full versions and public threading rules
  remain core decisions. Root naming, direct-parent list shape and closed-child
  merge refusal are already requirements. Bootstrap numbering is settled:
  recorded root change 1, first changing root caller 2, child initial 0/first 1.
  Child creation during an open parent transaction is also settled: refuse
  before source/journal/factory/storage effects; publish adoption/list/ordinal
  atomically only after successful preparation.
- **Generated value fixtures:** core's codec must preserve ENG-114's text bytes
  and float content while meeting CORE-75/76's deterministic schema encoding.
  Engine uses those fixtures and does not introduce a second codec, reject
  arbitrary stored Value bytes, canonicalize stored NaNs or duplicate type tags.
- **Provider verification:** prove the opaque stored history reference, captured
  base lifetime, asynchronous record delivery, atomic refusal of compound
  operations and post-publication seal reporting with small integration
  fixtures. A failed proposal is not evidence that a dependency must change.
- **Capture progress:** validate optimistic ancestry capture under adversarial
  publishers; retry behavior is explicit, but bounded acquisition time is not
  promised.

Sealing timing is settled by GEN-90–96. Repeated mutation, rewind/abort across
rollover, interrupted sealing and rebuild remain acceptance checks under that
rule, not an unresolved allocation-time sealing conflict.
