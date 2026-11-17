# Engine and Memory implementation plan

17 November 2026. Implementation work plan, not a report that Engine or Memory
is implemented. It incorporates the decisions agreed after the older requirement
and design drafts. Where those drafts still list these decisions as open, the
decision ledger below controls this work; reconcile their wording separately.
This plan creates no new production dependency and no baseline-version marker.

## Outcome and scope

Implement the complete nondeferred Engine, using Memory as its first real
database assembly and Core conformance driver. Engine owns the model once.
Memory supplies heap storage, unit ownership, sessions, sources, exclusion and
optional logical record capture. Later Shared supplies a different assembly;
it does not acquire a second schema checker, model mutation path or replay
algorithm.

The deliverable includes ordinary model operations, schema as data, both child
modes, fixed/captured views, listings/queries, history, strict merges, full record
capture and replay, rollback/resource failures, named diagnostics, packaging,
reusable suites and GCI validation. Use the actual data structures and store
bindings; a broad std::map/vector database snapshot is not the implementation.
Small independent maps/vectors belong in the oracle and private pending deltas.

Query indexes/statistics, migration-aware schema transformation, multiple-parent
handles, allocator reclamation, automatic larger segments and sealed-tail
trimming remain deferred. Scans satisfy first-build queries; the B+ slot/index
storage and ordered history requirements are not deferred with query indexing.

Native Shared durability, file recovery, seal/protection completion, typed cold
mapping and multiprocess qualification are **not Memory completion gates**.
Specify compatible capabilities now and test ordinary Engine protocol ordering
with unit collaborators. Implement and qualify native guarantees in Shared and
its providers when that assembly is built. Memory promises no power-loss
persistence and must not simulate a successful native seal.

## Accepted decisions

| Topic | Decision for implementation |
| --- | --- |
| Core bootstrap | Root creation is an unnumbered lifecycle operation. Create the fixed Core ontology by ordinary recorded model operations in root change 1; expose the ready root only after that bootstrap completes. The first changing root caller commit is 2. Children inherit the ontology, start locally at 0 and first change at 1. No extra baseline-version marker is added. |
| Normal ontology | User-created concepts, definitions, inheritance and edits are ordinary instances/slots, checked, journalled and replayed through normal model operations. There is no parallel persistent schema database. |
| Topology | A root has no direct parent; a child has exactly one. Keep list-shaped ancestry metadata but reject unsupported multiple parents and invalid same-database/cycle relationships. |
| Child creation | Refuse an open parent transaction with StateError(transaction_open) before UUID/source, journal, factory or storage effects. Atomically publish child adoption, ordered child metadata and next-child ordinal in the parent root as one unnumbered lifecycle operation. Factory/Catalog inventory is not authority to expose a child. |
| Creation presentation | Within a concept, yield child-local committed instances, then ancestors under nearest-layer deduplication, then pending creations in their creation order. A merge appends newly introduced instances to the parent's committed order, preserving their relative order from the child. Keep concept-group ordering and inherited-concept traversal required by ENG-44. |
| Merge | Strict, complete preflight against the parent's prospective schema. Reject the entire merge for incompatible/ambiguous schema, name/definition collisions, invalid references or invalid ordinary writes. Do not silently import an incompatible state. Existing child-wins value overwrite remains; migration-aware reconciliation is deferred. |
| Reference target | Validate the referenced instance's concept against the definition's target using transitive concept inheritance. Null reference remains a valid reference value; explicit null is another value kind. |
| Transaction navigation | New previous/next transaction navigation is receiver-local. An ancestor's transaction number never becomes a transaction of the child. |
| Instance-history convenience | Existing last_change/change_before projections retain effective instance-history meaning and layer-qualified provenance. A pending-only instance still has no committed last change and uses the existing KeyError behavior. |
| Owned item history | New instance_history/property_history cursors own captured item snapshots and expose contributing layer/change provenance and exact mixed read state. They do not fabricate a child Handle.at/version before the child existed. An empty committed history yields an empty cursor. Names are additive interface sketches until the provider seam is reconciled. |
| Recorded bases | Every numbered change retains its complete ancestor base, including ancestors newer than its parent's latest local change. No global change counter or invented cross-layer timestamp is added. |

