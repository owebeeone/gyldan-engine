#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <gyldan/engine/database.h>
#include <gyldan/engine/errors.h>

namespace {
using namespace gyldan;
using Provider = generations::GenerationStore<>;
using Storage = engine::UnitStorage<Provider>;

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

auto bytes(std::string_view value) {
    return std::as_bytes(std::span(value.data(), value.size()));
}

template <class Function>
void too_large(Function &&function, base::ByteCount requested, base::ByteCount limit) {
    bool refused = false;
    try {
        function();
    } catch (const engine::ValueTooLarge &error) {
        refused = true;
        require(error.reason() == core::ValueFault::value_too_large,
                "oversized value has no Core reason");
        require(error.requested_stored_bytes() == requested && error.payload_limit() == limit,
                "oversized value reported the wrong requested size or derived limit");
        require(
            std::string_view(error.what()).find(std::to_string(base::NumberAccess::raw(limit))) !=
                std::string_view::npos,
            "value error did not name its limit");
    }
    require(refused, "oversized value was accepted");
}

void checked_size_arithmetic() {
    const auto maximum = std::numeric_limits<std::uint64_t>::max();
    const auto allocation = base::ByteCount::bytes(maximum);
    const auto payload = engine::storage_detail::value_payload_limit(allocation);
    require(engine::storage_detail::value_allocation_size(payload, allocation) == allocation,
            "largest represented size lost its framing");
    too_large(
        [&] {
            static_cast<void>(
                engine::storage_detail::value_allocation_size(allocation, allocation));
        },
        allocation, payload);
}

void raw_storage_preflight_preserves_frontier_and_can_retry() {
    auto provider = std::make_shared<Provider>(generations::SegmentSize::smallest());
    auto control_provider = std::make_shared<Provider>(generations::SegmentSize::smallest());
    Storage storage(provider), control(control_provider);
    const auto limit = storage.payload_limit();
    const auto size = static_cast<std::size_t>(base::NumberAccess::raw(limit));
    std::vector<std::byte> over(size + 1, std::byte{42});
    std::vector<std::byte> fitting(size, std::byte{17});
    auto writer = storage.begin(), reference = control.begin();
    writer->put(bytes("first"), bytes("staged"));
    reference->put(bytes("first"), bytes("staged"));
    const auto before = provider->latest();
    const auto segments = provider->space().context_handle()->retained.size();
    too_large([&] { writer->put(bytes("refused"), over); }, base::ByteCount::bytes(size + 1),
              limit);
    require(provider->space().context_handle()->retained.size() == segments,
            "refused payload created a segment");
    require(provider->latest().snapshot().allocation_mark() ==
                    before.snapshot().allocation_mark() &&
                provider->latest().snapshot().descriptor() == before.snapshot().descriptor(),
            "refused payload published a mark or root");
    require(!writer->get(bytes("refused")) && writer->get(bytes("first")).has_value(),
            "refused payload changed the private index");
    writer->put(bytes("probe"), bytes("retry"));
    reference->put(bytes("probe"), bytes("retry"));
    const auto actual = generations::HeapSegments::locate(writer->get(bytes("probe"))->data());
    const auto expected = generations::HeapSegments::locate(reference->get(bytes("probe"))->data());
    require(actual && expected && actual->segment == expected->segment &&
                actual->offset == expected->offset,
            "refused payload advanced the private allocation frontier");
    writer->put(bytes("fitting"), fitting);
    reference->put(bytes("fitting"), fitting);
    const auto published = writer->commit();
    static_cast<void>(reference->commit());
    require(provider->latest().snapshot().allocation_mark() ==
                control_provider->latest().snapshot().allocation_mark(),
            "refused payload changed the eventual allocation mark");
    const auto value = published.get(bytes("fitting"));
    require(value && value->size() == fitting.size() &&
                std::equal(value->begin(), value->end(), fitting.begin()),
            "largest fitting payload did not round trip");
}

struct Factory {
    struct State {
        generations::SegmentSize capacity;
        std::shared_ptr<Provider> provider;

        explicit State(generations::SegmentSize configured) : capacity(configured) {}
    };

    using Storage = engine::UnitStorage<Provider>;
    std::shared_ptr<State> state;

    explicit Factory(generations::SegmentSize capacity)
        : state(std::make_shared<State>(capacity)) {}

    Storage make(core::Uuid) const {
        state->provider = std::make_shared<Provider>(state->capacity);
        return Storage(state->provider);
    }
};

void core_handle_refusal_has_no_publication_and_retry_fits() {
    Factory factory(generations::SegmentSize::smallest());
    engine::BasicDatabase<Factory> database(
        core::Uuid::parse("00000000-0000-4000-8000-000000000820"), factory);
    engine::CaptureJournal journal;
    auto session = database.open(base::CountingUuidSource{}, journal);
    auto root = session->get_handle("main");
    const auto before = root.fixed();
    const auto provider = factory.state->provider;
    const auto mark = provider->latest().snapshot().allocation_mark();
    const auto captured = journal.snapshot().size();
    const auto limit = Storage(provider).payload_limit();
    // Ordinary text has ValueCodec's kind byte and ModelLayout's cell byte.
    const auto framing = engine::ValueCodec<>::encode(core::Value::string({})).size() + 1;
    const auto text_size = static_cast<std::size_t>(base::NumberAccess::raw(limit)) - framing;
    root.start_transaction();
    root.set_store("earlier", core::Key::none(), core::Value::boolean(true));
    root.set_store("oversized", core::Key::none(),
                   core::Value::string(std::string(text_size + 1, 'x')));
    too_large([&] { static_cast<void>(root.commit()); },
              base::ByteCount::bytes(base::NumberAccess::raw(limit) + 1), limit);
    require(root.version() == before.version() && !root.try_get_store("earlier") &&
                !root.try_get_store("oversized"),
            "oversized model value partially published its transaction");
    require(root.in_transaction() == core::InTransaction::none &&
                journal.snapshot().size() == captured,
            "ordinary size refusal left an open transaction or durable journal unit");
    require(provider->latest().snapshot().allocation_mark() == mark,
            "size refusal changed the published allocation mark");
    const std::string fitting(text_size, 'f');
    root.start_transaction();
    root.set_store("fitting", core::Key::none(), core::Value::string(fitting));
    const auto accepted = root.commit();
    require(accepted == core::ChangeNumber::first().next() &&
                root.try_get_store("fitting") == core::Value::string(fitting) &&
                !before.try_get_store("fitting"),
            "largest fitting Core value could not be committed after refusal");
}

void configured_large_payload_has_no_implicit_eight_mebibyte_cap() {
    Factory factory(generations::SegmentSize::of(base::ByteCount::mebibytes(16)));
    engine::BasicDatabase<Factory> database(
        core::Uuid::parse("00000000-0000-4000-8000-000000000821"), factory);
    auto session = database.open(base::CountingUuidSource{});
    auto root = session->get_handle("main");
    std::string value(
        static_cast<std::size_t>(base::NumberAccess::raw(base::ByteCount::mebibytes(9))), 'v');
    value.front() = '\0';
    value[value.size() / 2] = static_cast<char>(255);
    root.start_transaction();
    root.set_store("large", core::Key::none(), core::Value::string(value));
    const auto change = root.commit();
    require(root.at(change).try_get_store("large") == core::Value::string(value),
            "configured large value was capped or corrupted");
}
} // namespace

int main() {
    try {
        checked_size_arithmetic();
        raw_storage_preflight_preserves_frontier_and_can_retry();
        core_handle_refusal_has_no_publication_and_retry_fits();
        configured_large_payload_has_no_implicit_eight_mebibyte_cap();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
