// Logical capture only. Native framing and persistence belong to the assembly.
#pragma once
#include <concepts>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>
#include <gyldan/core/records.h>

namespace gyldan::engine {

enum class Durability { confirmed, refused, unknown };
enum class JournalFailure { none, ordinary, io };
enum class JournalPhase { staging, commit };

struct JournalResult {
    Durability durability;
    JournalFailure failure;
    std::exception_ptr cause = {};
    std::exception_ptr cleanup = {};

    static JournalResult confirmed() noexcept {
        return {Durability::confirmed, JournalFailure::none};
    }
};

class JournalError : public std::runtime_error {
    JournalPhase phase_;
    JournalResult result_;
    std::optional<core::Uuid> handle_;
    std::optional<core::Uuid> attempt_;

  public:
    JournalError(JournalPhase phase, JournalResult result,
                 std::optional<core::Uuid> handle = std::nullopt,
                 std::optional<core::Uuid> attempt = std::nullopt)
        : std::runtime_error("journal operation failed"), phase_(phase), result_(std::move(result)),
          handle_(handle), attempt_(attempt) {}

    JournalPhase phase() const noexcept {
        return phase_;
    }

    const JournalResult &result() const noexcept {
        return result_;
    }

    std::optional<core::Uuid> handle_uuid() const noexcept {
        return handle_;
    }

    std::optional<core::Uuid> attempt_uuid() const noexcept {
        return attempt_;
    }

    bool known_noncommit() const noexcept {
        return result_.durability == Durability::refused;
    }

    // Attach the authoritative enclosing operation's diagnostic identity. This
    // never replaces the original failure phase, outcome, cause, or cleanup.
    void set_context(core::Uuid handle, core::Uuid attempt) noexcept {
        handle_ = handle;
        attempt_ = attempt;
    }
};

class JournalMark : public base::TypedNumber<JournalMark, std::uint64_t> {
    using Parent = base::TypedNumber<JournalMark, std::uint64_t>;

  public:
    static constexpr JournalMark beginning() noexcept {
        return JournalMark(0);
    }

    constexpr JournalMark next() const {
        if (this->raw() == std::numeric_limits<std::uint64_t>::max()) {
            throw core::StateError(core::StateFault::number_exhausted);
        }
        return JournalMark(this->raw() + 1);
    }

  private:
    friend struct base::NumberAccess;

    explicit constexpr JournalMark(std::uint64_t value) noexcept : Parent(value) {}