Creation-order places allocated during a pending call must not become durable
unrecorded allocator input. Preserve pending relative order and committed
creation UUID order explicitly; physical dense IDs/append ordinals are assigned
deterministically by apply. If an internal presentation token is consumed on
rollback, it is not a public ordinal, stored hole or journal field. Replay of
committed input must not need the discarded attempt's private token.

The latest Core bootstrap decision replaces the earlier direct, unjournalled
change-0 baseline in this conversation. Capture contains the unnumbered root
lifecycle event followed by the ordinary numbered bootstrap transaction at 1.
Replay applies those recorded builtin operations exactly once, without
regenerating them from the current manifest. A root receipt is exposed only
after bootstrap completes. A no-op caller commit consumes no number; a changing
root commit first takes 2. A child's creation consumes no local number and its
first changing commit takes 1. No extra baseline marker is introduced here.

## Provider readiness and selected foundations

Use the normal public APIs, not scratch headers as production dependencies.
The MacBook probe supplies behavioral/algorithm reference material, particularly
the read/build/apply separation, logical identities and layered slot lookup.
Preserve those mechanisms while replacing old concrete generations/database
types, native metadata and legacy error/API spellings.

| Provider | Existing seam consumed by this plan |
| --- | --- |
| Core | ModelTraits, HandleProvider/StorageProvider, owning Value/Key/Version, Core-configured Query conditions, QueryMetadata/InstanceCursor/ViewGuard, Records/Commits/RecordedUnit and CoreConformance. Core's package tests are not proof that a concrete backend conforms. |
| Generations | GenerationStore<Space, Lock, Check>, HeapSegments, HeapLock, SegmentSize, begin/latest/publish/abandon, transaction roots/marks and previsibility hook. The delivered heap milestone is usable; sealing_supported is currently false. |
| Object table | TableStore<Base, Check>, transaction(table, base_tx, state), ref/stored_ref and fixed families, StoredTableState, state/hold/complete/discarded. |
| B+ tree | BPlusTree<Binding, KeyPolicy, Value, Capacity>, RadixBinding<S>, domain Writer/Reader/Mutation, DirectByteKeys/AdoptedByteKeys, InternPool, composable prepared roots/state. |
| Grow list/history | GrowList<S, Entry, Binding>, GrowHistory<S, Key, Value, Binding>, one explicit shared domain, immutable branches and copied heads, predecessor and constant-access newest location. |
| Radix map | Allocation-only persistent directory, stored root and prepared Batch, central held-reference codecs. |
| Key encoding/Base | Canonical typed tuple encoding/bounds and unsigned-byte order; typed quantities, UUIDs, fixed-endian fields, StoreObject and named damage. |

Core's generated Taut foundation is already one compiled dependency owner.
Engine consumes Core's exported target and codec rather than adding another
foundation translation unit or a competing logical record codec.

## Concrete module and target ownership

Paths below are planned source files, not existing implementation claims. Keep
headers cohesive; split private helpers when a module grows. Root CMake/presets,
cmake/gyldan-engine-config.cmake.in and tests/consumer provide the exported
header-only `gyldan::engine` target. Memory similarly exports `gyldan::memory`.

