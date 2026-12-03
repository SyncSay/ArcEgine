#ifndef ARC_GRAPH_HPP
#define ARC_GRAPH_HPP

#include "arc.hpp"
#include <algorithm>
#include <type_traits>
#include <utility>
#include <vector>
#include <atomic>
#include <thread>
#include <chrono>

// ═════════════════════════════════════════════════════════════
// Node types
// ═════════════════════════════════════════════════════════════
struct BaseNode {
    static constexpr int ID = 0;
};

template <typename Derived, typename Parent = BaseNode>
struct Node : public Parent {
    static constexpr int ID = Parent::ID + 1;
};

template <typename Derived, typename CommonParent, typename... Branches>
struct JoinNode : public CommonParent {
    static constexpr int ID = std::max({Branches::ID...}) + 1;

    static_assert(sizeof...(Branches) >= 2,
                  "JoinNode требует минимум две входящие ветки");
    static_assert((std::is_base_of_v<CommonParent, Branches> && ...),
                  "Все ветки обязаны иметь общего предка CommonParent");
};

// ═════════════════════════════════════════════════════════════
// Реестр арен: по одной HotArena<T> на каждый тип ноды
// ═════════════════════════════════════════════════════════════
template <typename T>
HotArena<T>& node_arena() {
    static HotArena<T> arena;
    return arena;
}

// ═════════════════════════════════════════════════════════════
// Pooled<T>: RAII-хендл в арену ноды T
// ═════════════════════════════════════════════════════════════
template <typename Node>
class Pooled {
    using Arena  = HotArena<Node>;
    using Handle = typename Arena::Handle;
    Handle h_{};

public:
    Pooled() = default;
    explicit Pooled(Handle h) noexcept : h_(h) {}

    Pooled(const Pooled& o) noexcept : h_(o.h_) {
        if (h_) node_arena<Node>().ref(h_);
    }
    Pooled(Pooled&& o) noexcept : h_(o.h_) { o.h_ = Handle{}; }

    Pooled& operator=(Pooled o) noexcept { std::swap(h_, o.h_); return *this; }

    ~Pooled() { if (h_) node_arena<Node>().unref(h_); }

    Node* get() const noexcept { return node_arena<Node>().get(h_); }
    Node* get_unchecked() const noexcept { return &node_arena<Node>().at_unchecked(h_); }

    Node& operator*()  const noexcept { return *get(); }
    Node* operator->() const noexcept { return  get(); }

    explicit operator bool() const noexcept { return bool(h_); }
    Handle handle() const noexcept { return h_; }
};

template <typename T> struct is_pooled : std::false_type {};
template <typename T> struct is_pooled<Pooled<T>> : std::true_type {};

template <typename T>
struct is_node_or_pooled
    : std::integral_constant<bool,
        std::is_base_of_v<BaseNode, std::decay_t<T>>
        || is_pooled<std::decay_t<T>>::value> {};

template <typename T, typename... Args>
Pooled<T> make_pooled(Args&&... args) {
    return Pooled<T>{ node_arena<T>().create(std::forward<Args>(args)...) };
}


template <typename Node>
class PersistentPooled {
    using Arena  = HotArena<Node>;
    using Handle = typename Arena::Handle;
    Handle h_{};
    Node*  ptr_ = nullptr;

public:
    PersistentPooled() = default;

    explicit PersistentPooled(Handle h) noexcept : h_(h) {
        if (h_) ptr_ = node_arena<Node>().get(h_);  // один раз
    }

    PersistentPooled(const PersistentPooled& o) noexcept
        : h_(o.h_), ptr_(o.ptr_)
    {
        if (h_) node_arena<Node>().ref(h_);
    }

    PersistentPooled(PersistentPooled&& o) noexcept
        : h_(o.h_), ptr_(o.ptr_)
    {
        o.h_   = Handle{};
        o.ptr_ = nullptr;
    }

    PersistentPooled& operator=(PersistentPooled o) noexcept {
        std::swap(h_, o.h_);
        std::swap(ptr_, o.ptr_);
        return *this;
    }

    ~PersistentPooled() { if (h_) node_arena<Node>().unref(h_); }

