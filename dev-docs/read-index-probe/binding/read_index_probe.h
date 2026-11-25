// PROBE ONLY. A process-private, on-demand read index for committed fixed views.
// Entries are filled as they are first read and carried across commits: an advance
// drops only what the new changes touched. Enabled by GYLDAN_READ_INDEX_PROBE:
//   schema  descriptor graphs per concept only
//   all     descriptor graphs, instance concepts, property readings, records, query rows
struct ProbeSchema {
    c::SchemaAvailability available;
    bool aware;
    std::vector<c::ConceptDescriptor> descriptors;
};

struct ProbeReading {
    c::PropertyDefinition definition;
    std::optional<c::Value> value;
    std::vector<std::pair<c::Key, c::Value>> entries;
    std::optional<c::Uuid> reference;
    std::vector<std::pair<c::Key, c::Uuid>> references;
};

struct ProbeQuery {
    c::Uuid concept_id;
    std::shared_ptr<const std::vector<CoreMetadata>> rows;
};

struct ProbeStore {
    std::vector<c::LayerChange> at;
    std::map<c::Uuid, c::Uuid> concept_of;
    std::map<c::Uuid, std::shared_ptr<const ProbeSchema>> schema;
    std::map<std::string, std::shared_ptr<const ProbeReading>> readings;
    std::map<std::string, std::shared_ptr<const ProbeQuery>> queries;
    std::map<c::Uuid, std::shared_ptr<const ModelRecord>> records;
    std::map<std::string, c::Uuid> concept_names;

    std::size_t size() const {
        return concept_of.size() + schema.size() + readings.size() + queries.size() +
               records.size() + concept_names.size();
    }

    void clear() {
        concept_of.clear();
        schema.clear();
        readings.clear();
        queries.clear();
        records.clear();
        concept_names.clear();
    }
};

struct ProbeCursor {
    std::shared_ptr<const std::vector<CoreMetadata>> rows;
    std::optional<c::ViewIdentity> identity;
    std::size_t next = 0;
};

constexpr const char *probe_cursor_tag = "gyldan.shared.core.probe_cursor.v0";

struct ProbeState {
    std::recursive_mutex mutex;
    std::map<std::string, std::shared_ptr<ProbeStore>> stores;
    unsigned long long hits = 0;
    unsigned long long misses = 0;
    unsigned long long advances = 0;
    unsigned long long dropped = 0;
    unsigned long long carried = 0;
    unsigned long long cleared = 0;
    unsigned long long exact = 0;
};

ProbeState &probe_state() {
    static ProbeState state;
    return state;
}

int &probe_level_setting() {
    static int level = [] {
        const char *value = std::getenv("GYLDAN_READ_INDEX_PROBE");
        if (!value) {
            return 0;
        }
        const std::string_view text(value);
        if (text == "schema") {
            return 1;
        }
        if (text == "live") {
            return 3;
        }
        return text == "all" ? 2 : 0;
    }();
    return level;
}

int probe_level() {
    return probe_level_setting();
}

// Level 3 also indexes live handles while no transaction is open on them.
bool probe_eligible(const c::Handle &handle) {
    return probe_level() >= 3 || handle.pinning() == c::Pinning::fixed;
}

std::uint64_t probe_change(const c::LayerChange &layer) {
    return c::NumericCodec::to_external(layer.change);
}

void probe_advance(ProbeStore &store, const c::Handle &handle,
                   const std::vector<c::LayerChange> &layers) {
    auto &state = probe_state();
    ++state.advances;
    std::set<c::Uuid> touched;
    for (std::size_t index = 0; index < layers.size(); ++index) {
        for (auto number = probe_change(store.at[index]) + 1; number <= probe_change(layers[index]);
             ++number) {
            const c::LayerChange change{layers[index].handle,
                                        c::ChangeNumberCodec::from_external(number)};
            for (const auto &property : handle.changed_properties(change)) {
                touched.insert(property.instance);
            }
            for (const auto &created : handle.created_instances(change)) {
                touched.insert(created);
            }
        }
    }
    const auto before = store.size();
    bool schema_touched = false;
    std::set<c::Uuid> concepts;
    for (const auto &instance : touched) {
        if (store.schema.contains(instance)) {
            schema_touched = true;
            break;
        }
        try {
            const auto concept_id = handle.concept_of(instance);
            if (concept_id == c::builtins::concept_id || concept_id == c::builtins::property_id ||
                handle.concept_is_a(concept_id, c::builtins::concept_id) ||
                handle.concept_is_a(concept_id, c::builtins::property_id)) {
                schema_touched = true;
                break;
            }
            concepts.insert(concept_id);
        } catch (...) {
            schema_touched = true;
            break;
        }
    }
    if (schema_touched) {
        ++state.cleared;
        store.clear();
    } else {
        for (const auto &instance : touched) {
            store.concept_of.erase(instance);
            store.records.erase(instance);
            const auto prefix = instance.text() + "|";
            auto entry = store.readings.lower_bound(prefix);
            while (entry != store.readings.end() && entry->first.starts_with(prefix)) {
                entry = store.readings.erase(entry);
            }
        }
        for (auto query = store.queries.begin(); query != store.queries.end();) {
            bool affected = false;
            for (const auto &concept_id : concepts) {
                if (concept_id == query->second->concept_id ||
                    handle.concept_is_a(concept_id, query->second->concept_id)) {
                    affected = true;
                    break;
                }
            }
            if (affected) {
                query = store.queries.erase(query);
            } else {
                ++query;
            }
        }
    }
    state.carried += store.size();
    state.dropped += before - store.size();
    store.at = layers;
}