| Engine path under include/gyldan/engine/ | Responsibility |
| --- | --- |
| traits.h, capabilities.h | Typed collaborator contracts, assembly binding and publication/journal completion vocabulary. |
| layout.h, roots.h | Canonical stored value/key cells, immutable blobs, root anchor/model root, counters and checked decoding; no live Core Value/string/pointer is stored directly. |
| unit.h, view.h | One unit's store state, held generations, complete ancestry capture, local-change lookup and readiness boundaries. |
| directories.h, slots.h | UUID/name interning and ordered slot/store-property directories using the actual B+ bindings. |
| schema.h | Templated reader algorithms for concept ancestry, inherited definitions, name/type/default/shape checks and reference target validation. No Query evaluator duplication. |
| builder.h | Private changed-slot delta, pending creations, compound validation, record preflight/delivery and no-op decisions. |
| apply.h | The sole deterministic persistent application path for live commits and replay. |
| journal.h, capture.h | Logical writer contract, NoJournal, owning recording contracts and separate committed-source vocabulary. Assembly capture storage may live in Memory. |
| commit.h | Preparation, durability callback, visibility, completion and logical failure/retention transitions. |
| lifecycle.h, merge.h | Root/baseline/child/close and strict merge expansion into ordinary recorded effects. |
| history.h, query.h | Receiver-local navigation, effective history/captured item cursors, scan queries and complete owned schema metadata. |
| provider.h, engine.h | Concrete templated Core provider adapters and public umbrella; no second model in Memory. |
| testing/model.h, testing/structures.h | Exported typed world/oracle runs and composition of provider suites; no counters required by portable worlds. |

| Memory path under include/gyldan/memory/ | Responsibility |
| --- | --- |
| options.h, sources.h | Generations-owned segment-size validation, public source aliases, explicit UUID/process service installation. |
| database.h, session.h | Retained database owner, fresh session epochs, runtime database identity, lifecycle and factory overloads. |
| units.h, traits.h | Stable per-unit owner/HeapLock registry, heap Engine binding, caller-held authority and readiness. |
| records.h, replay.h | Owning optional capture, committed replay input and fresh-owner reconstruction through Engine::apply. |
| testing/world.h | Core World create/reopen, deterministic sources, resource/failure controls and observation hooks. |

Tests are parallel to these modules: tests/composition_test.cpp,
layout_test.cpp, view_test.cpp, schema_test.cpp, builder_test.cpp, apply_test.cpp,
commit_test.cpp, lifecycle_test.cpp, merge_test.cpp, history_test.cpp,
query_test.cpp, model_test.cpp and package consumers. Memory owns its assembly,
capture/replay, session/source/exclusion and Core-world tests. Optional test
helpers stay test-only. Do not edit unrelated dirty provider work to make an
unverified interface assumption compile.

## Real structural composition and persistent root boundary

For a unit, define `Base = generations::GenerationStore<HeapSegments, ...>` and
`S = object_table::TableStore<Base, table_checking>`. The object table's own
radix map always uses Base. Model copied records and copied heads use S.
B+ and grow-list nodes use their public bindings over the appropriate S fixed
allocation family. Their immutable descriptors/slot directories are the
implemented algorithms, not a replacement map in Engine.

Start with supported RadixBinding<S> and RadixSlots<S> integration and measure
their directory overhead. Do not reach into TableStore's private radix root to
pretend shared reservation/inline-slot APIs already exist. If reusing one
production slot directory is required, implement an explicit lawful binding
against an agreed provider seam and qualify it as a separate composition
change. Each domain/state/root is explicit; no global current writer or ID
allocator is introduced.

Generations set_root accepts a **Base fixed reference**, not S::fixed_ref or an
S copied reference. Keep a Base-allocated anchor containing the table's
StoredTableState and an explicitly typed canonical ModelRoots ObjectId scalar.
After binding the table state, resolve that scalar through the public
S::ref<ModelRoots>::to(id). Do not reinterpret the scalar as a stored-ref object
or forge an S lease over a Base allocation. The tiny composition fixture must
prove this bridge before other modules depend on it.

All model records containing S::stored_ref/S::stored_fixed_ref, B+ stored roots,
grow domain references and other S semantic fields are created through S and
accessed through S views/leases. Base anchor fields use Base access. Add lawful
ObjectLayout/MemberLayout specializations for noncopyable stored fields; real
construction and cloning follow provider contracts.

