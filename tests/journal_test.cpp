#include <exception>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <gyldan/engine/journal.h>

namespace {
void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void capture_is_committed_owned_and_unit_local() {
    using namespace gyldan;
    const auto a = base::Uuid::parse("00000000-0000-4000-8000-000000000001");
    const auto b = base::Uuid::parse("00000000-0000-4000-8000-000000000002");
    engine::CaptureJournal capture;
    const auto commit =
        core::Commits::make(std::nullopt, core::ChangeNumber::before_first(), {}, {});
    auto first = capture.begin(a, a);
    auto independent = capture.begin(b, b);
    first.add(core::Records::root(a, "main"));
    independent.add(core::Records::root(b, "other"));
    require(capture.snapshot().empty(), "staged records escaped");
    require(first.make_durable(commit).durability == engine::Durability::confirmed,
            "capture was not accepted");
    const auto retained = capture.snapshot();
    independent.make_durable(commit);
    auto abandoned = capture.begin(a, b);
    abandoned.add(core::Records::close(a));
    abandoned.rollback();
    require(capture.snapshot().size() == 2, "aborted attempt became committed");
    require(retained.size() == 1 && retained.front().records.front().wire().root->name == "main",
            "retained capture changed");
    require(capture.begin(a, b).before() == engine::JournalMark::beginning().next(),
            "wrong unit mark");
    require(capture.begin(b, a).before() == engine::JournalMark::beginning().next(),
            "unit marks were mixed");
}

void stale_attempt_cannot_overwrite_or_close_twice() {
    using namespace gyldan;
    const auto id = base::Uuid::parse("00000000-0000-4000-8000-000000000001");
    const auto commit =
        core::Commits::make(std::nullopt, core::ChangeNumber::before_first(), {}, {});
    engine::CaptureJournal capture;
    auto first = capture.begin(id, id);
    auto stale = capture.begin(id, base::Uuid{});
    first.add(core::Records::root(id, "main"));
    first.make_durable(commit);
    bool rejected = false;
    try {
        stale.make_durable(commit);
    } catch (const core::WriterBusy &) {
        rejected = true;
    }
    require(rejected && capture.snapshot().size() == 1, "stale attempt overwrote a commit");
    rejected = false;
    try {
        first.add(core::Records::close(id));
    } catch (const core::StateError &) {
        rejected = true;
    }
    require(rejected, "closed attempt accepted an operation");
    engine::NoJournal no_journal;
    auto nothing = no_journal.begin(id, id);
    nothing.add(core::Records::root(id, "main"));
    require(nothing.make_durable(commit).durability == engine::Durability::confirmed,
            "no-journal protocol failed");
}

void diagnostic_context_preserves_the_original_failure() {
    using namespace gyldan;
    const auto handle = core::Uuid::parse("00000000-0000-4000-8000-000000000011");
    const auto attempt = core::Uuid::parse("00000000-0000-4000-8000-000000000012");
    const auto cause = std::make_exception_ptr(std::runtime_error("original staging failure"));
    const auto cleanup = std::make_exception_ptr(std::logic_error("original cleanup failure"));
    engine::JournalError failure(
        engine::JournalPhase::staging,
        {engine::Durability::refused, engine::JournalFailure::io, cause, cleanup});
    static_assert(noexcept(failure.set_context(handle, attempt)));
    static_assert(noexcept(failure.handle_uuid()) && noexcept(failure.attempt_uuid()) &&
                  noexcept(failure.known_noncommit()));
    require(!failure.handle_uuid() && !failure.attempt_uuid(),
            "legacy constructor invented journal context");
    require(failure.known_noncommit(), "known journal refusal was not reported as a noncommit");
    failure.set_context(handle, attempt);
    require(failure.handle_uuid() == handle && failure.attempt_uuid() == attempt,
            "journal context was not attached");
    failure.set_context(attempt, handle);
    require(failure.handle_uuid() == attempt && failure.attempt_uuid() == handle,
            "enclosing context did not override prior diagnostics");
    require(failure.phase() == engine::JournalPhase::staging &&
                failure.result().durability == engine::Durability::refused &&
                failure.result().failure == engine::JournalFailure::io &&
                failure.result().cause == cause && failure.result().cleanup == cleanup &&
                std::string_view(failure.what()) == "journal operation failed",
            "attaching context changed the original journal failure");
    bool retained_cause = false, retained_cleanup = false;
    try {
        std::rethrow_exception(failure.result().cause);
    } catch (const std::runtime_error &error) {
        retained_cause = std::string_view(error.what()) == "original staging failure";
    }
    try {
        std::rethrow_exception(failure.result().cleanup);
    } catch (const std::logic_error &error) {
        retained_cleanup = std::string_view(error.what()) == "original cleanup failure";
    }
    require(retained_cause && retained_cleanup,
            "journal failure lost its original exception objects");
    const engine::JournalError unknown(
        engine::JournalPhase::commit,
        {engine::Durability::unknown, engine::JournalFailure::ordinary, cause, cleanup}, handle,
        attempt);
    require(unknown.handle_uuid() == handle && unknown.attempt_uuid() == attempt &&
                !unknown.known_noncommit(),
            "context constructor or unknown-outcome reporting is incorrect");
    const engine::JournalError confirmed(engine::JournalPhase::commit,
                                         engine::JournalResult::confirmed());
    require(!confirmed.known_noncommit(), "confirmed outcome was reported as a noncommit");
}
} // namespace

int main() {
    try {
        capture_is_committed_owned_and_unit_local();
        stale_attempt_cannot_overwrite_or_close_twice();
        diagnostic_context_preserves_the_original_failure();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
