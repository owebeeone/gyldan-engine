# gyldan-engine: requirements

Status: 17 November 2026. Requirements, with proposed interfaces. A signature
marked *proposed* is a starting point, not a decision. The accepted
[Engine/Memory decisions](ENGINE_MEMORY_DECISIONS.md) include the superseding
Core bootstrap rule: recorded root change 1, then changing caller change 2.

## Purpose

gyldan-engine is the model made to work: the code that turns the operations
of [gyldan-core](../../gyldan-core/dev-docs/REQUIREMENTS.md) into changes to
a store. It knows what a concept, an instance, a property, a layer and a
change are. It knows nothing of files, processes, locks or languages.

The same engine is the database in process memory and the database shared
between processes. Only the store it is given differs.

## Where it sits

- **Uses:** gyldan-core, gyldan-store, gyldan-generations, gyldan-bplus-tree,
  gyldan-grow-list, gyldan-radix-map, gyldan-object-table,
  [gyldan-query](../../gyldan-query/dev-docs/REQUIREMENTS.md) (for what a condition means and, with
  indexes, how one is searched), gyldan-key-encoding and gyldan-base. Uses
  gyldan-json to validate canonical migration runtime manifests.
- **Used by:** [gyldan-memory](../../gyldan-memory/dev-docs/REQUIREMENTS.md)
  and [gyldan-shared](../../gyldan-shared/dev-docs/REQUIREMENTS.md). See
  [the repository map](../../dev-docs/repo-map.md).
- **Rules for the code:**
  [C++ coding standards](../../dev-docs/CPP_CODING_STANDARDS.md).

## Requirements

In what follows a **key error**, a **value error** and a **state error** are
the three kinds of error of gyldan-core (CORE-53). A **unit** is a handle
that is written independently (ENG-42), and its **layer** is that handle's
own changes. A **view** and its **version** are defined in ENG-131.

### What it may know

- **ENG-1.** Nothing it uses reaches a file. It can be built and fully tested
  in process memory.
- **ENG-2.** It takes its collaborators as one traits parameter: the store,
  the source of UUIDs, and where its journal records go. It names none of
  them concretely. The store and the journal are those of one unit (ENG-42).
- **ENG-3.** It takes no lock. It is told when it is the writer of a handle,
  by whoever holds that handle's lock.
- **ENG-4.** It reads no clock and uses no randomness of its own.
- **ENG-5.** Once told it is the writer, it decides from the newest published
  state, not from what it read before, whether the change is still allowed:
  that the handle is still open, that the root is not already made, that the
  handle is not already closed.
- **ENG-6.** Every number it writes into the store is big-endian, as
  everything gyldan stores is.

### Three parts

- **ENG-10.** **Reading** published states: pure functions over one published
  state of the handle's own unit and one of each parent it reads through
  (ENG-131). A read may consult the read index (ENG-48) and may read the
  change lists of other published states to bring it up to date. What it
  returns is still a function of the one state alone. A process that only
  reads uses this part alone.
- **ENG-11.** **Building** a transaction: the open transaction's own state,
  kept in process memory and visible to no one else; the checks of each write
  against the schema; the record of each call that changes something, made
  when the call is made and given to the journal then (CORE-68); and, at
  commit, the commit's body. A call does not wait for its record to be
  written anywhere. Only the commit waits (ENG-30).
- **ENG-12.** **Applying** a change: taking a published state and the records
  of one change, with its commit body, and producing the next state, by
  copy-on-write in the store.
- **ENG-13.** Everything committed is in the store. Open transactions,
  retained stale read views (ENG-38), and what the engine keeps to save
  itself work are in process memory. So an
  engine started on a store that already holds a database reads the same
  handles, children, closed marks, values and history, and carries on from
  it: each handle's change numbers, the child labels and the creation order
  continue.
- **ENG-14.** What it reads from the store is checked as it is read. Bytes
  that are not a valid value, record or header of the kind expected are
  refused with the named error for damage (`base::Damaged`) and are never
  read as something else. Among them: a value of no known state, type or
  form; a value whose content does not fit its type; a removal that carries
  content; a handle's record of no kind; a header without its mark; and a
  count that disagrees with its list.
- **ENG-15.** The objects of its trees, lists and maps that change by copy
  are reached through gyldan-object-table, so that a change to one object
  copies that object and the table's path to it and nothing that refers to
  it. The engine keeps the table's state, its root and its next id, with the
  roots of its other structures. It makes one table transaction for each
  open transaction of the store beneath, starts it from the state last
  published, and stores the table transaction's state before that
  transaction is published (TABLE-50 to TABLE-52). A change that is
  abandoned stores nothing, so the next starts from the state last
  published. Each unit has a table of its own (TABLE-31). Whether the table
  checks is the table's own parameter, apart from the checking of the store
  beneath (TABLE-6); whoever supplies the engine's store chooses both.

### One path for a commit and a replay

- **ENG-20.** A commit applies the records its transaction made, with the
  commit body it builds. A replay applies the same records with the same
  body. There is no second way to change the store.
- **ENG-21.** Applying the same records to the same starting state gives the
  same bytes in the store. It depends on nothing but the records.
  Replaying a map publication applies recorded incarnations, placements,
  repeat provenance and activation rows. Replay derives high-water from the
  prior receiving root and effective records and does not run a converter.
- **ENG-22.** Building may pass what it already found to applying, as hints
  that save work. Applying checks each hint and is correct without any.
- **ENG-23.** A write that would change nothing is found at commit, after its
  record was given to the journal. The commit's body names the slots whose
  writes were dropped, so a replay drops exactly those and compares nothing
  itself (CORE-61). Within one transaction the last record for a slot is the
  one that counts (CORE-68).
- **ENG-24.** A transaction that changes nothing publishes nothing. It takes
  no change number, and its commit returns the change number its handle's
  layer already had (CORE-11, CORE-78).
- **ENG-25.** An ordinary write is a no-op when the slot's last value in
  the transaction equals, in type and content (CORE-55), the value the handle
  read for that slot when the transaction started, or when the slot has no
  value at both moments. An integer and a float of equal value differ, so
  writing one over the other is a change; writing a value and then the old
  value back is not. A transaction that created an instance has changed
  something, whatever it wrote. Store properties use value equality. A map
  slot also compares effective placement. Net insertion followed by removal
  of an initially absent slot publishes no placement.
- **ENG-26.** A transaction that changes nothing leaves no committed record
  in the journal. What it began there is ended as a rollback.
- **ENG-27.** An open transaction holds only what it changed: for each slot
  it wrote, the last value and its keyed placement metadata or a mark that the value was removed, and
  the instances it created. It holds no copy of anything it only read.
- **ENG-28.** The records the engine makes name an instance and a handle by
  UUID and a property by its name, with the UUID of the instance that owns
  it (CORE-63, CORE-67). An ordinary write identifies its storage property
  by name. No number the engine keeps for its own use, such as the
  number it gives a name or a UUID it holds once (ENG-43) or an instance's
  place in the creation order, is in a record. A handle's label identifies
  nothing in a record. Keyed incarnations, map placement, repeat recipes and
  binding-occurrence proof describe the logical publication and are recorded.

### The order of a commit

- **ENG-30.** A change is made durable after its new state is fully built and
  before that state is visible. The engine owns this order and calls out for
  the two steps it cannot do itself.
- **ENG-31.** If making it durable fails, the state is not published.
- **ENG-32.** If the outcome of making it durable is not known, the engine
  publishes nothing. A commit I/O failure, including one known not to have
  committed, or an unknown commit outcome permanently makes the existing
  storage session and its handles stale (CORE-13, CORE-143). The storage
  built over the engines of a database, which this repository supplies (see
  the interface), refuses further changes in every unit. Recovery uses a
  fresh session; it never makes the stale session writable again (ENG-38).
- **ENG-33.** Each published state of a unit records where the unit's journal
  stood before the state's own change was made durable, as a mark the journal
  gave it: where the journal's durable changes ended, and the identity of the
  last transaction committed there. A state cannot hold the mark of its own
  change, which is made durable only after the state is built (ENG-30). The
  mark, with the identity of ENG-36, lets whoever opens the database tell
  whether the journal holds changes the state lacks, by comparing them with
  what the journal says of its own end, without reading the journal's
  records.