Candidate construction order is mandatory:

1. Open Base writer, load its Base anchor, bind exactly one S transaction from
   the saved table state, and resolve ModelRoots.
2. Perform all model/structure preparation and installation through S. Prepare
   paired intern-pool/index and domain/root writes before their no-fail commit.
3. Complete ModelRoots changes, including any final operation that allocates a
   copied object, domain, root or reference-holder through S.
4. Capture **final** `table_tx.state()` only now. Store it and the root ObjectId
   in a new Base anchor; install the Base root slot. Base-only anchor and
   generation-descriptor allocation must not mutate the saved S table.
5. Prepare/freeze publication resources, invoke logical durability, publish
   Base, then call table.complete with the captured final state and Base view.
   On abandonment, abandon Base and call table.discarded. Never publish Base and
   silently drop the still-open table adapter.

The root bundle also retains layout identity, handle mode/parents, current
local change, full recorded ancestor bases, all directory/domain roots,
creation order, children/close state and prior journal mark plus own attempt
identity where an actual journalled operation exists. Initial empty/adopted
child state has an explicit absence of own journal operation. No synthetic
child transaction, predicted current journal endpoint or baseline marker is
needed.

## Milestones and acceptance

### M0 — Compile the actual seams and freeze the private layout

Implement traits/capabilities, minimal typed quantities and the root bridge.
Compile a two-payload composition on GenerationStore heap -> TableStore ->
B+ tree and GrowHistory. Exercise both checking choices independently and
retain old roots after first/repeated writes, split, history append and abort.
Create an ordinary schema instance through S and reopen it through the anchor.

Run exported allocation/table/radix/B+/grow suites on the actual compatible
worlds/bindings, preserving each suite's required context; do not register a
world with invented lifecycle/counters. Prepare one buildable consumer and
installed target at this milestone.

Acceptance: real source/installed composition, no hidden files dependency,
canonical bytes/layout checks, correct holder/reference families and no leaked
runtime addresses. A discovered provider defect is a narrowly reported
integration issue, not permission to copy its implementation into Engine.

Requirements: ENG-1/2/6/15/40–43/140; TABLE-1/20/50–52/70–71;
BPT-60, GROW-70, RADIX-50 and applicable GEN/STORE conformance.

### M1 — Stored model state and recorded bootstrap

Implement checked value/key cells and blobs, UUID/name directories, ordered
slot keys, per-slot histories, instance touch histories and store-property
histories. Preserve every supported Core Value bit/byte and canonical key
identity. Key encoding owns ordered bytes; Engine owns its stored cell format.
Size arithmetic and all representation overhead are checked before allocation;
derive limits from the configured provider rather than an arbitrary cap.

After the unnumbered root lifecycle event, construct Core's fixed baseline
through an ordinary bootstrap transaction at root change 1. Builtin identities
come from Core, while attempt identity and record/commit handling use the normal
transaction machinery. Read the resulting schema through the same directories
and histories as normal schema. Ordinary ontology edits use that same
builder/record/apply path. Do not expose the root before bootstrap completes.

Acceptance: baseline fixture identities/metadata/order; root ready at 1; a no-op
root commit still returns 1, and the first changing caller commit takes 2;
children inherit built-ins, start at 0 and first change at 1; capture and replay
the ordinary bootstrap exactly once; raw zero/null/absence and
float-bit preservation; corrupt kind/length/count/root refusal; smallest
supported segments, rollover and correct oversized-value refusal.

Requirements: ENG-6/13/14/40–48/80/106/113–118; CORE-50–56/75–78/130
and the superseding recorded-bootstrap decision.

### M2 — Views, raw reads and schema algorithms

Implement complete captured ancestry, overlay-current and COW-birth cuts,
local-change/Version resolution and read-your-writes. Live operations capture
once, then every read uses that cut. Validate actual topology/causality using
stored bases, not only Core Version's structural checks. No cross-tier pointer
or direct comparison of unrelated local change numbers is permitted.

