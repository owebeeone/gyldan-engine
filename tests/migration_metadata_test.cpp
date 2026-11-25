#include <iostream>
#include <stdexcept>
#include <gyldan/engine/migration_metadata.h>

namespace {
using namespace gyldan;
namespace migration = engine::migration;
using core::Key;
using core::Uuid;
using core::Value;
using Store = generations::GenerationStore<>;
using Storage = engine::UnitStorage<Store>;
using View = engine::ModelView<Storage>;
constexpr std::string_view runtime_manifest =
    R"({"cache_tag":"native-fixture","environment_digest":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","implementation":"cpython","modules":[],"python_version":"3.13.5","runner":"gyldan.python_migration.v1"})";
constexpr std::string_view python_source = "class Convert:\r\n    # a/b \xc3\xa9\r\n    pass\r\n";

Uuid id(unsigned number) {
    Uuid::Bytes bytes{};
    bytes.back() = static_cast<std::uint8_t>(number);
    return Uuid::from_bytes(bytes);
}

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template <class Function> void refuses(core::ValueFault reason, Function function) {
    try {
        function();
    } catch (const core::ValueError &error) {
        require(error.reason() == reason, "wrong metadata refusal");
        return;
    }
    throw std::runtime_error("expected metadata refusal");
}

struct Fixture {
    std::shared_ptr<Store> backing = std::make_shared<Store>(generations::SegmentSize::smallest());
    Storage storage{backing};
    core::DatabaseIdentity database = core::DatabaseIdentity::create();
    std::vector<Storage::View> history{storage.latest()};
    const Uuid owner = id(1);
    const Uuid subject = id(2);
    const Uuid record = id(3);

    Fixture() {
        migration::MetadataBatch batch;
        for (const auto &item : core::builtins::instances()) {
            batch.instances.push_back({item.identity, item.concept_identity});
            for (const auto &field : item.properties) {
                batch.put(item.identity, field.property, field.value, field.key);
            }
        }
        batch.instances.push_back({subject, core::builtins::concept_id});
        batch.put(subject, "name", Value::string("Example"));
        batch.instances.push_back({record, subject});
        commit(batch);
    }

    void commit(const migration::MetadataBatch &batch) {
        using Layout = engine::ModelLayout<Storage>;
        auto writer = storage.begin();
        for (const auto &row : batch.instances) {
            Layout::create(*writer, row.instance, row.concept_id);
        }
        for (const auto &row : batch.slots) {
            Layout::write(*writer, row.slot, row.value);
        }
        for (const auto &row : batch.stores) {
            Layout::write_store(*writer, row.property, row.key, row.value);
        }
        history.push_back(writer->commit());
    }

    View at(const core::Version &version) const {
        const auto &layer = version.layers().front();
        require(version.layers().size() == 1 && layer.handle == owner, "unexpected fixture pin");
        return View(
            {{owner, layer.change, history.at(core::ChangeNumberCodec::to_external(layer.change))}},
            database);
    }

    View latest() const {
        return at(
            core::Version({{owner, core::ChangeNumberCodec::from_external(history.size() - 1)}}));
    }

    migration::StoredTransition step(std::uint8_t number, const migration::Graph &proposed) const {
        const auto view = latest();
        const auto origin = view.version();
        auto next = origin.layers();
        next.front().change = next.front().change.next();
        const auto before = migration::capture_graph(view, view.visible_concepts());
        return {id(number),
                subject,
                "example_change",
                {id(number + 1), subject, origin, before,
                 migration::encoding::digest(migration::encoding::graph(before))},
                {id(number + 2), subject, core::Version(std::move(next)), proposed,
                 migration::encoding::digest(migration::encoding::graph(proposed))},
                {},
                {},
                {},
                {},
                core::ValidatorRetention::retain_existing,
                {},
                migration::encoding::digest("fixture assessment")};
    }
};

void add_optional_field(migration::MetadataBatch &batch, Uuid subject, Uuid definition,
                        std::string_view name) {
    batch.instances.push_back({definition, core::builtins::property_id});
    batch.put(definition, "name", Value::string(std::string(name)));
    batch.put(definition, "required", Value::boolean(false));
    batch.put(definition, "property_type", Value::string("string"));
    batch.put(subject, "properties", Value::reference(definition), Key::text(std::string(name)));
}