- **ENG-34.** A change that cannot be built, or whose commit is known not to
  be durable, leaves the published state and the handle's version as they
  were, and its transaction is over. If the build failed, the journal was
  given nothing to make durable, and what the transaction began there is
  ended as a rollback. The change number it would have taken, or the label of
  the child it would have made, remains available. A retry starts a new
  transaction with a fresh transaction UUID; it takes that same change
  number only if no intervening numbered change has consumed it. Handle
  change numbers are local, independent of the parent's numbers. After a
  commit I/O failure the retry must use a fresh session (ENG-32, ENG-38).
  An I/O error alone does not prove non-commit; uncertain outcomes require
  the per-handle lookup of CORE-141 before deciding that the number is free.
- **ENG-35.** Making the root handle, making a child and closing a handle are
  each a change of their own: built, made durable and published in the order
  of ENG-30, with a record of their own in the journal (CORE-65). The record
  of a new child is given to its parent's journal, as a change of the
  parent's unit, which keeps the list of its children. None of the three
  takes a change number, and each leaves every handle's version as it was.
- **ENG-36.** Each published state also records an identity for its own
  change in the journal, chosen before anything of the change is written
  there, and the journal holds the change under the same identity. It is the
  UUID gyldan-core gives every recorded change (CORE-74). So whoever
  opens the database can tell the state's own change from any other change
  the journal holds after the mark of ENG-33, also from one journaled under
  the same change number.
- **ENG-37.** The journal tells the engine one of three things about a change
  it was asked to make durable: it is durable; it is known not to be; or the
  outcome is not known. It answers "known not to be" only when no later
  reading of the journal can find the change committed; every other failure
  is "not known". The failure cause is also preserved: a definite refusal
  without a commit I/O failure permits later changes (ENG-31, ENG-34), but
  a commit I/O failure makes the session stale even when non-commit is
  certain. An unknown outcome also makes it stale (ENG-32).
- **ENG-38.** On the failure transition of ENG-32, existing handles and
  concept instances in the C++ API retain their readable state with the
  same semantics as Python objects (CORE-143). The engine retains each
  captured base view and pending logical changes as a read-only view; it
  neither discards the edits nor claims they were published or durable.
  Reads include properties, collections, references and schema that were
  not read before the failure. Retention is not limited to cached values.
  No new public handle opening, in-place reopen, transaction start or
  mutation is permitted through the stale session; each refuses with the
  named failed-state error. The proposed reason is `stale_after_io_failure`.
  Fresh-session recovery, rebuild and later allocation reuse must not
  invalidate or silently rebind these retained reads. Retained state must
  not depend on candidate persistent allocations that cleanup can reuse.
  The assembly releases writer and writable-open capabilities once failure
  cleanup permits, retaining only ownership needed by these reads; the
  engine takes no locks itself. Existing explicit-close, destruction and
  fork rules still apply. Ordinary validation/build rejection or a read
  I/O error does not by itself invoke this commit-failure transition.
- **ENG-39.** While the assembly rebuilds a handle's current working state,
  the engine facade exposes neither its candidate roots nor intermediate
  replay states as current. A current read or transaction start is available
  only after the rebuild has completed, its final handle-local change number
  is known and the completed state is published. The assembly owns the
  rebuild barrier and its waiting or named-refusal behavior; the engine adds
  no filesystem or lock dependency. Previously retained immutable views,
  including the stale views of ENG-38, remain readable and are not presented
  as the handle's current rebuilding state.

### How the model is kept

- **ENG-40.** A property of an instance, with its key, is one **slot**. In
  each layer a slot has a history of its own: an ordered index from that
  layer's change numbers to the value written at that change, or to a mark
  that the value was removed (ENG-47). A read at a version takes, in the
  layer it is looking in, the newest entry at or before the version's number
  for that layer (ENG-131). Nothing in a history is overwritten or taken
  away: every committed value of every slot is kept for good.
  A live keyed slot includes its raw incarnation and any authored position
  and recipe. A value update retaining the incarnation preserves that pair,
  including under a list binding. If a map write adopts a late list entry whose
  effective position is its raw incarnation, it carries that same position
  and absent recipe. Tombstones and unkeyed slots carry no placement. Versioned
  activation rows resolve positions without writing slots in another handle.
  Published slot effects reserve their ranks before any activation scope
  allocates, including effects that are shadowed in that scope. The publisher
  keeps a per-collection high-water rank in the same versioned model root.
  An order-only update of an inherited keyed schema link continues its
  preceding binding coordinate even when the update makes its raw value
  local. The predecessor's position remains applicable only while its full
  binding and raw incarnation agree with the current capture.
  When lower schema changes would replace or lose an effective position in
  a continuing map, the publisher records the exact position and recipe of
  each surviving incarnation in that scope. The replacement header covers
  the complete winning population. The commit fits the recovery decoder's
  limits before it becomes durable. A selected view uses a header's rows
  only if it covers the header's capture. Bounded lookup of earlier
  evidence still requires the same binding and winning incarnation.
  Replay compares incoming rank claims with the exact preceding view's live
  keys and positions before applying the publication. It resolves each
  affected map winner against the prospective publication using the recorded
  activations. A missing required owner-scope activation or an affected key
  without an applicable position refuses replay before installation.
- **ENG-41.** Slots are found through an ordered table keyed by instance,
  property and key, so that every entry of one keyed property, and every
  property of one instance, are neighbours.
- **ENG-42.** Each handle that is written independently is a tier of its own
  (GEN-70), with one engine, its own structures and its own transactions. No
  structure is shared between tiers. A child reads what it has not written
  from its parent's unit: the read takes a published state of the parent's
  tier and reads it at the change number the view's version holds for the
  parent (ENG-131). What a child's tier keeps about its parents is plain
  data and never a pointer into them (GEN-73), and the engine writes nothing
  in a parent's tier on a child's account.
- **ENG-43.** Names and UUIDs that recur are held once and referred to by
  number.
- **ENG-44.** The order in which instances were created is kept, for each
  handle and each concept (ENG-112). A listing of a concept's instances
  yields the concept's own instances and then those of each concept that
  inherits from it, concept by concept, in the order a listing of concepts
  yields those concepts. Within one concept it yields the handle's committed
  local creations first, then each ancestor's, nearest ancestor first, in
  each layer's creation order. Each UUID appears once under nearest-layer
  deduplication; modifying an inherited instance does not create a new place.
  Pending creations follow all committed instances in their call order
  (CORE-121). Resolved decision 3 records this layer-local presentation rule.
- **ENG-45.** A child is one of two kinds, and they differ in what a view of
  the child takes for its parents (ENG-131, CORE-135). A view of an overlay
  takes for its parents the version a view of its parent would take at that
  moment: so an overlay reads its parent as the parent is now, or, inside a
  transaction, as the parent was when the transaction started (ENG-76). A view
  of a copy-on-write child takes for its parents the version its parent had
  when the child was made, which is kept with the child: so it reads its
  parent as it was then. A copy-on-write child takes a value into itself when
  it first changes it.
- **ENG-46.** Store properties are kept for each handle in a table of their
  own, apart from instances (CORE-110 to CORE-113): they are properties of
  no instance. Each has a history like a slot's (ENG-40), so a handle fixed
  at a change reads them as they were then, and a read through the handle
  that holds an open transaction sees that transaction's writes to them.
  They are not read through from a parent, so a new child has none, and a
  merge does not copy them. A write to one is recorded by the record kind
  gyldan-core gives store properties (CORE-60), in the transaction that made
  it.
- **ENG-47.** A removal is an entry of its own in the slot's history
  (CORE-59). From its change on, a read finds no value there, in that handle
  and in every handle that reads through it; a read fixed at an earlier
  change still finds the old value. A child's removal hides its parent's
  value from the child and leaves the parent as it was. Removing a slot that
  has no value, as the handle sees it, is refused with a key error.
