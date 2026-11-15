# gyldan-engine: requirements

Status: 16 November 2026. Requirements, with proposed interfaces. A signature
marked *proposed* is a starting point for review, not a decision.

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
  gyldan-key-encoding and gyldan-base.
- **Used by:** [gyldan-memory](../../gyldan-memory/dev-docs/REQUIREMENTS.md)
  and [gyldan-shared](../../gyldan-shared/dev-docs/REQUIREMENTS.md). See
  [the repository map](../../dev-docs/repo-map.md).
- **Rules for the code:**
  [C++ coding standards](../../dev-docs/CPP_CODING_STANDARDS.md).

## Requirements

### What it may know

- **ENG-1.** Nothing it uses reaches a file. It can be built and fully tested
  in process memory.
- **ENG-2.** It takes its collaborators as one traits parameter: the store,
  the source of UUIDs, and where its journal records go. It names none of
  them concretely.
- **ENG-3.** It takes no lock. It is told when it is the writer, by whoever
  holds the lock.
- **ENG-4.** It reads no clock and uses no randomness of its own.

### Three parts

- **ENG-10.** **Reading** a published state: pure functions over one
  published transaction. A process that only reads uses this part alone.
- **ENG-11.** **Building** a transaction: the open transaction's own state,
  kept in process memory and visible to no one else; the checks of each write
  against the schema; and turning what was written into one record.
- **ENG-12.** **Applying** a record: taking a published state and a record and
  producing the next state, by copy-on-write in the store.

### One path for a commit and a replay

- **ENG-20.** A commit builds its record and then applies that record. A
  replay applies the same record. There is no second way to change the
  store.
- **ENG-21.** Applying the same records to the same starting state gives the
  same bytes in the store. It depends on nothing but the records.
- **ENG-22.** Building may pass what it already found to applying, as hints
  that save work. Applying checks each hint and is correct without any.
- **ENG-23.** A write that would change nothing is dropped at commit, and the
  record says which were dropped, so a replay drops the same ones and decides
  nothing itself.
- **ENG-24.** A transaction that changes nothing publishes nothing.

### The order of a commit

- **ENG-30.** A change is made durable after its new state is fully built and
  before that state is visible. The engine owns this order and calls out for
  the two steps it cannot do itself.
- **ENG-31.** If making it durable fails, the state is not published.
- **ENG-32.** If the outcome of making it durable is not known, the engine
  publishes nothing and refuses every later change.
- **ENG-33.** Each published state records how far it covers each journal it
  was written to, as a mark the journal gave it. That lets whoever opens the
  database tell whether a journal holds changes the state lacks, by comparing
  marks, without reading the journal.

### How the model is kept

- **ENG-40.** A property of an instance, with its key, is one **slot**. Each
  slot has a history: its values keyed by change number. Reading at a change
  takes the newest entry at or before it. Nothing in a history is
  overwritten.
- **ENG-41.** Slots are found through an ordered table keyed by instance,
  property and key, so that every entry of one keyed property, and every
  property of one instance, are neighbours.
- **ENG-42.** Each handle that is written independently is a tier of its own,
  with one engine, its own structures and its own transactions. No structure
  is shared between tiers. A child reads what it has not written through the
  one link to its parent's published state.
- **ENG-43.** Names and UUIDs that recur are held once and referred to by
  number.
- **ENG-44.** The order in which instances were created is kept, and is the
  order in which a listing of a concept's instances yields them.
- **ENG-45.** A child is one of two kinds. An overlay reads its parent as the
  parent is now. A copy-on-write child reads its parent as it was when the
  child was made, and takes a value into itself when it first changes it.

### Checks

- **ENG-50.** A write is checked against the schema as the handle sees it: the
  property is defined for the instance's concept or one it extends; the value
  agrees with the property's type; a reference names an instance of the
  target concept.
- **ENG-51.** *Later.* A change to a concept's definition is compared with the
  definition before it. If every existing instance already satisfies the new
  definition, as with a new property that is optional or has a default, the
  change needs nothing more. If not, as with a new property that is required
  and has no default, the commit is refused unless it comes with a migration
  for that concept.
- **ENG-52.** *Later.* A record that lacks a migration its reading schema lists is
  given to an evaluator supplied by the caller, and read as the evaluator
  returns it.

### Queries

- **ENG-60.** A listing of a concept's instances yields each once.
- **ENG-61.** A query evaluates its condition for each candidate. Work that
  does not depend on the candidate is done once for the query.
- **ENG-62.** *Later.* An index on a property of a concept is a derived structure that
  applying keeps up to date and a query uses for equality and range tests.
  With an index a query visits the matching instances, not every instance.
- **ENG-63.** *Later.* An index can be dropped and built again from the state it
  indexes. It is never the only record of anything.

### Cost

- **ENG-70.** The cost of reading a value's newest state does not grow with
  the number of changes the database has had, or with the length of that
  value's history.