void publish(Fixture &fixture, std::uint8_t number, Uuid definition, std::string_view name) {
    const auto view = fixture.latest();
    auto graph = migration::capture_graph(view, view.visible_concepts());
    const auto found =
        std::ranges::find(graph, fixture.subject, &core::ConceptDescriptor::concept_id);
    found->properties.push_back({definition,
                                 std::string(name),
                                 core::PropertyType::string,
                                 core::Required::optional,
                                 {},
                                 {}});
    auto transition = fixture.step(number, graph);
    if (number == 30) {
        transition.script.emplace(core::PythonMigrationScript{
            std::string(python_source), "Convert", std::string(runtime_manifest),
            migration::encoding::digest(python_source)});
        transition.depends_on = {id(20)};
        const auto digest = migration::encoding::digest("fixture binding");
        transition.bindings.push_back({id(60), fixture.owner, transition.source, transition.target,
                                       transition.source.anchor, migration::BindingRole::publisher,
                                       false, digest, digest});
        auto before = transition.source;
        auto after = transition.target;
        before.id = id(61);
        after.id = id(62);
        auto old_ancestry = before.anchor.layers();
        auto new_ancestry = after.anchor.layers();
        old_ancestry.insert(old_ancestry.begin(), {id(51), core::ChangeNumber::first()});
        new_ancestry.insert(new_ancestry.begin(), {id(51), core::ChangeNumber::first()});
        before.anchor = core::Version(std::move(old_ancestry));
        after.anchor = core::Version(std::move(new_ancestry));
        transition.bindings.push_back({id(63), id(51), before, after, before.anchor,
                                       migration::BindingRole::overlay, true, digest, digest});
    }
    auto batch = migration::transition_batch(view, transition);
    add_optional_field(batch, fixture.subject, definition, name);
    fixture.commit(batch);
}

void installed_vocabulary_and_committed_chain_have_ordinary_visibility() {
    Fixture fixture;
    const auto initial = fixture.latest();
    const auto batch = migration::vocabulary_batch(initial);
    require(batch.instances.size() == 49, "unexpected vocabulary size");
    fixture.commit(batch);
    const auto again = migration::vocabulary_batch(fixture.latest());
    require(again.instances.empty() && again.slots.empty(),
            "exact vocabulary install did not reuse rows");
    const auto head_definition = engine::schema::property_definition(
        fixture.latest(), core::builtins::concept_id, "migration_head");
    require(head_definition &&
                head_definition->definition == migration::migration_head_definition &&
                head_definition->required == core::Required::optional &&
                head_definition->target_concept == migration::migration_concept,
            "installed migration head has wrong ordinary semantics");
    require(!migration::migration_head(initial, fixture.subject),
            "installation rewrote fixed view");

    publish(fixture, 20, id(10), "first");
    const auto first_capture = fixture.latest();
    migration::MetadataBatch tail;
    add_optional_field(tail, fixture.subject, id(11), "between");
    fixture.commit(tail);
    publish(fixture, 30, id(12), "second");
    publish(fixture, 40, id(13), "third");
    const auto reopen = [&](const core::Version &version) { return fixture.at(version); };
    const auto chain = migration::visible_path(fixture.latest(), fixture.subject, reopen);
    require(chain.size() == 3 && chain[0].id == id(20) && chain[1].id == id(30) &&
                chain[2].id == id(40),
            "chain did not use committed predecessor heads");
    require(chain[0].target.digest != chain[1].source.digest &&
                migration::compatible_tail(chain[0].target.graph, chain[1].source.graph,
                                           fixture.subject),
            "compatible tail replaced an exact stored graph");
    require(chain[1].script && chain[1].script->source == python_source &&
                chain[1].script->runtime_manifest == runtime_manifest &&
                chain[1].script->source_digest == migration::encoding::digest(python_source) &&
                chain[1].depends_on == std::vector{id(20)},
            "stored source bytes, runtime, or explicit dependency changed");
    const auto *overlay = migration::binding_for(chain[1], id(51));
    require(overlay && overlay->closed && overlay->source.anchor == overlay->source_version &&
                overlay->target.anchor.layers().front().handle == id(51) &&
                overlay->target.anchor.layers().back() == chain[1].target.anchor.layers().back(),
            "saved overlay binding altered projected ancestry");
    require(migration::visible_path(first_capture, fixture.subject, reopen).size() == 1,
            "older capture consulted a later head");

    const auto from = fixture.latest();
    const auto hash = migration::encoding::digest("fixture patch");
    const migration::AppliedReceipt receipt{id(50),
                                            fixture.owner,
                                            fixture.record,
                                            fixture.subject,
                                            migration::ReceiptKind::converted,
                                            chain.back().target.id,
                                            chain.front().source.id,
                                            {id(20), id(30), id(40)},
                                            from.version(),
                                            migration::encoding::digest(runtime_manifest),
                                            {{fixture.owner,
                                              from.version(),
                                              fixture.record,
                                              {},
                                              "first",
                                              Key::real(0.0),
                                              "slot",
                                              id(20),
                                              "source",
                                              hash}},
                                            {},
                                            hash};
    require(!migration::local_receipt(from, fixture.record, receipt.target_schema),
            "receipt leaked before storage");
    fixture.commit(migration::receipt_batch(from, receipt));
    const auto current = fixture.latest();
    const auto restored = migration::local_receipt(current, fixture.record, receipt.target_schema);
    require(restored && restored->path == receipt.path && restored->read_set.size() == 1 &&
                restored->writes_digest == hash,
            "stored receipt did not retain its ordered metadata");

    auto child_storage = Storage(std::make_shared<Store>(generations::SegmentSize::smallest()));
    const View child({{id(51), core::ChangeNumber::before_first(), child_storage.latest()},
                      current.layers().front()},
                     fixture.database);
    require(migration::visible_path(child, fixture.subject, reopen).size() == 3,
            "overlay lost ordinary inherited migration visibility");
    require(!migration::local_receipt(child, fixture.record, receipt.target_schema),
            "child inherited an ancestor's handle-local receipt");
    const View cow({{id(52), core::ChangeNumber::before_first(), child_storage.latest()},
                    first_capture.layers().front()},
                   fixture.database);
    require(migration::visible_path(cow, fixture.subject, reopen).size() == 1,
            "captured child opened post-creation parent authority");

    const auto derived = id(70);
    const auto born = id(71);
    migration::MetadataBatch creation;
    creation.instances.push_back({derived, core::builtins::concept_id});
    creation.put(derived, "name", Value::string("Derived"));
    creation.put(derived, "extends", Value::reference(fixture.subject),
                 Key::text(fixture.subject.text()));
    creation.instances.push_back({born, derived});
    fixture.commit(creation);
    const migration::AppliedReceipt created{id(72),
                                            fixture.owner,
                                            born,
                                            derived,
                                            migration::ReceiptKind::created,
                                            chain.back().target.id,
                                            {},
                                            {},
                                            {},
                                            {},
                                            {},
                                            {},
                                            migration::patch_digest(born, {})};
    fixture.commit(migration::receipt_batch(fixture.latest(), created));
    const auto birth = migration::local_receipt(fixture.latest(), born, created.target_schema);
    require(birth && birth->kind == migration::ReceiptKind::created && birth->concept_id == derived,
            "later derived concept could not record a created target epoch");
}