- **ENG-48.** A read resolves one slot. It reads that slot's history, in the
  handle's layer and then in each parent's until it finds an entry (CORE-134),
  and touches the history of no other property. The engine assembles no record
  of an instance's properties. The engine may keep a read index: what reads
  of published state found, held privately by the process so that a later
  read need not ask the store again. The index is filled only from published
  storage at a published change, never from a transaction's pending writes, a
  staged schema or any other unpublished state. A read answered from it
  returns what the same read of the store would return. The index is
  disposable: nothing of it is stored, and the engine reads correctly with it
  empty or turned off. Making objects from values that were read belongs to
  the layer above.

### Change numbers and versions

- **ENG-130.** Each handle that is written numbers its own changes,
  independently of every other handle: change 7 of a child and change 7 of
  its parent are unrelated. Nothing is counted across units, so writers in
  different units share no counter (CORE-130). A change is named by its
  handle's UUID and its number in that handle's layer (CORE-138).
  Root creation is unnumbered; its ordinary bootstrap is change 1 (ENG-80),
  and the first changing root caller transaction takes 2. A new child has
  local number 0, inherits the built-ins, runs no own bootstrap, and takes 1
  for its first changing transaction. No-op commits consume no number.
- **ENG-131.** A **view** takes, when it starts, the change number of every
  layer it reads: one for its handle and one for each parent up to the root.
  That set of numbers is the view's **version**, as gyldan-core defines it
  (CORE-131). A transaction, a listing or a query, and a fixed handle are
  each a view. A view reads every layer at the number its version holds for
  it, whatever is committed in any layer afterwards.
- **ENG-132.** Every change records its base: the change number of every
  layer in its parent chain that its transaction read. The base holds the
  whole chain and not only the nearest parent, since in an overlay of an
  overlay the state of the root that the child read can be newer than the
  one its parent's last change was made over. A change of the root has an
  empty base (CORE-132). The base is kept in the store with the change, and
  is written in the change's records as pairs of handle UUID and change
  number, the form gyldan-core gives every version in a record (CORE-64,
  CORE-137).
- **ENG-133.** A handle fixed at a change of its own layer reads each parent
  at the number that change's base holds for it (ENG-132, CORE-133). So it
  reads what its layer showed at that change, and not what its parents have
  become. A child fixed at the number it had before its first change reads
  its parents at the version it was made at, which is kept with the child.

### Checks

- **ENG-50.** A write is checked against the schema as the handle sees it: the
  property is defined for the instance's concept or one it extends; the value
  agrees with the property's type; a reference names an instance the handle
  can see (ENG-55).
- **ENG-51.** Migration preparation compares the detached target definition
  with the captured committed definition of the same concept. Assessment pins
  the publishing view, effective overlays and relevant copy-on-write states.
  It inspects inherited and local instances, validates required slots and
  defaults, and checks whether prospective parent writes could reach a
  conflicting overlay binding. An optional or valid defaulted addition can
  pass without a converter. A missing required value blocks unless the trial
  supplies it. Assessment reports untouched values that fail a tightened
  validator and honors the proposal's retention policy.
- **ENG-51a.** Preparation and assessment open no writer and change no model
  slots, versions or journal. A supplied runner tests the script against a
  captured immutable source and detached target, with compatible raw slots
  copied by exact binding. Assigned values, references, complete key sets and
  obsolete slots at reused names are checked under the prospective definition.
  Report callbacks run without the metadata mutex. Cancelling the report
  returns an incomplete assessment and counts the final delivered row.
  Public Engine mutations refuse while the runner or report is executing.
- **ENG-52.** *Later.* A record that lacks a migration its reading schema
  lists is given to an evaluator supplied by the caller, and read as the
  evaluator returns it.
- **ENG-53.** The schema a write is checked against includes every concept,
  definition and parent the same transaction has already written. So a
  concept, its properties and the values of its first instances can be
  written in one transaction.
- **ENG-54.** A property's definition is looked for in the instance's concept
  and then in its ancestors, in the order of ENG-103. A property declared
  `unknown` accepts a value of any type. A write to a property with no
  definition, or whose definition declares no type, is refused with a value
  error, and so is any call given an empty property name.
- **ENG-55.** A reference that is written names an instance the handle can
  see (ENG-86); otherwise the write is refused with a value error. A null
  reference names no instance and is accepted. Where the definition names a
  `target_concept`, a reference to an instance of that concept, or of any
  concept that extends it transitively, is accepted on account of its concept
  (CORE-89). Engine refuses a reference to an unrelated concept with a value
  error, using the transaction's visible schema and pending schema edits.
  Resolved decision 4 records this enforcement rule.
- **ENG-56.** The engine applies neither `default` nor `required` (CORE-8).
  A read returns only what is stored, never a definition's default, and no
  ordinary write or commit is refused because a required property has no
  value. Migration assessment validates their effective meaning (ENG-51).
- **ENG-57.** Engine evaluates a property's value-only `validator` rule
  when assigning a value. Installing or changing a rule checks the tree,
  the declared type and the current default. Assigning a default checks the
  installed rule. Changes to types, reference targets, validators or
  inherited property bindings also check effective writes in the pending
  commit against its final schema, including when the schema change is
  reverted before commit. Untouched existing values are preserved
  and no retrospective scan is required. Merge and journal replay apply the
  same checks to their effective writes. Invalid rules, unsupported field
  references and rejected values have the named reasons
  `invalid_validator`, `unsupported_validator`
  and `validator_failed`. Cross-field rules are refused until their
  transaction and activation semantics are implemented.

### Queries

- **ENG-60.** A listing of a concept's instances yields each once. It
  considers every instance whose own concept is that concept or inherits
  from it (CORE-40); an instance has exactly one concept of its own. An
  instance that a child and its parent both hold after a merge is one
  instance and is yielded once.
- **ENG-61.** Moved to
  [gyldan-query](../../gyldan-query/dev-docs/REQUIREMENTS.md) as QRY-15:
  a query's answer is exactly the instances the condition holds for.
- **ENG-62.** *Later.* An index on a property of a concept is a derived
  structure that applying keeps up to date. How a query searches it, and
  that the query then visits the matching instances rather than every
  instance, is [gyldan-query](../../gyldan-query/dev-docs/REQUIREMENTS.md)'s (QRY-20 to QRY-25).
- **ENG-63.** *Later.* An index can be dropped and built again from the state
  it indexes. It is never the only record of anything, and nothing of it is in
  a record.
- **ENG-64.** Moved to
  [gyldan-query](../../gyldan-query/dev-docs/REQUIREMENTS.md) as QRY-10:
  numbers compare by value.
- **ENG-65.** A query is checked before it reads any instance (CORE-47). It is
  refused with a value error for: a concept that is not a concept; a leaf on
  a property the concept does not define, itself or by inheritance; a test
  value or a bound that is not of the property's type, unless the property is
  declared `unknown`; a range on a property that holds references; a bound
  that has no order (a null, a reference or NaN); and an empty property name.
- **ENG-66.** Moved to
  [gyldan-query](../../gyldan-query/dev-docs/REQUIREMENTS.md) as QRY-11 and QRY-14:
  no value, negation, and tests on any entry.
- **ENG-67.** The instances a listing or a query yields are those that matched
  in one state, when it was started (CORE-48). Explicit order uses keys
  from that same capture and the provider prepares the complete ordered
  result before yielding its first row (CORE-122, CORE-146).
- **ENG-68.** Moved to
  [gyldan-query](../../gyldan-query/dev-docs/REQUIREMENTS.md) as QRY-13:
  ranges.