// The store for a committed fixed view, advanced to that view, or null when the
// view is not eligible. Called with the connection mutex held.
ProbeStore *probe_store(const c::Handle &handle, const c::ViewIdentity &identity, bool fixed) {
    if (probe_level() == 0 || !fixed || identity.transaction_uuid || identity.pending_revision) {
        return nullptr;
    }
    auto &state = probe_state();
    const auto &layers = identity.version.layers();
    std::string key = handle.database_uuid().text();
    for (const auto &layer : layers) {
        key += "/" + layer.handle.text();
    }
    auto &slot = state.stores[key];
    if (!slot) {
        slot = std::make_shared<ProbeStore>();
        slot->at = layers;
        return slot.get();
    }
    if (slot->at == layers) {
        return slot.get();
    }
    bool newer = true;
    for (std::size_t index = 0; index < layers.size(); ++index) {
        newer = newer && probe_change(layers[index]) >= probe_change(slot->at[index]);
    }
    if (newer) {
        probe_advance(*slot, handle, layers);
        return slot.get();
    }
    // An older view of the same layers: keep exact-version entries.
    for (const auto &layer : layers) {
        key += "@" + std::to_string(probe_change(layer));
    }
    auto &exact = state.stores[key];
    if (!exact) {
        ++state.exact;
        exact = std::make_shared<ProbeStore>();
        exact->at = layers;
    }
    return exact.get();
}

CoreMetadata core_describe_direct(const c::Handle &handle, const c::Uuid &instance);

CoreMetadata core_describe(const c::Handle &handle, const c::Uuid &instance) {
    if (probe_level() == 0) {
        return core_describe_direct(handle, instance);
    }
    const std::lock_guard held(probe_state().mutex);
    const auto identity = handle.view_identity();
    auto *store = probe_store(handle, identity, probe_eligible(handle));
    if (!store) {
        return core_describe_direct(handle, instance);
    }
    auto &state = probe_state();
    c::Uuid concept_id = instance;
    const auto known = store->concept_of.find(instance);
    if (probe_level() > 1 && known != store->concept_of.end()) {
        concept_id = known->second;
    } else {
        concept_id = handle.concept_of(instance);
        if (probe_level() > 1) {
            store->concept_of.emplace(instance, concept_id);
        }
    }
    const auto found = store->schema.find(concept_id);
    if (found != store->schema.end()) {
        ++state.hits;
        return {instance,  concept_id,  identity, identity, found->second->descriptors,
                found->second->available, found->second->aware};
    }
    ++state.misses;
    auto direct = core_describe_direct(handle, instance);
    if (direct.matching == identity && direct.schema == identity) {
        store->schema.emplace(concept_id,
                              std::make_shared<const ProbeSchema>(ProbeSchema{
                                  direct.available, direct.migration_aware, direct.descriptors}));
    }
    return direct;
}

void probe_destroy_cursor(PyObject *capsule) {
    auto *value = static_cast<ProbeCursor *>(PyCapsule_GetPointer(capsule, probe_cursor_tag));
    if (!value) {
        PyErr_Clear();
        return;
    }
    delete value;
}

PyObject *probe_wrap_cursor(std::shared_ptr<const std::vector<CoreMetadata>> rows,
                            std::optional<c::ViewIdentity> identity) {
    auto owned = std::unique_ptr<ProbeCursor>(new ProbeCursor{std::move(rows), std::move(identity)});
    auto *result = PyCapsule_New(owned.get(), probe_cursor_tag, probe_destroy_cursor);
    if (result) {
        static_cast<void>(owned.release());
    }
    return result;
}

PyObject *probe_stats() {
    auto &state = probe_state();
    const std::lock_guard held(state.mutex);
    unsigned long long entries = 0;
    for (const auto &store : state.stores) {
        entries += store.second->size();
    }
    return Py_BuildValue("{s:i,s:K,s:K,s:K,s:K,s:K,s:K,s:K,s:K,s:K}", "level", probe_level(), "hits",
                         state.hits, "misses", state.misses, "advances", state.advances, "dropped",
                         state.dropped, "carried", state.carried, "cleared", state.cleared,
                         "exact_stores", state.exact, "stores",
                         static_cast<unsigned long long>(state.stores.size()), "entries", entries);
}