Schema functions consume an injected reader exposing concept_of, try_get,
keys and own-definition access. Traverse concept parents in required keyed
depth-first order with deduplication and cycle checks. Resolve inherited
definitions, detect conflicting names, and validate property shape/type/default
and required invariants, including transitive reference target membership.
Construct hypothetical overlays for compound validation; do not mutate the
persistent store or gather the whole database to validate one operation.

Acceptance: diamonds, conflicts and cycles; detached definitions; raw reading
without defaults; valid/invalid target subtypes; definition edits and child
overrides; consistent root/parent/grandparent cuts under publication; bounded
newest-slot reads independent of slot history length.

Requirements: ENG-10/14/45–56/74/76/77/100–106/115/130–133;
CORE-7/31/80–95/130–138 and adopted target enforcement.

### M3 — Builder, atomic compounds and live Core providers

Keep only pending changed slots/tombstones, pending creations and required
bookkeeping in process memory. Retain the captured base; do not copy values
merely read. Validate whole operations and prepare local mutation/record
resources before delivery. A rejected create or schema edit leaves no partial
logical change. Successful calls emit Core owning records immediately.

At build, compare final slot values with their starting values using Core
type/content identity, not Query numeric equality. Preserve original record
order, select final effective writes and retain complete creation UUID order
in the commit body. No-op transactions roll back the journal attempt, publish
nothing and consume no local change. Keep UUID-source and unit identity
responsibilities explicit; replay does not invoke the live creation source.

Wire Engine's concrete HandleProvider/StorageProvider to Memory early. Cover
every actual pure-virtual method, including guard/state/identity inspection.
Compile and execute CoreConformance against the real Memory World as features
land; temporary missing features fail visibly, not by silently inherited stubs.

Acceptance: atomic multi-property creation/refusal, repeated same-slot writes,
set/restore and absent/absent no-ops, integer/real identity differences, pending
reads, source/copy/record resource failures, streaming delivery counts and
independent simultaneous handle transactions.

Requirements: ENG-5/11/20–28/48/75–79/110–112; CORE-10–18/60–68/78/90–91.

### M4 — One apply path, normal commit and reopen

Implement apply using Core Records/Commits/RecordedUnit and the root order
above. Live commit and replay call the same apply implementation. Validate
hints; invalid/absent hints use normal resolution and never change allocation
order or bytes. Names/UUIDs are interned in prescribed order, never hash or
address iteration order. Apply only the recorded effects; do not rediscover
no-ops or recompute merge selection.

NoJournal follows the same prepare/apply/publish pipeline with an absent mark
and immediate logical completion. Root, child and close are lifecycle events;
close is idempotent as required and differs from session close. Child creation
prepares its independent unit, parent metadata and registry ownership before
exposure; failures consume no published child label or half-visible unit.
An open transaction on the parent is refused before drawing the child UUID,
starting journal work or invoking the factory/storage. The parent's adopted
child list and next ordinal install together in its one lifecycle publication.
Physical factory/catalog inventories cannot make an unadopted child visible.

Acceptance: exact live/apply/replay persistent bytes under identical layout and
mark inputs; Root/table/domain state survives Memory reconnect; object copies
and touched paths only; abandoned candidates leave published allocation/root
state; pointer/ID counters and per-handle numbering continue correctly.
Include refusal spies for an open parent transaction and fault cuts around
parent adoption: no UUID/journal/factory side effect on early refusal, and no
committed orphan/list/ordinal mismatch after a failed preparation/publication.

Requirements: ENG-12/13/15/20–39/80–88/130–133; TABLE-22/27/29/42/50–52;
MEM-1/3/9/11/12/13.

### M5 — Histories, creation presentation, strict merge and queries