- **ENG-69.** The C++ listing/query API supplies results from which the
  object layer can construct instances of their actual concepts directly
  (CORE-122). Each result supplies its instance UUID, actual concept identity,
  captured query view and all class/schema metadata required for construction,
  without follow-up identification or schema reads for each result. This
  includes derived actual concepts, inherited definitions and the finite
  schema relationships needed to build their classes. Metadata is complete
  before the result is exposed; recursive type relationships are represented
  by identities, not recursive loading of referenced instance properties.
  The query owns and may deduplicate these descriptors across its results.
  Result membership and metadata remain bound to the query's captured state,
  including pending values and creations when it starts in a transaction.
  Class-construction metadata separately identifies its permitted schema
  view and stamp: inside a transaction that is the starting committed schema,
  not schema edits staged afterwards. A concept unavailable in that schema
  is reported explicitly, so the object's required refusal can occur without
  another lookup. It is neither silently filtered out nor materialized from
  the wrong schema.
  Engine evaluates the query; Python performs no result filtering or query
  evaluation. Result metadata does not rebind an existing object to a new
  handle or change its normal subsequent-read behavior. Supplying these
  results neither gathers every property of each instance (CORE-19) nor
  creates a second persistent schema database (ENG-106). Exact row, graph,
  descriptor-reference and view-accessor types remain core-owned proposals.

### Cost

- **ENG-70.** The cost of reading a value's newest state does not grow with
  the number of changes the database has had, or with the length of that
  value's history.
- **ENG-71.** The cost of a write does not grow with the number of writes
  already made in the same transaction.
- **ENG-72.** A commit does not look up again what its writes already found.
- **ENG-73.** The writer holds its handle's lock for the whole of a
  transaction, so nothing in that handle's own unit can have changed since
  the transaction started. A parent may commit meanwhile; ENG-76 says what
  the transaction then reads. The engine keeps what it needs of the schema
  and of the layers privately, reads it at most once per transaction, and
  adds to it what the transaction itself writes (ENG-53). What it keeps of
  published state may stay in the read index (ENG-48) across transactions
  and serve other readers in the process. What a transaction itself writes
  is kept for that transaction only and never enters the index.
- **ENG-74.** A read of a value that is not there, of an instance the handle
  can see, raises nothing. For an instance the handle cannot see, the same
  read is refused with a key error (CORE-9, ENG-86).

### Transactions

- **ENG-75.** One transaction is open at a time on a handle (CORE-14). Several
  handles of one database can each have a transaction open at once, and each
  is committed or rolled back on its own.
- **ENG-76.** Every read in an open transaction that is not of the
  transaction's own writes is as of the transaction's start (CORE-15): of the
  handle's own unit, and of every parent it reads through, the state that
  was published then. That is the transaction's version (ENG-131), which it
  keeps for its whole life. This holds for an overlay too: when its parent
  commits while the overlay's transaction is open, the overlay reads that
  commit only after its own transaction has ended.
- **ENG-77.** A read through the handle that holds an open transaction returns
  that transaction's own writes, removals and creations, in every kind of
  read: values, keys, instances, store properties, listings and queries. No
  child handle, no handle fixed at a change and no other holder of the
  database sees any of them before the commit.
- **ENG-78.** Each of these is refused with a state error (CORE-16, CORE-32):
  a write, a creation, a commit or a rollback on a handle with no
  transaction open; starting a transaction on a handle that has one open, is
  closed or is fixed; and any change through a fixed handle.
- **ENG-79.** A write that is refused leaves the open transaction exactly as
  it was before the call.

### Handles

- **ENG-80.** Making the root handle of an empty database creates the built-in
  concepts `concept` and `property` and their property definitions, as
  gyldan-core lists them and under the UUIDs it fixes (CORE-92, CORE-93).
  They stand first in the creation order, and a new root handle reads them
  at the version it starts with. Their creation is given to the root's
  journal as a transaction on the root, by ordinary records, straight after
  the record that makes the root (CORE-77), so that a journal does not
  depend on what the code reading it would make. This ordinary bootstrap is
  root change 1; root creation itself is an unnumbered lifecycle operation.
  Built-in map slots receive incarnations, placements and counters in the
  deterministic bootstrap property sequence. Bootstrap keeps its history omission.
  The first root request returns only after bootstrap completes, with ready
  local change 1. A no-op commit leaves that number at 1, and the first
  changing caller commit takes 2. Children inherit the built-ins through
  their captured ancestry without a separate bootstrap; their initial local
  number is 0 and their first changing commit is 1. An engine that
  applies records, or is started on a store that already holds a database,
  creates no built-in of its own accord: a built-in that gyldan gains later
  reaches an older database only by an ordinary transaction. No additional
  baseline compatibility/version marker is introduced; ordinary UUID and
  record/schema validation failures remain failures.
- **ENG-81.** The first request for the root handle makes it and fixes its
  name (CORE-24). A later request under that name gives the same handle; one
  under any other name is refused with a key error, also after the database
  is opened again.
- **ENG-82.** A child handle's label (CORE-29) is its parent's label, a dot,
  and the child's place among the parent's children, counted from one:
  `main.1`, `main.1.2`. A handle lists its children in the order they were
  made (CORE-21), and that order and those labels are the same after the
  database is opened again. The parent publishes the child-adoption entry,
  ordered child list and next-child ordinal atomically in its own root as
  one unnumbered lifecycle operation. Uncommitted factory resources and
  Catalog inventory do not make a child exist or expose an orphan child.
- **ENG-83.** Fixing a handle at a change its own layer does not have is
  refused with a key error, and so is fixing it at a version that does not
  name exactly the handle and each handle from it to the root, or that names
  for a layer a change that layer does not have (CORE-31). A handle fixed at
  a change reports as its version that change's number for its own layer
  and, for each parent, the number it reads that parent at (ENG-133). A
  handle fixed as it reads now (CORE-5) has the version a new view of it
  would take (ENG-45).
- **ENG-84.** Closing a handle is refused with a state error while it has a
  transaction open, and changes and publishes nothing when the handle is
  already closed (CORE-27). A closed mark is kept for good, also when the
  database is opened again: a closed handle starts no transaction, makes no
  child, is not merged into its parent and takes no merge from a child.
  Reads through it stay valid.
- **ENG-85.** Making a child is refused with a state error when the parent is
  closed or fixed. A parent with an open transaction is refused with
  `core::StateError(core::StateFault::transaction_open)`, before any UUID draw,
  journal attempt, factory invocation or storage change. A refused creation
  leaves the parent's child list and next committed child ordinal unchanged.
- **ENG-86.** A handle sees an instance only if the handle's own unit created
  it, or a parent created it by the state the handle reads that parent at
  (ENG-45, ENG-76), or the handle's open transaction created it (CORE-26). A
  handle fixed at a change sees, in each layer, only the instances created
  at or before the number its version holds for that layer (CORE-33). Every
  call that names an instance the handle cannot see is refused with a key
  error, so a copy-on-write child does not know an instance its parent
  created after the child was made. The one exception is a value that refers
  to such an instance: writing it is refused with a value error (ENG-55,
  ENG-101).
- **ENG-87.** A handle's UUID (CORE-25) is given to the engine by whoever
  makes the handle: the calls that make the root handle and a child handle
  take it. The engine draws no handle's UUID from its source of UUIDs. The
  UUID is kept in the store. A replay takes it from the record that made the
  handle. The logical database UUID identifies the database, independently
  of its directory; each handle has its own handle UUID. The root handle's
  UUID is permitted to equal the database UUID. This equality does not
  identify two copied directories as one runtime instance (CORE-28).
- **ENG-88.** A handle's direct parents are represented as a list in runtime
  state, stored handle metadata and core lifecycle records. A root has an
  empty list; a child created by the first-build single-parent API has
  exactly one entry, its direct parent's handle UUID. The list is distinct
  from a captured `Version`, which names the full ancestry and its change
  numbers, and from the multiple inheritance of concepts (ENG-100).
  Every direct parent belongs to the same logical database. Self-parenting
  and indirect ancestry cycles are refused before publication, and the
  same validation applies when loading stored metadata or applying replay.
  A list with several direct parents is outside the first build and is
  refused with a named unsupported-feature reason; it is never silently
  reduced to one parent. Multiple-parent handle inheritance, including its
  read, query and merge precedence, remains deferred. Existing single-parent
  operations and full-ancestor view capture retain their current semantics.

### Merge

