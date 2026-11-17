// Process-private logical deltas: persistent paths pin pending query views.
// These C++ objects never enter the persistent store.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <utility>
#include <vector>
#include <gyldan/base/bytes.h>

namespace gyldan::engine {

template <class Value, class Allocator = std::allocator<Value>> class PendingTrie {
    template <class T>
    using Rebound = typename std::allocator_traits<Allocator>::template rebind_alloc<T>;
    struct Node;
    using Pointer = std::shared_ptr<const Node>;

    struct Edge {
        std::uint8_t digit;
        Pointer node;
    };

    struct Node {
        std::vector<std::uint8_t, Rebound<std::uint8_t>> prefix;
        std::vector<Edge, Rebound<Edge>> children;
        std::shared_ptr<const Value> value;
        // Reused only after this node has its last owner. This permits
        // allocation-free, iterative release of an arbitrarily deep path.
        Pointer retired_next;

        explicit Node(const Allocator &allocator)
            : prefix(std::initializer_list<std::uint8_t>{}, Rebound<std::uint8_t>(allocator)),
              children(std::initializer_list<Edge>{}, Rebound<Edge>(allocator)) {}

        Node(const Node &source, const Allocator &allocator)
            : prefix(source.prefix.begin(), source.prefix.end(), Rebound<std::uint8_t>(allocator)),
              children(source.children.begin(), source.children.end(), Rebound<Edge>(allocator)),
              value(source.value) {}

        static void enqueue(Pointer &owner, Pointer &pending) noexcept {
            if (!owner) {
                return;
            }
            if (owner.use_count() != 1) {
                owner.reset();
                return;
            }
            // Nodes are allocated mutable and exposed as const. A unique
            // owner proves that no retained root can observe this cleanup.
            auto *node = const_cast<Node *>(owner.get());
            node->retired_next = std::move(pending);
            pending = std::move(owner);
        }

        ~Node() noexcept {
            Pointer pending;
            for (auto &child : children) {
                enqueue(child.node, pending);
            }
            while (pending) {
                auto current = std::move(pending);
                auto *node = const_cast<Node *>(current.get());
                pending = std::move(node->retired_next);
                for (auto &child : node->children) {
                    enqueue(child.node, pending);
                }
                node->children.clear();
                // Its descendants are detached, so the nested destructor is
                // empty and recursion depth remains constant.
                current.reset();
            }
        }
    };

    using NodeAllocator = Rebound<Node>;

    struct Step {
        Pointer node;
        std::size_t edge;
    };

    struct Visit {
        const Node *node;
        std::size_t child = 0;
        bool visited = false;
    };

  public:
    PendingTrie() = default;

    explicit PendingTrie(Allocator allocator) : allocator_(std::move(allocator)) {}

    bool empty() const noexcept {
        return !root_;
    }

    const Value *find(base::ByteView key) const noexcept {
        const auto *node = locate(root_.get(), key, false);
        return node && node->value ? node->value.get() : nullptr;
    }

    PendingTrie with(base::ByteView key, Value value) const {
        return changed(key, std::allocate_shared<const Value>(allocator_, std::move(value)));
    }

    PendingTrie without(base::ByteView key) const {
        if (!find(key)) {
            return *this;
        }
        return changed(key, {});
    }

    template <class Visitor> void for_each(Visitor &&visitor) const {
        const auto captured = root_;
        visit(captured.get(), std::forward<Visitor>(visitor));
    }

    template <class Visitor> void for_prefix(base::ByteView prefix, Visitor &&visitor) const {
        const auto captured = root_;
        visit(locate(captured.get(), prefix, true), std::forward<Visitor>(visitor));
    }

  private:
    static auto edge(const Node &node, std::uint8_t digit) noexcept {
        return std::lower_bound(
            node.children.begin(), node.children.end(), digit,
            [](const Edge &child, std::uint8_t value) { return child.digit < value; });
    }

    static const Node *locate(const Node *node, base::ByteView key, bool partial_prefix) noexcept {
        std::size_t at = 0;
        while (node) {
            const auto amount = std::min(node->prefix.size(), key.size() - at);
            for (std::size_t index = 0; index < amount; ++index) {
                if (node->prefix[index] != key[at + index]) {
                    return nullptr;
                }
            }
            at += amount;
            if (amount != node->prefix.size()) {
                return partial_prefix ? node : nullptr;
            }
            if (at == key.size()) {
                return node;
            }
            const auto digit = key[at++];
            const auto child = edge(*node, digit);
            if (child == node->children.end() || child->digit != digit) {
                return nullptr;
            }
            node = child->node.get();
        }
        return nullptr;
    }

    std::shared_ptr<Node> make(base::ByteView prefix, std::shared_ptr<const Value> value) const {
        auto node = std::allocate_shared<Node>(NodeAllocator(allocator_), allocator_);
        node->prefix.assign(prefix.begin(), prefix.end());
        node->value = std::move(value);
        return node;
    }

    std::shared_ptr<Node> copy(const Pointer &source) const {
        return std::allocate_shared<Node>(NodeAllocator(allocator_), *source, allocator_);
    }

    static Pointer retain(std::shared_ptr<Node> node) noexcept {
        return node->value || !node->children.empty() ? std::move(node) : nullptr;
    }

    PendingTrie changed(base::ByteView key, std::shared_ptr<const Value> value) const {
        std::vector<Step, Rebound<Step>> path(std::size_t{0}, Rebound<Step>(allocator_));
        auto current = root_;
        std::size_t at = 0;
        Pointer rebuilt;
        while (current) {
            std::size_t matched = 0;
            while (matched < current->prefix.size() && at + matched < key.size() &&
                   current->prefix[matched] == key[at + matched]) {
                ++matched;
            }
            if (matched != current->prefix.size()) {
                auto parent = make(base::ByteView(current->prefix.data(), matched), {});
                auto old = copy(current);
                const auto old_digit = old->prefix[matched];
                old->prefix.erase(old->prefix.begin(),
                                  old->prefix.begin() + static_cast<std::ptrdiff_t>(matched + 1));
                parent->children.push_back({old_digit, std::move(old)});
                if (at + matched == key.size()) {
                    parent->value = std::move(value);
                } else {
                    const auto digit = key[at + matched];
                    auto added = make(key.subspan(at + matched + 1), std::move(value));
                    const auto position = edge(*parent, digit) - parent->children.begin();
                    parent->children.insert(parent->children.begin() + position,
                                            {digit, std::move(added)});
                }
                rebuilt = std::move(parent);
                break;
            }
            at += matched;
            if (at == key.size()) {
                auto node = copy(current);
                node->value = std::move(value);
                rebuilt = retain(std::move(node));
                break;
            }
            const auto digit = key[at++];
            const auto child = edge(*current, digit);
            const auto position = static_cast<std::size_t>(child - current->children.begin());
            if (child == current->children.end() || child->digit != digit) {
                auto node = copy(current);
                auto added = make(key.subspan(at), std::move(value));
                node->children.insert(node->children.begin() +
                                          static_cast<std::ptrdiff_t>(position),
                                      {digit, std::move(added)});
                rebuilt = std::move(node);
                break;
            }
            path.push_back({current, position});
            current = child->node;
        }
        if (!current) {
            rebuilt = make(key, std::move(value));
        }
        while (!path.empty()) {
            auto step = std::move(path.back());
            path.pop_back();
            auto parent = copy(step.node);
            if (rebuilt) {
                parent->children[step.edge].node = std::move(rebuilt);
            } else {
                parent->children.erase(parent->children.begin() +
                                       static_cast<std::ptrdiff_t>(step.edge));
            }
            rebuilt = retain(std::move(parent));
        }
        PendingTrie result(allocator_);
        result.root_ = std::move(rebuilt);
        return result;
    }

    template <class Visitor> void visit(const Node *root, Visitor &&visitor) const {
        if (!root) {
            return;
        }
        std::vector<Visit, Rebound<Visit>> stack(std::size_t{0}, Rebound<Visit>(allocator_));
        stack.push_back({root});
        while (!stack.empty()) {
            auto &position = stack.back();
            if (!position.visited) {
                position.visited = true;
                if (position.node->value) {
                    visitor(*position.node->value);
                }
            }
            if (position.child == position.node->children.size()) {
                stack.pop_back();
            } else {
                stack.push_back({position.node->children[position.child++].node.get()});
            }
        }
    }

    Allocator allocator_{};
    Pointer root_;
};

} // namespace gyldan::engine