Implement local transaction navigation independently of item histories. It
uses only transactions of the receiver's layer; no parent-local number is
relabelled as a child transaction. Preserve existing effective instance-history
convenience projections and add owned instance/property history cursors.

Each item cursor pins its captured receiver context, relevant committed touch
streams, all recorded bases and an owned read-only item snapshot. Report real
layer/change provenance. Reconstruct the visible mixed state through those
bases; do not substitute a Version containing a child before its birth or
create a fictional Handle.at to make the item readable. Use captured causal
cuts/provenance rather than a global wall-clock/change ordering. Exclude
pending/no-op/dropped effects and parent writes hidden by the receiver's
effective state. Deduplicate relevant events and preserve tombstone semantics.
An empty committed cursor is valid; last_change of a pending-only instance
continues to refuse as currently specified.

For strict merge, capture child/parent views, expand selected/full merge closure
deterministically, bring necessary instances/concepts/definitions/reference
targets, and validate the complete prospective parent result before recording
or publishing. Reject incompatible schema as a whole. Parent overwrite uses
child values/removals even when the parent changed independently; this is not
conflict detection. Append newly merged parent instances in relative child
order, leave child/store properties untouched, and record the materialized
ordinary parent effects after the merge header. Empty merge journals nothing.

Query scans enumerate the captured complete candidate universe, use Core's
Query-owned condition directly and run whole-tree schema validation before
returning results. No Python filtering or AST translation. Capture pending
membership/values but use the permitted starting committed class-schema view.
Build complete owned descriptor closure for actual derived concepts, with
explicit unavailable schema for staged-only concepts. Do not gather unrelated
instance properties. Preserve cursor membership/metadata across edit/commit/
rollback without rebinding the original owning handle.

Acceptance: receiver-local navigation versus parent-origin item histories;
pre-child parent history; masked parent changes; tombstones and no-ops; deep
recorded bases; owned cursors after source cursor destruction; exact expected
listing/dedup/order; strict accepted/refused merges; actual concept metadata,
cold derived schemas, any-entry predicates and pending-query rollback cases.

Requirements: ENG-44/60–69/90–95/100–106/120–122/130–133;
CORE-34–49/100–109/121–122/146; adopted additive history semantics.

### M6 — Memory ownership, capture and replay

Finish retained owner/fresh sessions, runtime DatabaseIdentity, explicit source
and process guard wiring, shared HeapLock names, last-holder cleanup and
independent databases. Default no-capture construction retains no journal
history. Source-only and explicit recording modes share Engine unchanged.
Do not install an unguarded/counting production default or add Files to Memory.
Keep allowed public factory overloads explicit about supplied services.

RecordingJournal owns attempt buffers and committed units. UnitJournals binds
one stable sink per handle; committed capture contains root/child/close events,
normal ontology/model records, exact commit bodies and attempt IDs. Root
creation is unnumbered; its ordinary builtin bootstrap records commit at root
change 1 before any caller receives the ready root.
Reserve capture installation before reporting logical completion. Separate
diagnostic attempt/rollback traces from committed replay input.

Introduce a readable CommittedSource/CaptureBundle contract distinct from the
writer. The bundle carries existing Core record-encoding version, explicit
database identity/copy policy, layout/options and per-unit ordering plus causal
lifecycle/dependency information. Unknown formats refuse before apply. Root UUID
need not equal database UUID; records alone do not infer assembly identity.
Fresh runtime owner identity is distinct even when logical UUIDs are preserved.

Replay starts a fresh unexposed owner, validates complete Core units and
dependency order, creates units through lifecycle apply, applies the captured
bootstrap operations as root change 1, and exposes only the completed result.
It draws no fresh model UUIDs, reruns no live UUID selection and installs no
second baseline from the current manifest. A writable continuation receives
explicit services for later operations. Reject malformed/truncated/impossible
input by named errors; resource failure destroys the partial result and is not
misreported as data corruption.