- **ENG-90.** A merge reads the child and the parent, each in one published
  state, and writes selected effects to the parent as one change (CORE-22).
  It compares value, presence and effective map placement and carries a
  removal where the selected child slot is absent
  (CORE-100 to CORE-103). A merge of everything selects every slot the
  child's own unit holds and every instance it created; otherwise the
  selection is the slots named. The change takes the next change number of
  the parent's layer, and its writes are entries in the parent's histories
  at that number. No change number of the child's appears in the parent
  (CORE-136).
- **ENG-91.** A merge creates in the parent every instance it needs that the
  parent cannot see (CORE-104, CORE-105): the instance of each slot it copies
  and, in a merge of everything, each instance the child created. For each
  instance it creates it brings that instance's concept, and for each
  reference it copies it brings the instance referred to. Each of these, if
  the parent cannot see it, is created there with every slot the child's own
  unit holds for it, so that the parent can read what it received. An
  instance created so has in the parent the UUID it has in the child, and is
  one instance.
- **ENG-92.** A merge leaves the child unchanged.
- **ENG-93.** A merge is refused with a state error for a root handle, a
  closed or fixed child, a closed parent, or a transaction open on either
  handle (CORE-107). It is refused with a key error for a named slot of an
  instance the child cannot see, and with a value error for an empty
  property name.
- **ENG-94.** A merge that would change nothing takes no change number,
  publishes nothing, gives the journal nothing and returns the change number
  the parent's layer already had. A second merge of everything, with nothing
  changed between, is such a merge.
  A transformed merge compares authorized effects against the detached logical
  receiver before attaching its private conversion. A published merge folds
  local and imported placement intents into one sequence per collection and
  reuses its longest compatible prefix. Fresh placements follow in sequence.
- **ENG-95.** A merge is given to the parent's journal as a change of its own
  (CORE-66). Its first record is the merge record, which names the child,
  the parent and the version of the child the values were read at; it has no
  record that begins a transaction. The instances it created, in creation
  order, and each write and removal follow as ordinary records of the
  parent's layer. A replay applies these and does not work the merge out
  again (ENG-20). The record that creates an instance belongs to one layer,
  so one UUID can have such a record in each layer that holds the instance,
  and applying accepts that.
  Replay applies finalized placements and activation-owned repeat identities
  as recorded and uses the recorded source and publication dependencies.

### Concepts and inheritance

- **ENG-100.** A concept may extend several concepts (CORE-80). Each parent is
  one entry of the concept's keyed property `extends`: its key is the
  parent's UUID as text and its value a reference to the parent (CORE-81).
- **ENG-101.** A write to `extends` is refused with a value error if its value
  is not a reference to a concept the handle can see, if its key is not that
  concept's UUID, if it would make a concept inherit from itself, directly or
  round a cycle, or if it would give the concept, or any concept that
  inherits from it, two different definitions under one name (CORE-81 to
  CORE-83).
- **ENG-102.** A write to an entry of a concept's `properties` is refused with
  a value error if it would give that concept, or any concept that inherits
  from it, two different definitions under one name (CORE-83, CORE-85). The
  same definition reached by two paths is one definition.
- **ENG-103.** A concept's ancestors are met in one order: the concept first,
  then its parents in the order of their keys, depth first, each ancestor
  once. Its definitions, own and inherited, are listed in that order, each
  name once, and the definition a write or a query uses for a name is the
  first met.
- **ENG-104.** A concept's name is not empty and is not the name of another
  concept the handle can see; a write that would break this is refused with
  a value error (CORE-86). Finding a concept by name gives the first match in
  the order a listing of concepts yields them (ENG-44).
  Concept and property definition names, and the keys that attach property
  definitions under a name, satisfy the shared built-in identifier rule.
  The built-in name rule and the schema bindings for its name and validator
  slots stay in place.
- **ENG-105.** A write to a property of a property definition is refused with
  a value error (CORE-87) if it has a key, since each is single valued; if it
  gives an empty name; if it gives a type that is not the name of a property
  type; or if it would leave the definition's default with a type other than
  its declared type, whichever of the two is written second. A default is
  refused while no type is declared.
- **ENG-106.** The schema is data. A concept, a property definition and the
  concepts a concept extends are instances and values in the same store as
  everything else: made and changed by the same calls, in a transaction like
  any other, with a change number, a history, the same visibility through
  handles, and the same records. The engine has no call, no structure and no
  record that is for the schema alone.

### Instances, values and keys

- **ENG-110.** Creating an instance is refused with a value error if the
  concept named is not a concept, with a key error if the handle cannot see
  it (CORE-95), and with a value error if the new instance is itself a
  concept and is given no name. A name that is not empty is stored as the
  instance's `name`, and each initial value given with the call is stored,
  by writes checked as any other (CORE-90, CORE-91). A creation that fails
  leaves nothing in the transaction: no instance and no write.
- **ENG-111.** A new instance is never given a UUID that already names
  another instance of the database, in any unit. The engine's own part is
  this: it takes the next UUID from its source until it has one that names
  no instance its unit holds or its handle can see, committed or being
  created in the open transaction. So a counting source that starts again
  after a database is opened again or replayed repeats none of those. How a
  UUID is kept apart from one that only a unit this engine does not read
  holds, a child's or a sibling's, is open decision 1.
- **ENG-112.** An instance takes its place in its handle's creation order
  when it is created, not when its transaction commits. A place is never
  given twice, so a creation that is rolled back uses its place up. The
  instances a merge creates in the parent keep among themselves the order
  in which they were created (CORE-109). They append at the parent's next
  local places, preserving that relative child order; existing parent
  instances keep their places. No cross-handle creation counter is required.
- **ENG-113.** Listing the keys of a property gives every key that holds a
  value as the handle sees it, its parents and its open transaction
  included, each once, in the order of keys (CORE-54), across their kinds. A
  removed entry and the single value are not among them, and the keys of one
  property never run into those of the next.
- **ENG-114.** A value read back is the value written, with its type: text of
  any bytes and any length, empty text and zero bytes included; every 64-bit
  integer; every float bit for bit, with negative zero, the infinities, NaN
  and the smallest denormal; an integer of any size; a boolean; a null; a
  reference; and a null reference, which keeps its reference type and is
  not a null. This holds through a commit and through every published state
  held since for every value successfully stored. These logical value forms
  impose no additional fixed length or numeric precision cap; physical
  storage acceptance is bounded by ENG-116.
- **ENG-115.** Reading a value together with its definition (CORE-7) reads
  both in one state. The definition is found through inherited definitions
  (ENG-103) and is returned with its UUID, its `required` and its `default`;
  nothing is returned for these when the concept defines no such property.
  The call is refused with a value error if the instance's concept is not a
  concept.
- **ENG-116.** A value too large for the store to hold is refused with a
  value error that names the limit, and no part of its transaction is
  published. In the first build each tier uses one configured fixed segment
  capacity. Its storage limit is derived from gyldan-generations' advertised
  uniform allocation payload maximum (GEN-37), accounting also for the
  engine's stored-value representation. That provider maximum already
  accounts for segment headers, allocation metadata and every supported
  alignment; engine neither assumes the whole segment is available nor
  selects an additional numeric or fractional cap. Check the required size
  and arithmetic overflow before requesting an allocation. An allocation
  above the provider maximum is refused as `too_large` before it changes
  marks, used extents, roots or segment state, or creates a segment.
  Automatic larger segments for oversized values are deferred. Transactions
  may still span many same-capacity segments through individually fitting
  allocations. See [Deferred storage features](../../dev-docs/DEFERRED_STORAGE_FEATURES.md).
- **ENG-117.** A key is nothing, a position, an integer of any size, text, a
  boolean or a float (CORE-50). Keys of different kinds are different slots:
  the integer 1, the float 1.0, true and the text `1` under one property are
  four entries. A position and an integer are one kind, and an integer key
  has one form in the store whatever its size and however it was made
  (CORE-51, CORE-56), so 5 is one slot. Integer keys order by value across
  all sizes.
- **ENG-118.** A list is a property keyed by position (CORE-57). The engine
  stores no length for it and has no call that shortens it: a list is
  shortened by one removal for each dropped position, and each removal is an
  entry in that position's history (ENG-47). A history follows the position,
  not the item, so putting an item into the middle of a list is a write to
  each position from there on.

### History