    Node* get() const noexcept { return ptr_; }
    Node& operator*()  const noexcept { return *ptr_; }
    Node* operator->() const noexcept { return  ptr_; }

    explicit operator bool() const noexcept { return ptr_ != nullptr; }
    Handle handle() const noexcept { return h_; }
};

template <typename T, typename... Args>
PersistentPooled<T> make_persistent_pooled(Args&&... args) {
    return PersistentPooled<T>{
        node_arena<T>().create(std::forward<Args>(args)...)
    };
}
// ═════════════════════════════════════════════════════════════
// Edge
// ═════════════════════════════════════════════════════════════
template <typename Func>
struct Edge {
    Func transform;

    template <typename FromNode>
    auto operator()(Pooled<FromNode> from) const {
        static_assert(std::is_base_of_v<BaseNode, FromNode>,
                      "Edge: FromNode должен наследовать BaseNode");
        using ToNode = std::invoke_result_t<const Func&, FromNode&>;
        static_assert(std::is_base_of_v<FromNode, ToNode>,
                      "Ребро должно порождать ноду, унаследованную от входящей");
        static_assert(ToNode::ID == FromNode::ID + 1,
                      "Ребро нарушает порядок уровней (ID должен увеличиться на 1)");

        ToNode value = transform(*from);
        return make_pooled<ToNode>(std::move(value));
    }

    template <typename FromNode>
    requires (std::is_base_of_v<BaseNode, std::decay_t<FromNode>>
              && !is_pooled<std::decay_t<FromNode>>::value)
    auto operator()(FromNode&& from) const {
        using CleanFrom = std::decay_t<FromNode>;
        using ToNode    = std::invoke_result_t<const Func&, FromNode>;
        static_assert(std::is_base_of_v<CleanFrom, ToNode>,
                      "Ребро должно порождать ноду, унаследованную от входящей");
        static_assert(ToNode::ID == CleanFrom::ID + 1,
                      "Ребро нарушает порядок уровней (ID должен увеличиться на 1)");

        ToNode value = transform(std::forward<FromNode>(from));
        return make_pooled<ToNode>(std::move(value));
    }
};

template <typename Func> Edge(Func) -> Edge<Func>;

template <typename FromNode, typename Func>
requires is_node_or_pooled<FromNode>::value
auto operator|(FromNode&& node, const Edge<Func>& edge) {
    return edge(std::forward<FromNode>(node));
}

// ═════════════════════════════════════════════════════════════
// JoinEdge
// ═════════════════════════════════════════════════════════════
template <typename Func>
struct JoinEdge {
    Func merge;

    template <typename... BranchNodes>
    requires (std::is_base_of_v<BaseNode, BranchNodes> && ...)
    auto operator()(Pooled<BranchNodes>... branches) const {
        using ToNode = std::invoke_result_t<const Func&, BranchNodes&...>;

        static_assert(std::is_base_of_v<BaseNode, ToNode>,
                      "JoinEdge должно возвращать корректную ноду графа");
        static_assert(ToNode::ID == std::max({BranchNodes::ID...}) + 1,
                      "ID целевой ноды не совпадает с максимальным ID входящих веток + 1");

        ToNode value = merge(*branches...);
        return make_pooled<ToNode>(std::move(value));
    }
};

template <typename Func> JoinEdge(Func) -> JoinEdge<Func>;

// ═════════════════════════════════════════════════════════════
// GraphReclaimer: фоновый поток на каждый тип ноды
// ═════════════════════════════════════════════════════════════
class GraphReclaimer {
    std::atomic<bool> stop_{false};
    std::vector<std::thread> threads_;

public:
    template <typename... Nodes>
    void start() {
        (threads_.emplace_back([this] {
            auto& arena = node_arena<Nodes>();
            using namespace std::chrono_literals;
            while (!stop_.load(std::memory_order_relaxed)) {
                if (arena.drain_background() == 0)
                    std::this_thread::sleep_for(100us);
            }
            arena.drain_background();
        }), ...);
    }

    void stop() {
        stop_.store(true, std::memory_order_relaxed);
        for (auto& t : threads_) if (t.joinable()) t.join();
        threads_.clear();
    }
    ~GraphReclaimer() { stop(); }
};

#endif // ARC_GRAPH_HPP