Acceptance: the current registered Core conformance suite, including
`BootstrapNumberingAndIndependentChildChanges` and the separate 1,000-step oracle; capture of
random multi-unit runs and equality at every retained Version after replay;
reopen/continue and counter continuity; root/base/child identities and lifecycle;
no-op/abort exclusion; correct prior/own marks; source call spies proving no
historical model UUID draws; isolated concurrent sessions and complete owner
destruction. Native fork integrations or permitted controllable token stand-ins
verify inherited-use refusal and child-discard without parent rollback/journal
or lock effects. No file persistence is claimed.

Requirements: MEM-1–16, especially MEM-3/6/7/8/9/10/11/12/14/15/16;
ENG-20/21/33/36/38/39/87/140; CORE-28/70–72/139–146.

### M7 — Fault, oracle, cost and portability qualification

Use an independent semantic oracle, not the Engine's schema/comparison helpers,
for seeded mixed traces. Store reducible command traces as well as seeds. Include
both child modes, schema as ordinary data, failed compounds, same-slot writes,
close, fixed views, merge, history and cursor captures. Read all relevant state
at each retained Version and continue after supported failures.

Sweep logical resource failures through builder/source/record preparation,
generation/structure/table apply, child preparation and prepublication setup.
Verify old published state, transaction completion policy, ID/root consistency
and fresh retry. The scripted journal can test typed outcomes and callback
order as Engine unit tests; it is not an OS durability proof or a requirement
that ordinary Memory emulate Shared recovery.

Count newest-history accesses, one-slot reads, first/repeated write copies,
interning on hits/misses, descriptor construction and capture memory. Prove no
read cache of all properties/database clone is present. Report baseline and
capture-enabled costs separately; optimization is driven by replay of the same
logical input, not unsupported performance promises.

Run Debug and Release with GCI in parallel on every configured distinct target,
including current filesystem profiles when selected, plus suitable sanitizer
profiles. Record source/dependency manifests, actual compiler/architecture,
checks and known scope. A shared-machine cache lock is a scheduling issue,
not a passing result. Re-run only affected checks after new changes, then
establish final working-source evidence. Run no GitHub Actions and inspect none.

Acceptance: all nondeferred Engine/Memory semantic and assembly checks pass,
all Core conformance bodies execute against the real provider, exported
structure/world suites and source/installed consumers work, and remaining
native Shared obligations are described honestly rather than waived or charged
to Memory. No native Shared implementation is needed to complete this milestone.

## Logical journal and failure ownership

The writer contract supplies an opaque absent/prior mark, an attempt identity
chosen before its first record, begin/add/cancel/finish and outcome plus phase/
cause. A readable committed source and per-attempt outcome authority are
separate capabilities; a write-only sink cannot answer recovery questions.
Memory recording may use logical ordinals, not pretend file offsets.

| Situation | Engine/model responsibility | Assembly/provider responsibility |
| --- | --- | --- |
| Ordinary validation/resource rejection | No partial operation; before publication, abandon a failed apply as a whole rather than publishing allocator holes. | Preserve provider errors and release the relevant writer capability safely. |
| No-op or explicit rollback | No publication/local change; cancel the journal attempt. | No committed replay unit; streamed bytes need not physically disappear in a future real journal. |
| Confirmed normal logical completion | Candidate already complete; publish once and retire mutable access. | Supply normal heap publication now; native durability later belongs to Shared/Journal. |
| Known noncommit without commit I/O | Preserve old publication; ordinary fresh attempt may proceed per contract. | Preserve definite refusal evidence. |
| Commit I/O failure, even known noncommit, or unknown commit outcome | Permanently stale the affected session across its units; retain safe complete base-plus-pending reads and refuse new writable work. | Preserve cause/identity, end writable capabilities and provide independent authority for later outcome/recovery. |
| Unrelated read/admission error | Preserve the original read failure; do not infer commit staleness. | Perform provider admission and retain its named error. |
| Outcome lookup | Never retry automatically, reserve a change number or revive old handles. | Scope evidence to opened database instance + handle + attempt. Committed lifecycle may have no numbered change; insufficient evidence is unknown. |