- **ENG-120.** For each handle the engine keeps, for each instance, the
  changes that touched it: the change that created it in that handle, and
  every change that wrote or removed a slot of it.
- **ENG-121.** The history calls answer from committed changes only. They
  count neither a write still in a transaction nor a write dropped as
  unchanged (ENG-23). Asking for the last change that touched an instance is
  refused with a key error for an instance with no committed change
  (CORE-35), and the change before a given one is strictly before it. Where
  the changes lie in more than one layer, which is the last and which comes
  before another follow the order of ENG-122 (CORE-37).
- **ENG-122.** The changes that touched any of a set of slots are given each
  once (CORE-36): the handle's own, and those of each parent as far as the
  view reads that parent (ENG-131). The changes of one layer are given oldest
  first. A change of a parent is a change of the parent's layer and is named
  so (ENG-130). Item history follows the effective states visible through the
  nominated handle, placing ancestor effects through recorded transaction
  bases, including intervening transactions that did not touch the item.
  A captured cursor keeps its original view; an overlay can include later
  visible parent effects, while copy-on-write stays at its birth ancestry.
  Parent effects hidden by an override are omitted. Each entry retains the
  source handle/change and an owned read-only mixed item state, including
  absence for removals; a source change before the child existed does not
  fabricate a historical child handle. This is visibility-relative history,
  not an invented wall-clock order of independent commits. Transaction
  previous/next navigation remains local to the explicitly nominated handle.
  The change that made the built-in concepts (ENG-80) is not among selected
  property histories, and a slot never held adds none.

### Tests another repository runs

- **ENG-140.** The random run of all the structures the engine uses,
  together in one store, is supplied in a form another repository can run on
  a store of its own. It is a typed test over worlds (TEST-2). A world names
  a store that offers copied objects, and how a transaction on it is opened,
  published, abandoned and held. With it this repository passes on the model
  test of each structure (BPT-60, GROW-70, RADIX-50, TABLE-70), so that a
  repository that uses the engine runs them all on a store of its own, as
  gyldan-shared does on the store over segment files.

## Interface (proposed)

Namespace `gyldan::engine`.

```cpp
template<class Traits>
concept EngineTraits = requires {
    typename Traits::store;          // one unit's store (ENG-42); meets store::CopyingStore
    typename Traits::uuid_source;    // meets base::UuidSource
    typename Traits::journal;        // the same unit's journal; meets ChangeJournal, below
};

// Where a change's records go, and the moment it becomes durable (ENG-30).
class JournalMark;                   // where a journal's durable changes end, and the identity of the last
                                     // transaction committed there (ENG-33); opaque to the engine
class RecordIdentity;                // names one change in a journal: the UUID of CORE-74 (ENG-36)
enum class Durability { durable, not_durable, unknown };                    // ENG-37
// The journal adapter also preserves the failure cause. A commit I/O error
// makes the session stale even when its result is not_durable (ENG-32, ENG-38).
// Exact result/error spelling is proposed; the enum alone is not sufficient.

// What a journal is given for one change: its records in the order they were
// made, and its commit body (ENG-11, ENG-20).
struct ChangeRecords {
    std::vector<core::RecordBytes> records;
    core::RecordBytes commit_body;
};

// The journal of one unit.
template<class Journal>
concept ChangeJournal = requires(Journal& journal, const Journal& observed, const core::RecordBytes& record,
                                 const core::RecordBytes& commit_body, const ChangeRecords& change,
                                 const RecordIdentity& identity) {
    { observed.mark() } -> std::same_as<JournalMark>;                       // ENG-33: as it stands before the change's own end
    { journal.new_identity() } -> std::same_as<RecordIdentity>;             // ENG-36: chosen before anything of the change is written
    journal.begin(identity, record);                                        // a transaction's first record
    journal.add(identity, record);                                          // one record, when its call is made (ENG-11)
    journal.rollback(identity);                                             // also ends a transaction that changed nothing (ENG-26)
    // A commit: ends what begin and add wrote.
    { journal.make_durable(identity, commit_body) } -> std::same_as<Durability>;
    // A change with no transaction (ENG-35) and a merge (ENG-95): its records, then its end.
    { journal.make_durable(identity, change) } -> std::same_as<Durability>;
};
struct NoJournal;                    // meets ChangeJournal; writes nothing

// The engine of one unit (ENG-42).
template<EngineTraits Traits>
class Engine {
public:
    using store       = typename Traits::store;
    using transaction = typename store::transaction;
    using published   = typename store::published;

    // What a read goes through (ENG-131): for the handle's own layer and for each
    // layer above it up to the root, a published state of that unit and the change
    // number the view reads it at. The storage above makes one from the units it holds.
    class View;

    // Reading (ENG-10): every call takes the view it reads through.
    // What is read is checked; bytes that are not what they should be throw base::Damaged (ENG-14).
    static core::Version version(const View&);                                          // ENG-131
    static std::optional<core::Value> try_get(const View&, const core::Uuid& instance,
                                              std::string_view property, const core::Key&);
    static core::PropertyReading reading(const View&, const core::Uuid& instance,
                                         std::string_view property);                    // ENG-115
    // Cursor results include actual-concept and class-schema metadata with
    // distinct query and class-schema views (ENG-69, CORE-122), not UUIDs alone.
    static core::InstanceCursor find(const View&, const core::Uuid& of_concept, const core::Condition&);
    // ... one for each read of core::Handle

    // Building (ENG-11)
    class OpenTransaction;           // the writes so far (ENG-27); private to the writer
    OpenTransaction begin(const View&);                  // the view it keeps for its whole life (ENG-76)
    void set(OpenTransaction&, const core::Uuid& instance, std::string_view property,
             const core::Key&, const core::Value&);      // checks, then gives the journal the record
    // ... one for each write of core::Handle
    // The same reads through an open transaction: its own writes first, then the
    // view it started on (ENG-76, ENG-77).
    std::optional<core::Value> try_get(const OpenTransaction&, const core::Uuid& instance,
                                       std::string_view property, const core::Key&) const;
    // ... one for each read of core::Handle
    Built build(OpenTransaction&&);  // the commit body (ENG-23), and hints for applying (ENG-22)

    // Applying (ENG-12, ENG-20)
    static Applied apply(transaction&, const ChangeRecords&, const Hints* hints = nullptr);

    // A commit, in the order of ENG-30. `publish` is supplied by the database above.
    template<class Publish>
    Committed commit(OpenTransaction&&, Publish&& publish);

    // Handles (ENG-80 to ENG-88). Each is a change of this engine's unit that takes
    // no change number (ENG-35), published as a commit is. The caller gives the
    // UUID of the handle to be made (ENG-87).
    template<class Publish>
    core::Uuid root(const core::Uuid& handle, std::string_view name,
                    Publish&& publish);     // this unit is the root's; makes it, under `handle` and with the built-ins, the first time
    template<class Publish>
    ChildMade create_child(const View& parent, const core::Uuid& child, core::HandleMode,
                           Publish&& publish);                      // this unit is the parent's; records one direct parent (ENG-88)
    template<class Publish>
    Closing close(const View&, Publish&& publish);                  // closed, already_closed

    // Merge (ENG-90 to ENG-95): one change of this engine's unit, the parent's,
    // read from a view of the child.
    template<class Publish>
    Committed merge(const View& child, const MergeSelection&, Publish&& publish);
};

struct Built     { core::RecordBytes commit_body; Hints hints; Changes changes; };   // Changes: something, nothing
struct Applied   { std::optional<core::ChangeNumber> change; };                     // empty for a change that takes none (ENG-35)
struct Committed { core::ChangeNumber change; Publication publication; };           // published, nothing_to_publish
struct ChildMade { core::Uuid child; core::Version made_at; };                      // what the child's own unit starts from (ENG-45)

class MergeSelection {               // every slot the child holds and every instance it created, or the slots named
public:
    static MergeSelection everything();
    static MergeSelection of(std::vector<core::PropertyRef> slots);
};
```

`core::Version` is gyldan-core's type for a view's version: one change
number for each layer from the handle to the root (ENG-131). A
`core::ChangeNumber` above is always a number of this engine's own layer.