void patch_digest_retains_canonical_slot_and_owner_identity() {
    const auto record = id(3);
    const auto owner = id(1);
    const auto definition = id(10);
    std::vector<core::MigrationSlotPatch> slots{
        {definition,
         {record, "parts", Key::text("a/b")},
         Value::string("quote\"\\\n\x01\xc3\xa9"),
         owner},
        {definition, {record, "parts", Key::real(-0.0)}, Value::null(), owner},
        {definition, {record, "parts", Key::flag(false)}, std::nullopt, owner}};
    const auto digest = migration::patch_digest(record, slots);
    require(migration::encoding::hex(digest) ==
                "e2db1b1ae881febd4e1e8a58f2629c8bb4365829b807ef28c4312b6516430607",
            "owned patch did not preserve canonical typed bytes and sort order");
    std::ranges::reverse(slots);
    require(migration::patch_digest(record, slots) == digest,
            "patch digest depends on supplied order");
    slots.push_back(slots.front());
    slots.back().slot.property = "duplicate_binding";
    refuses(core::ValueFault::invalid_migration,
            [&] { (void)migration::patch_digest(record, slots); });
}

void conflicts_and_noncanonical_metadata_refuse() {
    Fixture fixture;
    auto batch = migration::vocabulary_batch(fixture.latest());
    batch.put(migration::migration_concept, "name", Value::string("WrongName"));
    fixture.commit(batch);
    refuses(core::ValueFault::migration_vocabulary_conflict,
            [&] { (void)migration::vocabulary_batch(fixture.latest()); });

    Fixture good;
    good.commit(migration::vocabulary_batch(good.latest()));
    publish(good, 20, id(10), "first");
    migration::MetadataBatch damaged;
    damaged.put(id(20), "input_definitions", Value::string("[ ]"));
    good.commit(damaged);
    refuses(core::ValueFault::invalid_migration,
            [&] { (void)migration::read_transition(good.latest(), id(20)); });

    Fixture false_target;
    false_target.commit(migration::vocabulary_batch(false_target.latest()));
    publish(false_target, 20, id(10), "first");
    auto graph = migration::read_schema(false_target.latest(), id(22)).graph;
    auto subject =
        std::ranges::find(graph, false_target.subject, &core::ConceptDescriptor::concept_id);
    subject->name = "Counterfeit";
    const auto canonical = migration::encoding::graph(std::move(graph));
    migration::MetadataBatch forged;
    forged.put(id(22), "graph", Value::string(canonical));
    forged.put(id(22), "digest",
               Value::string(migration::encoding::hex(migration::encoding::digest(canonical))));
    false_target.commit(forged);
    refuses(core::ValueFault::migration_conflict, [&] {
        (void)migration::visible_path(
            false_target.latest(), false_target.subject,
            [&](const auto &version) { return false_target.at(version); });
    });
}
} // namespace

int main() {
    try {
        installed_vocabulary_and_committed_chain_have_ordinary_visibility();
        conflicts_and_noncanonical_metadata_refuse();
        patch_digest_retains_canonical_slot_and_owner_identity();
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