Retained failure reads cannot alias an abandoned candidate region. Keep the
safe published base and logical pending delta owned before commit can fail;
do not allocate a whole retained database copy in the failure handler. Reads
include previously unread schema/references/collections. This is an Engine/Core
logical contract, not a claim that Memory implements file recovery.

Journal-stage append I/O is distinct from commit-I/O/unknown outcome. The
clarified human rule for a proven noncommitted staging failure restores the
transaction-start live view and makes the original failure sticky at transaction
end; the immediate append error is still reported. Earlier immutable captured
views retain their snapshots. JRN-81 stops that native writer, and JRN-34/37
prohibit using it again. The human's settled rule requires a new transaction in
the same open session: the explicit failed marker stays open until one end
acknowledgment, then the next begin internally replaces/repairs the writer under
normal authority before new attempt effects. Scope rollback to the failed unit;
other units remain independent. Implicit/lifecycle failures end at their API
boundary. Normal Memory NoJournal/CaptureJournal provide strong non-I/O admission
and do not require a physical I/O implementation or power-off rebuild.

## Future Shared compatibility design, not a Memory native gate

Engine exposes candidate preparation, visibility and completed-result facts so
Shared can supply catalog/journal/mapped capabilities without changing model
algorithms. Model journal payloads remain opaque to framing; frame CRC/chunks,
two sync barriers, torn tails, trust, file discovery and restart ownership stay
with Journal/Files/Catalog/Mapped/Shared.

The planned Shared head design has two alternating 4 KiB candidate/head slots.
Its owning providers must specify slot identity/sequence, candidate reference,
validation and journal-authority relationship; Engine does not own those file
bytes. Prepare the inactive candidate and all necessary resources before the
durable boundary, then expose one complete head at the publication point.
Restart must not accept an uncommitted candidate merely because its sequence
or checksum is newer. Memory may use the same logical alternating-head adapter
to exercise candidate selection/order, but need not allocate files, model power
loss or implement two disk syncs to finish Memory.

Keep journal durability, model visibility and later seal/protection completion
distinct. A confirmed durable attempt stopped before visibility is replayed by
the later assembly. An unexpected failure after visibility must preserve the
known committed result rather than report ordinary rollback. Seal work uses
the exact original publishing generation and used extent; background failure
cannot undo an acknowledged model change or permit allocation reuse.

GenerationStore now prepares the returned snapshot before visibility and
returns its publication result without a postvisibility `latest()` acquisition.
The provider boundary still requires any other native adapter to preconstruct
its return state or preserve known publication if later admission work fails.
This is a Shared/provider guarantee, not an invitation to classify a visible
commit as an ordinary rollback.

Native Shared acceptance later runs the same Engine/Core/trace suites and adds
typed read-only reopen in another mapping/process, real journal framing and
sync failures, authoritative catch-up/rebuild, replacement, asynchronous seals,
locks and multiprocess readers/writers. Fresh physical file/runtime identities
may be allocated then; the no-fresh-UUID replay rule concerns recorded model
identities. Byte comparisons require identical layout and mark semantics;
Memory logical marks and native file positions are not accidentally identical.

## Completion record and routine implementation choices

The implementation agent records actual headers/APIs, requirement coverage,
test manifests, platform results and limited scope in each member's API and
VALIDATION documents. Keep this plan useful as a milestone checklist, not a
substitute for source/tests or a declaration that unwritten interfaces exist.

Routine choices remain exact private header factoring, typed field names,
capacity/layout constants within provider contracts, cursor implementation
details and source/factory overload spellings. Pin them with focused fixtures
and source/installed consumers. They are not permission to revisit accepted
baseline, ordering, merge, reference or history policies, to add a new baseline
marker, or to postpone ordinary model features behind Shared-native tests.