An engine is made for one unit, over that unit's store and journal. The
classes that implement `core::Storage` and `core::Handle` over engines are
supplied here as templates over the traits, for gyldan-memory and
gyldan-shared to instantiate. A storage holds one engine for each unit it has
opened, and makes each view from the published states of the units the
handle reads. It asks the database above for a unit's store and journal
when a child is made or a unit is first used, and for the UUID of a handle
it is about to make (ENG-87). These classes take no lock, as the engine
takes none (ENG-3): a storage asks the database above to take a unit's
writer's lock before a change and to give it up after, and the database
above takes it. A transaction on a handle and the transaction recorded by
that handle's journal are the same transaction. After a commit I/O failure
or unknown outcome in any unit, the storage permanently refuses changes
in all of them while retaining readable stale views (ENG-32, ENG-38).

## Tests required

- The conformance suite of gyldan-core is not run here. It is run by
  gyldan-memory, which is this engine on heap segments, and by
  gyldan-shared. The tests below are the engine's own, on the store of
  gyldan-generations in heap segments.
- ENG-20 and ENG-21: for a long random run, the store built by committing and
  the store built by applying the same records and commit bodies afterwards
  are byte for byte the same.
- ENG-11 and ENG-23: each call that changes something gives the journal one
  record when it is made, and a refused call gives none; a slot written
  several times in one transaction; the commit body names the writes that
  changed nothing, and a replay of the records drops exactly those.
- ENG-22: applying with hints, without hints and with wrong hints gives the
  same result.
- ENG-15: after a change that is abandoned, and after one that is not made
  durable, the next change finds the object table as it was last published.
- ENG-30 to ENG-32 and ENG-37: a journal that fails, and one that does not
  know, at every point of a commit. After a commit I/O failure or unknown
  outcome in one unit, every unit of the session permanently refuses changes.
  A known non-I/O refusal does not stale the session.
- ENG-34: after a known non-I/O refusal, and after a build that fails,
  the published state and the version are as before, the transaction is
  over, the journal holds nothing committed of it, the next change takes
  the same available change number or child label, and the same writes made
  again commit with a new transaction UUID. After a confirmed non-commit
  caused by I/O failure, retry in a fresh session; an intervening numbered
  change consumes the previously available number.
- ENG-38: retain C++ concept instances, handles and pending edits after both
  definite commit I/O failure and unknown outcome. Read previously unread
  scalars, collections, reference targets and schema, plus pending creations
  and removals. Verify all writes, transaction starts and public handle opens
  refuse with the failed-state reason. A fresh session recovers, rebuilds and
  reuses candidate allocations without changing stale reads or reviving old
  objects. Fake owner capabilities verify failure cleanup releases writing
  authority while read ownership remains; explicit close and fork behavior
  stay unchanged.
- ENG-39: pause a fake assembly at intermediate replay states. Current reads
  and transaction starts cannot observe or use them. After completion and
  publication they see the final handle-local change; previously retained
  snapshots remain readable throughout and never rebind to the rebuilding
  state.
- ENG-35: making a child and closing a handle each publish one state and pass
  the journal once, and leave every version as it was. Closing again
  publishes nothing. Root creation is unnumbered; its ordinary bootstrap
  commits as root change 1 and records the built-ins before any changing
  caller transaction. The first root receipt is withheld until bootstrap
  completes (ENG-80).
  A child request during an open parent transaction refuses by the named
  transaction-open state reason before any UUID, journal or factory call.
  Failure cuts around child preparation/adoption preserve the parent's child
  list and next ordinal together and expose no unadopted physical child.
- ENG-80: a replay makes the built-ins from the records and from nothing
  else: applying records that lack one built-in gives a database without it.
  Verify ready root change 1, first changing root caller commit 2, no-op
  number stability, and child local 0/first change 1. Replay must neither
  regenerate a builtin from the current manifest nor add a compatibility
  marker or duplicate bootstrap.
- ENG-87 and ENG-88: round-trip a root with no direct parents and a child
  with one, including a root whose handle UUID equals its database UUID.
  A child's one direct parent remains distinct from a full captured version
  containing several ancestors. Creation, metadata load and replay refuse
  foreign-database parents, self-parenting, indirect cycles and unsupported
  multiple-parent handles before publishing any state. Concept multiple
  inheritance remains supported under its separate rules.
- ENG-33 and ENG-36: the mark and the identity each published state
  records, against a journal that records what it was asked.
- ENG-24 to ENG-26: a transaction that writes the value already there, one
  that writes a value and the old one back, and one that writes an integer
  over an equal float; the first two publish nothing and leave no committed
  record.
- ENG-13: an engine started again on the same store reads everything as
  before and carries on; a counting source of UUIDs that starts again gives
  no UUID twice (ENG-111).
- ENG-14: each kind of damaged bytes provoked and refused by name.
- Change numbers and versions (ENG-130 to ENG-133): a child and its parent
  each reach the same change number with unrelated changes; transactions on
  two handles commit in either order and each takes the next number of its
  own layer; the version of a view of a root, an overlay, a copy-on-write
  child and an overlay of an overlay; the base each change records, with a
  root that moved on between a parent's last change and its child's; a
  handle fixed at a change of its own layer reads each parent at that
  change's base, after the parents have changed; an engine started again
  reads the same bases.
- Transactions: an overlay's transaction during which its parent commits
  (ENG-76); what the holder of a transaction, its child and the same handle
  fixed at its version each read (ENG-77); transactions open on two handles
  at once (ENG-75); each refusal of ENG-78; a refused write leaves the
  transaction as it was (ENG-79).
- Handles: the built-ins in a new root (ENG-80); the root's name (ENG-81);
  child labels, handle UUIDs and the order of children, also after the engine
  is started again and after a child that could not be made (ENG-82,
  ENG-87); fixing at a number the layer has not reached refused, and the
  version a fixed handle reports (ENG-83); each rule of closing (ENG-84); a
  child refused of a closed and of a fixed parent (ENG-85); what a
  copy-on-write child and a fixed handle can and cannot see (ENG-86).
- Store properties: history, the open transaction, a new child, a merge
  (ENG-46).
- Removal: in the handle, through a child, at an earlier change, and of a
  slot with no value (ENG-47).
- Checks: each refusal of ENG-50 and ENG-53 to ENG-55, and of ENG-100 to
  ENG-105; a reference to an instance of the target concept and of a concept
  that extends it accepted (ENG-55); a concept, its properties and its
  instances written in one transaction; a missing value read with a default
  defined (ENG-56).
- The schema as data (ENG-106): a concept's definitions read at an earlier
  version and through a child that changed them, and found in the records
  as ordinary creations and writes.
- Instances, values and keys: each refusal of ENG-110, with nothing left
  behind; keys of every kind in order, with removed and staged entries
  (ENG-113); the keys 1, 1.0, true and `1` as four entries, and an integer
  key made in each way as one (ENG-117); a list shortened by removals, and
  an item put into its middle (ENG-118); every kind of value of ENG-114,
  through a commit and through a held published state; a value read with
  its definition (ENG-115); a largest fitting value for the configured
  provider maximum and engine representation; and one too large to store
  (ENG-116), refused without mark, used-extent, root or segment changes from
  that allocation and without partial publication. Exercise every supported
  alignment against the uniform provider maximum, overflow in size
  calculation, and a transaction whose individually fitting values cross
  several same-capacity segments. Larger-segment success is deferred.
- Queries: numbers of every mix compared (QRY-10 of gyldan-query); each
  refusal of ENG-65; missing values, negation and any entry (QRY-11, QRY-14);
  a cursor read while commits are made (ENG-67); ranges over each kind, with
  and without bounds (QRY-13); the order of a listing across inheriting concepts and the open
  transaction (ENG-44); an instance held by a child and its parent after a
  merge yielded once (ENG-60); every query's answer checked against reading
  each instance through the handle (QRY-15 of gyldan-query).
