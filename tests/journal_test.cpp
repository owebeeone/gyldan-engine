#include <iostream>
#include <stdexcept>
#include <gyldan/engine/journal.h>

namespace {
void require(bool condition, const char* message) {
    if (!condition) { throw std::runtime_error(message); }
}
void capture_is_committed_owned_and_unit_local() {
    using namespace gyldan;
    const auto a = base::Uuid::parse("00000000-0000-4000-8000-000000000001");
    const auto b = base::Uuid::parse("00000000-0000-4000-8000-000000000002");
    engine::CaptureJournal capture;
    const auto commit = core::Commits::make(std::nullopt, core::ChangeNumber::before_first(), {}, {});
    auto first = capture.begin(a, a);
    auto independent = capture.begin(b, b);
    first.add(core::Records::root(a, "main"));
    independent.add(core::Records::root(b, "other"));
    require(capture.snapshot().empty(), "staged records escaped");
    require(first.make_durable(commit).durability == engine::Durability::confirmed, "capture was not accepted");
    const auto retained = capture.snapshot();
    independent.make_durable(commit);
    auto abandoned = capture.begin(a, b);
    abandoned.add(core::Records::close(a));
    abandoned.rollback();
    require(capture.snapshot().size() == 2, "aborted attempt became committed");
    require(retained.size() == 1 && retained.front().records.front().wire().root->name == "main", "retained capture changed");
    require(capture.begin(a, b).before() == engine::JournalMark::beginning().next(), "wrong unit mark");
    require(capture.begin(b, a).before() == engine::JournalMark::beginning().next(), "unit marks were mixed");
}
void stale_attempt_cannot_overwrite_or_close_twice() {
    using namespace gyldan;
    const auto id = base::Uuid::parse("00000000-0000-4000-8000-000000000001");
    const auto commit = core::Commits::make(std::nullopt, core::ChangeNumber::before_first(), {}, {});
    engine::CaptureJournal capture;
    auto first = capture.begin(id, id);
    auto stale = capture.begin(id, base::Uuid{});
    first.add(core::Records::root(id, "main"));
    first.make_durable(commit);
    bool rejected = false;
    try { stale.make_durable(commit); } catch (const core::WriterBusy&) { rejected = true; }
    require(rejected && capture.snapshot().size() == 1, "stale attempt overwrote a commit");
    rejected = false;
    try { first.add(core::Records::close(id)); } catch (const core::StateError&) { rejected = true; }
    require(rejected, "closed attempt accepted an operation");
    engine::NoJournal no_journal;
    auto nothing = no_journal.begin(id, id);
    nothing.add(core::Records::root(id, "main"));
    require(nothing.make_durable(commit).durability == engine::Durability::confirmed, "no-journal protocol failed");
}
}
int main() {
    try {
        capture_is_committed_owned_and_unit_local();
        stale_attempt_cannot_overwrite_or_close_twice();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