- **ENG-71.** The cost of a write does not grow with the number of writes
  already made in the same transaction.
- **ENG-72.** A commit does not look up again what its writes already found.
- **ENG-73.** The writer holds the lock for the whole of a transaction, so
  nothing it read at the start can have changed. It keeps what it needs of
  the schema and of the layers privately and reads it once per transaction.
- **ENG-74.** A read of a value that is not there raises nothing.

## Interface (proposed)

Namespace `gyldan::engine`.

```cpp
template<class Traits>
concept EngineTraits = requires {
    typename Traits::store;          // meets store::CopyingStore
    typename Traits::uuid_source;    // meets base::UuidSource
    typename Traits::journal;        // meets ChangeJournal, below
};

// Where a change's record goes, and the moment it becomes durable (ENG-30).
class JournalMark;                   // what a journal says it has reached; opaque to the engine

template<class Journal>
concept ChangeJournal = requires(Journal& journal, const core::RecordBytes& record, LayerNumber layer) {
    journal.begin(layer, record);
    journal.add(layer, record);
    journal.rollback(layer);
    { journal.make_durable(layer, record) } -> std::same_as<JournalMark>;   // throws if it is not known to be
    { journal.marks() } -> std::same_as<std::vector<JournalMark>>;          // ENG-33
};
struct NoJournal;                    // meets ChangeJournal; writes nothing

template<EngineTraits Traits>
class Engine {
public:
    using store       = typename Traits::store;
    using transaction = typename store::transaction;
    using published   = typename store::published;

    // Reading (ENG-10): every call takes the state it reads and the view through it.
    static core::ChangeNumber version(const published&, const View&);
    static std::optional<core::Value> try_get(const published&, const View&, const core::Uuid& instance,
                                              std::string_view property, const core::Key&);
    static core::InstanceCursor find(const published&, const View&, const core::Uuid& of_concept,
                                     const core::Condition&);
    // ... one for each read of core::Handle

    // Building (ENG-11)
    class OpenTransaction;           // the writes so far; private to the writer
    OpenTransaction begin(const published&, const View&);
    void set(OpenTransaction&, const core::Uuid& instance, std::string_view property,
             const core::Key&, const core::Value&);
    // ... one for each write of core::Handle
    Built build(OpenTransaction&&);  // the record, and hints for applying (ENG-22)

    // Applying (ENG-12, ENG-20)
    static Applied apply(transaction&, const core::RecordBytes& record, const Hints* hints = nullptr);

    // A commit, in the order of ENG-30. `publish` is supplied by the database above.
    template<class Publish>
    Committed commit(OpenTransaction&&, Publish&& publish);
};

struct Built     { core::RecordBytes record; Hints hints; Changes changes; };   // Changes: something, nothing
struct Applied   { core::ChangeNumber change; };
struct Committed { core::ChangeNumber change; Publication publication; };       // published, nothing_to_publish
```

`View` names a layer and, if the handle is fixed, the change it is fixed at.
`LayerNumber` is a typed number of this repository.

The classes that implement `core::Storage` and `core::Handle` over an engine
are supplied here as templates over the traits, for gyldan-memory and
gyldan-shared to instantiate.

## Tests required

- The conformance suite of gyldan-core, run on the plain store of
  gyldan-store and on heap segments.
- ENG-20 and ENG-21: for a long random run, the store built by committing and
  the store built by applying the same records afterwards are byte for byte
  the same.
- ENG-22: applying with hints, without hints and with wrong hints gives the
  same result.
- ENG-30 to ENG-32: a journal that fails, and one that does not know, at
  every point of a commit.
- A long random run across layers, children of both modes and merges, against
  a small model.
- Each cost requirement, by counting the store's operations in the test
  store.
- *Later.* Queries with and without an index give the same instances.

## Out of scope

- Files, locks, recovery and readers in other processes:
  [gyldan-shared](../../gyldan-shared/dev-docs/REQUIREMENTS.md).
- Choosing which index a query uses when there are several.
- Reclaiming space.

## Deferred

Not in the first build. Each is an addition that can be made later without
undoing what is built first.

- **Migrations:** ENG-51 and ENG-52. In the first build a change to a
  concept's definition is not checked against the instances that exist. The
  read path is designed so that reading an instance through a migration can
  be added to it.
- **Indexes:** ENG-62 and ENG-63. In the first build every query evaluates
  its condition for each instance of the concept.
- **Using gyldan-store alone.** In the first build the engine also uses
  gyldan-generations, for its roots.

Decisions that go with them, to be made then:

- **Whether the engine uses gyldan-store alone,** or also names
  gyldan-generations' types. It depends on whether the store's definition
  offers named roots (deferred in gyldan-store).
- **What an index means** for a handle fixed at an earlier change, for a
  child layer, and for values read through a migration.
- **How the evaluator of ENG-52 is supplied** so that the engine still names
  no language. See gyldan-python, where a migration is declared as
  expressions over the old instance.

## Open decisions

None.