- ENG-69: a base-concept query yields derived instances with their actual
  concept identities and complete class-construction metadata. Count boundary
  calls to prove wrapping requires no per-result identification/schema reads.
  Exercise cold and valid/stale cached classes, inherited definitions,
  recursive type links and metadata needed for reference defaults, without
  reading every property of any result or referenced target. Repeated actual
  concepts share query-owned descriptors. Query membership/metadata remain
  stable after later writes, commit or rollback; pending values participate
  in matching while class metadata uses the transaction's starting committed
  schema. An uncommitted actual concept is reported for the required
  materialization refusal without hiding the match or performing another read.
  Result metadata preserves the owning object handle's identity/read rules.
- Merge: what is copied, created and brought (ENG-90, ENG-91); the parent's
  next change number taken, and no number of the child's in the parent
  (ENG-90); the child unchanged (ENG-92); each refusal (ENG-93); a second
  merge of everything (ENG-94); the records of a merge, the merge record
  first, and their replay, with an instance created in two layers (ENG-95).
- History: ENG-120 to ENG-122, with dropped writes, staged writes and a
  parent's changes.
- ENG-27, ENG-28 and ENG-48, by inspection of what a run produced and by
  counting: an open transaction holds an entry for each slot it wrote and no
  other; every record of a random run names instances and handles by UUID
  and properties by name; a read of one property of an instance with many
  properties asks the store for no more than the same read of an instance
  with one. That count is taken with the read index off. With it on, every
  read returns what it returns with it off.
- A long random run across layers, children of both modes and merges, against
  a small model. The run fails unless it did every kind of step: a commit,
  an empty commit, a rollback, transactions open on two handles at once, a
  creation, a removal, a refused write, a child of each mode, a merge of
  everything, a merge of named properties, an empty merge and a close.
- In that run the published state of every change is held, and every earlier
  reading is read again through it and through the handle fixed at its
  change, during the run and after the engine is started again on the same
  store. No earlier view changes.
- Size: enough instances, slots and commits to split the trees, grow the
  lists past their first chunks and fill more than one segment; then every
  value, key list and history is read back, through held published states
  and after the engine is started again.
- All the structures the engine uses, together in one store, under a random
  workload in which some transactions are built and abandoned. Every open
  and every published state is checked against a model that follows from
  the seed alone. This is the run of ENG-140, in a world this repository
  supplies for the store of gyldan-generations in heap segments.
- The model test of each structure the engine uses (the B+ tree, the lists
  and histories, the radix map and the object table: BPT-60, GROW-70,
  RADIX-50 and TABLE-70), run again in a world this repository supplies for
  the store of gyldan-generations in heap segments. This is the first
  repository that has both the structures and that store.
- Each cost requirement, by counting what the engine asks of its store. In
  the first build the count is taken on the store of gyldan-generations in
  heap segments, through a counting form of the store that the tests supply.
- *Later.* Queries with and without an index give the same instances.

## Out of scope

- Files, locks, recovery and readers in other processes:
  [gyldan-shared](../../gyldan-shared/dev-docs/REQUIREMENTS.md).
- Choosing which index a query uses when there are several:
  [gyldan-query](../../gyldan-query/dev-docs/REQUIREMENTS.md) (QRY-25).
- Reclaiming space.
- Applying a definition's `default`, and insisting on a value for a
  `required` property (ENG-56): the callers above.
- Making objects from values that were read (ENG-48): the layer above.

## Deferred

Not in the first build. Each is an addition that can be made later without
undoing what is built first.

- **Automatic larger segments and sealed-tail trimming.** ENG-116 follows
  the provider's configured first-build maximum instead of requiring a
  larger segment for one value. Sealed files retain their full physical
  length; no engine acceptance check requires tail trimming. The future
  constraints are kept in
  [Deferred storage features](../../dev-docs/DEFERRED_STORAGE_FEATURES.md).
  Multi-segment transactions and normal publication remain required. Native
  sealing/protection and power-loss qualification are later Shared/provider
  gates, not Memory completion criteria; Engine preserves their integration
  boundary without claiming a successful native seal on heap storage.
- **Multiple-parent handle inheritance:** ENG-88. Direct parents have a list
  representation now, but the first build supports only roots and children
  with one direct parent. Multiple-parent read, query and merge precedence
  need a later contract; concept multiple inheritance is separate.
- **Migration publication and reads:** ENG-52. Detached assessment is covered
  by ENG-51 and ENG-51a. Live conversion and publication follow the
  [migration contract](../../dev-docs/MIGRATION_CONTRACT.md). A stored conversion
  appends a new revision (ENG-40). Its writes belong to the caller's
  transaction, or to the transaction opened by normal live read integration.
  Converter callbacks cannot manage transaction lifecycle. Historical
  conversion is transient.
- **Indexes:** ENG-62 and ENG-63. In the first build every query evaluates
  its condition for each instance of the concept, with gyldan-query's
  evaluation (QRY-15). When they are added, gyldan-query searches them
  (QRY-20), an index changes what a query costs and never what it answers,
  and whether a
  property is indexed is a value of its definition, written and recorded
  like any other value (ENG-106). Scan queries satisfy the first alpha.
  Query indexing is a near-term post-alpha priority and is expected to be
  needed for product release; this is a roadmap expectation, not a newly
  approved hard release gate. A per-concept instance B+ tree or other instance
  index is undecided and optional for alpha. This deferral does not remove the
  B+ tree library or required ordered slot/history structures from the first
  build. The query/result API remains stable as execution gains indexes.
- **Using gyldan-store alone.** In the first build the engine also uses
  gyldan-generations, for its roots.
- **Tests on the plain store and the test store of gyldan-store.** They
  follow from using gyldan-store alone. In the first build the engine's
  tests run on the store of gyldan-generations in heap segments.

Decisions that go with them, to be made then:

- **Whether the engine uses gyldan-store alone,** or also names
  gyldan-generations' types. It depends on whether the store's definition
  offers named roots (deferred in gyldan-store).
- **What an index means** for a handle fixed at an earlier change, for a
  child layer, and for values read through a migration. Shared with
  gyldan-query (its open decision 7).
- **Which part of an index key names an instance:** moved to
  [gyldan-query](../../gyldan-query/dev-docs/REQUIREMENTS.md), open decision 2.
- **How the evaluator of ENG-52 is supplied** so that the engine still names
  no language. See gyldan-python, where a migration is declared as
  expressions over the old instance.

## Open decisions

1. **Keeping instance UUIDs apart across units** (ENG-111). A unit's engine
   reads its own unit and its parents (ENG-42). It cannot see an instance
   that only a child or a sibling holds, and a merge treats one UUID in two
   layers as one instance (ENG-91). The options:
   - the storage over the engines checks a new UUID against every unit of
     the database. That reads units the handle does not read through, on
     every creation, and still cannot see a transaction open on another
     handle in another process;
   - each engine checks only what ENG-111 gives as its own part, and the
     source of UUIDs answers for the rest. A source that can repeat, such as
     a counting source that starts again, must then be started past what
     every unit of the database holds.
2. **Resolved: strict merge validation.** Validate the complete prospective
   parent result against its visible schema, including compatible dependencies
   carried by the selected merge. An incompatible schema or invalid ordinary
   write refuses the whole merge without parent/child partial effects. Ordinary
   selected child values still overwrite parent values under CORE-106;
   migration-aware reconciliation remains deferred.
3. **Resolved: layer-local creation presentation** (ENG-44, ENG-112). Show
   child-local committed creations, then nearest-to-farthest ancestors, then
   pending creations, with nearest-layer UUID deduplication. Merged new
   identities append to the parent's local sequence in relative child order.
   No global creation counter or preserved absolute cross-unit position is
   required. An explicit query order uses captured scalar or typed list keys
   and a UUID tie-breaker. Lists of numbers, big integers, strings or booleans
   compare in index order using the corresponding scalar comparison. A
   shorter equal prefix sorts first in ascending order. A list with no
   entries or a NaN entry uses the term's missing-value placement.
4. **Resolved: Engine enforces reference targets** (ENG-55, CORE-89). Accept
   the target concept and all its transitive descendants; refuse unrelated
   concepts by value error. This check belongs to Engine, including merge
   validation, rather than only an upper language layer.