    static constexpr JournalMark from_representation(std::uint64_t value) noexcept {
        return JournalMark(value);
    }
};

struct CoreJournalTraits {
    using uuid_type = core::Uuid;
    using record_type = core::Record;
    using commit_type = core::CommitBody;
    using mark_type = JournalMark;
    using mutex_type = std::mutex;
};

template <class Traits = CoreJournalTraits> struct BasicChangeRecords {
    using uuid_type = typename Traits::uuid_type;
    uuid_type handle;
    uuid_type transaction;
    typename Traits::mark_type before;
    std::vector<typename Traits::record_type> records;
    typename Traits::commit_type commit;
};

using ChangeRecords = BasicChangeRecords<>;

// One collector may receive several unit journals. Marks remain unit-local.
// Snapshotting the collector is an explicit test/capture operation, not a model
// read path. Records own their canonical bytes through Core's document type.
template <class Traits = CoreJournalTraits> class BasicCaptureJournal {
  public:
    using uuid_type = typename Traits::uuid_type;
    using record_type = typename Traits::record_type;
    using commit_type = typename Traits::commit_type;
    using change_type = BasicChangeRecords<Traits>;

  private:
    struct State {
        mutable typename Traits::mutex_type mutex;
        std::map<uuid_type, JournalMark> heads;
        std::vector<change_type> committed;
    };

  public:
    class Attempt {
        friend class BasicCaptureJournal;

        Attempt(std::shared_ptr<State> state, uuid_type handle, uuid_type transaction,
                JournalMark before)
            : state_(std::move(state)), handle_(handle), transaction_(transaction),
              before_(before) {}

      public:
        using mark_type = JournalMark;
        Attempt(const Attempt &) = delete;
        Attempt &operator=(const Attempt &) = delete;

        Attempt(Attempt &&other) noexcept
            : state_(std::move(other.state_)), handle_(other.handle_),
              transaction_(other.transaction_), before_(other.before_),
              records_(std::move(other.records_)), open_(std::exchange(other.open_, false)) {}

        Attempt &operator=(Attempt &&) = delete;

        ~Attempt() {
            rollback();
        }

        JournalMark before() const noexcept {
            return before_;
        }

        base::Bytes publication_bytes() const {
            base::Bytes bytes;
            const auto value = base::NumberAccess::raw(before_);
            for (unsigned count = 8; count != 0; --count) {
                bytes.push_back(static_cast<std::uint8_t>(value >> ((count - 1) * 8)));
            }
            return bytes;
        }

        void add(const record_type &record) {
            add_batch(std::span<const record_type>(&record, 1));
        }

        void add_batch(std::span<const record_type> records) {
            require_open();
            static_assert(std::is_nothrow_copy_constructible_v<record_type>);
            if (records.size() > records_.max_size() - records_.size()) {
                throw std::bad_alloc();
            }
            const auto required = records_.size() + records.size();
            if (required > records_.capacity()) {
                const auto capacity = records_.capacity();
                const auto grown = capacity > records_.max_size() - capacity ? records_.max_size()
                                                                             : capacity + capacity;
                records_.reserve(required > grown ? required : grown);
            }
            records_.insert(records_.end(), records.begin(), records.end());
        }

        JournalResult make_durable(const commit_type &commit) {
            require_open();
            // Prepare the complete owning result without consuming staged data.
            // Resource failure leaves the attempt available for rollback.
            change_type candidate{handle_, transaction_, before_, records_, commit};
            const auto after = before_.next();
            std::lock_guard lock(state_->mutex);
            const auto [head, inserted] = state_->heads.try_emplace(handle_, before_);
            static_cast<void>(inserted);
            if (head->second != before_) {
                throw core::WriterBusy(handle_);
            }
            state_->committed.push_back(std::move(candidate));
            head->second = after;
            open_ = false;
            return JournalResult::confirmed();
        }

        void rollback() noexcept {
            if (open_) {
                records_.clear();
                open_ = false;
            }
        }

      private:
        void require_open() const {
            if (!open_) {
                throw core::StateError(core::StateFault::no_transaction);
            }
        }

        std::shared_ptr<State> state_;
        uuid_type handle_;
        uuid_type transaction_;
        JournalMark before_;
        std::vector<record_type> records_;
        bool open_ = true;
    };

    BasicCaptureJournal() : state_(std::make_shared<State>()) {}

    Attempt begin(uuid_type handle, uuid_type transaction) const {
        std::lock_guard lock(state_->mutex);
        const auto head = state_->heads.find(handle);
        return Attempt(state_, handle, transaction,
                       head == state_->heads.end() ? JournalMark::beginning() : head->second);
    }

    std::vector<change_type> snapshot() const {
        std::lock_guard lock(state_->mutex);
        return state_->committed;
    }

  private:
    std::shared_ptr<State> state_;
};

using CaptureJournal = BasicCaptureJournal<>;

template <class Traits = CoreJournalTraits> class BasicNoJournal {
  public:
    using uuid_type = typename Traits::uuid_type;

    class Attempt {
      public:
        using mark_type = JournalMark;
        Attempt() = default;
        Attempt(const Attempt &) = delete;
        Attempt &operator=(const Attempt &) = delete;

        Attempt(Attempt &&other) noexcept : open_(std::exchange(other.open_, false)) {}

        JournalMark before() const noexcept {
            return JournalMark::beginning();
        }

        base::Bytes publication_bytes() const {
            return {};
        }

        void add(const typename Traits::record_type &) const {
            require_open();
        }

        void add_batch(std::span<const typename Traits::record_type>) const {
            require_open();
        }

        JournalResult make_durable(const typename Traits::commit_type &) {
            require_open();
            open_ = false;
            return JournalResult::confirmed();
        }

        void rollback() noexcept {
            open_ = false;
        }

      private:
        void require_open() const {
            if (!open_) {
                throw core::StateError(core::StateFault::no_transaction);
            }
        }

        bool open_ = true;
    };

    Attempt begin(uuid_type, uuid_type) const {
        return {};
    }
};

using NoJournal = BasicNoJournal<>;

template <class Journal, class Traits = CoreJournalTraits>
concept ChangeJournal =
    requires(Journal &journal, typename Traits::uuid_type handle,
             typename Traits::uuid_type transaction, const typename Traits::record_type &record,
             const typename Traits::commit_type &commit) {
        journal.begin(handle, transaction);
        journal.begin(handle, transaction).before();
        requires requires(decltype(journal.begin(handle, transaction)) &attempt) {
            attempt.add(record);
            attempt.add_batch(std::span<const typename Traits::record_type>(&record, 1));
            { attempt.publication_bytes() } -> std::same_as<base::Bytes>;
            { attempt.make_durable(commit) } -> std::same_as<JournalResult>;
            { attempt.rollback() } noexcept;
        };
    };
static_assert(ChangeJournal<NoJournal>);
static_assert(ChangeJournal<CaptureJournal>);

} // namespace gyldan::engine
