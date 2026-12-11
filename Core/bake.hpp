#ifndef BAKE_HPP
#define BAKE_HPP

#include "arc_core.hpp"
#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <typeindex>
#include <vector>

namespace bake {

using DestroyFn = void (*)(void*) noexcept;
// kernel возвращает false при ошибке; out при этом НЕ тронут.
using KernelFn  = bool (*)(void* out, void* const* ins, void* ctx, DestroyFn destroy_prev) noexcept;
using CopyOutFn = bool (*)(void* dst, const void* src) noexcept;

template <class T> struct NodeId {
    uint32_t id = arc::kInvalid;
    using type = T;
    explicit operator bool() const noexcept { return id != arc::kInvalid; }
};

namespace detail {

// [FIX] const F&: функтор узла обязан быть чистым (план разделяется между Executor'ами)
template <class To, class F, class... Froms>
inline To invoke_erased(const F& self, void* const* ins) {
    return [&]<size_t... Is>(std::index_sequence<Is...>) -> To {
        return self(*static_cast<const Froms*>(ins[Is])...);
    }(std::index_sequence_for<Froms...>{});
}

template <class To> DestroyFn make_destroy() {
    if constexpr (std::is_trivially_destructible_v<To>) return nullptr;
    else return +[](void* p) noexcept { static_cast<To*>(p)->~To(); };
}

// Инстанцируется ТОЛЬКО в mark_output — move-only промежуточные узлы легальны.
template <class To> CopyOutFn make_copy_out() {
    if constexpr (std::is_trivially_copyable_v<To>)
        return +[](void* d, const void* s) noexcept -> bool { std::memcpy(d, s, sizeof(To)); return true; };
    else {
        static_assert(std::is_copy_assignable_v<To>, "нетривиальный output: copy-assignable");
        return +[](void* d, const void* s) noexcept -> bool {
            try { *static_cast<To*>(d) = *static_cast<const To*>(s); return true; }
            catch (...) { return false; }
        };
    }
}

template <class T, class... Fs> struct LastType;
template <class T> struct LastType<T> { using type = std::decay_t<T>; };
template <class T, class F, class... R>
struct LastType<T, F, R...> : LastType<std::invoke_result_t<const F&, T>, R...> {};

template <size_t I, size_t N> struct ChainRunner {
    template <class Tup, class V> static auto run(const Tup& fs, V&& v) {
        return ChainRunner<I+1, N>::run(fs, std::get<I>(fs)(std::forward<V>(v)));
    }
};
template <size_t N> struct ChainRunner<N, N> {
    template <class Tup, class V> static auto run(const Tup&, V&& v) -> std::decay_t<V> {
        return std::forward<V>(v);
    }
};

} // namespace detail

struct CompiledNode {
    std::type_index type{typeid(void)};
    std::vector<std::type_index> input_types;
    uint32_t  size = 0, align = 1;
    KernelFn  kernel  = nullptr;
    DestroyFn destroy = nullptr;
    CopyOutFn copy_out = nullptr;      // заполняется в mark_output
    std::vector<uint32_t> parents;
    std::shared_ptr<void> ctx;
    std::string label;
    arc::Policy policy{};
    bool external = false;
};

class GraphBuilder {
    std::vector<CompiledNode> nodes_;
    std::vector<uint32_t>     outputs_;
public:
    uint32_t add_erased(CompiledNode n) {
        for (uint32_t p : n.parents)
            if (p >= nodes_.size()) throw std::invalid_argument("bake: родитель не зарегистрирован (DAG)");
        if (n.input_types.size() != n.parents.size())
            throw std::invalid_argument("bake: input_types.size != parents.size");
        for (size_t i = 0; i < n.parents.size(); ++i)
            if (nodes_[n.parents[i]].type != n.input_types[i])
                throw std::invalid_argument("bake: тип родителя не совпадает: " + n.label);
        // [FIX] runtime-щит: раньше nullptr-кернел / size=0 / кривой align проходили и роняли run()
        if (n.size == 0)
            throw std::invalid_argument("bake: size == 0: " + n.label);
        if (n.align == 0 || (n.align & (n.align - 1)) != 0)
            throw std::invalid_argument("bake: align не степень двойки: " + n.label);
        if (!n.external && !n.kernel)
            throw std::invalid_argument("bake: kernel == nullptr: " + n.label);
        nodes_.push_back(std::move(n));
        return uint32_t(nodes_.size() - 1);
    }

    template <class T> NodeId<T> add_root(std::string_view label = {}) {
        CompiledNode n;
        n.type = std::type_index(typeid(T));
        n.size = sizeof(T); n.align = alignof(T);
        n.destroy  = detail::make_destroy<T>();
        n.external = true;
        n.label = label.empty() ? std::string(arc::type_name<T>()) : std::string(label);
        return NodeId<T>{ add_erased(std::move(n)) };
    }

    template <class To, class F, class... Froms>
    NodeId<To> add(std::string_view label, F f, NodeId<Froms>... ps) {
        static_assert(std::is_nothrow_move_constructible_v<To>, "To: nothrow-move (exception-safety слота)");
        static_assert(std::is_nothrow_destructible_v<To>,       "To: nothrow-dtor");
        CompiledNode n;
        n.type = std::type_index(typeid(To));
        n.size = sizeof(To); n.align = alignof(To);
        n.destroy = detail::make_destroy<To>();
        n.ctx     = std::make_shared<F>(std::move(f));
        n.label   = label.empty() ? std::string(arc::type_name<To>()) : std::string(label);
        n.parents = { ps.id... };
        n.input_types.assign({ std::type_index(typeid(Froms))... });

        // temp -> destroy_prev -> move. Падение возможно ТОЛЬКО до dt(out).
        n.kernel = +[](void* out, void* const* ins, void* ctx, DestroyFn dt) noexcept -> bool {
            try {
                To tmp = detail::invoke_erased<To, F, Froms...>(*static_cast<const F*>(ctx), ins);
                if (dt) dt(out);
                ::new (static_cast<void*>(out)) To(std::move(tmp));
                return true;
            } catch (...) { return false; }
        };
        return NodeId<To>{ add_erased(std::move(n)) };
    }

    template <class Root, class... Fs>
    NodeId<typename detail::LastType<const Root&, Fs...>::type>
    add_chain(std::string_view label, NodeId<Root> root, Fs... fs) {
        static_assert(sizeof...(Fs) > 0);
        using Last = typename detail::LastType<const Root&, Fs...>::type;
        return add<Last>(label,
            [tup = std::make_tuple(std::move(fs)...)](const Root& r) -> Last {
                return detail::ChainRunner<0, sizeof...(Fs)>::run(tup, r);
            }, root);
    }

    template <class To, class E, class... Froms>
    NodeId<To> add_edge_as(std::string_view label, const E& e, NodeId<Froms>... ps) {
        static_assert(arc::is_edge_v<E>, "ожидается arc::Edge");
        static_assert(E::policy.space == arc::Space::Host,
                      "reference executor host-only; device-рёбра идут в stdexec/GPU backend");
        auto n = add<To>(label,
            [e](const Froms&... ins) -> To { return arc::take(arc::drain_lazy(e(ins...))); },
            ps...);
        nodes_[n.id].policy = E::policy;
        return n;
    }

    template <class E, class... Froms>
    auto add_edge(std::string_view label, const E& e, NodeId<Froms>... ps)
        -> NodeId<arc::drained_t<typename arc::fn_traits<typename std::decay_t<E>::fn_type>::ret>>
    {
        using Tr = arc::fn_traits<typename std::decay_t<E>::fn_type>;
        using To = arc::drained_t<typename Tr::ret>;
        return add_edge_as<To>(label, e, ps...);
    }

    // [FIX] copy_out создаётся ЗДЕСЬ, а не в add(): move-only можно ставить промежуточным узлом.
    template <class T> void mark_output(NodeId<T> n) {
        if (n.id >= nodes_.size()) throw std::invalid_argument("bake: mark_output вне диапазона");
        if constexpr (!std::is_void_v<T>) nodes_[n.id].copy_out = detail::make_copy_out<T>();
        outputs_.push_back(n.id);
    }

    const std::vector<CompiledNode>& nodes()   const noexcept { return nodes_; }
    const std::vector<uint32_t>&     outputs() const noexcept { return outputs_; }
};

struct ExecutionPlan {
    struct NodeExec {
        KernelFn  kernel; void* ctx;
        uint32_t  first_input, num_inputs, out_slot, depth;
        DestroyFn destroy_prev;
        DestroyFn destroy;          // [FIX] деструктор СОБСТВЕННОГО типа узла
        uint32_t  original_id;      // [FIX] id в исходном GraphBuilder (отладка)
        arc::Policy policy;
        std::string label;
    };
    struct InputRef  { uint32_t index; uint32_t external; };
    struct OutputRef { uint32_t original_id, slot, root; CopyOutFn copy; std::type_index type; };
    struct Level     { uint32_t first, count; };

    std::vector<NodeExec>  nodes;
    std::vector<InputRef>  inputs;
    std::vector<OutputRef> outputs;
    std::vector<uint32_t>  slot_offsets, slot_sizes;
    std::vector<DestroyFn> slot_dtor;   // подсказка (последний occupant); для cleanup НЕ используется
    std::vector<uint32_t>  root_ids;
    std::vector<std::type_index> root_types;
    std::vector<int32_t>   root_index_of;
    std::vector<Level>     levels;
    std::vector<std::vector<uint32_t>> node_deps;
    uint32_t scratch_size = 0, scratch_alignment = 1;
    std::vector<std::shared_ptr<void>> contexts;
};

namespace detail {

struct Graph {
    const GraphBuilder* gb = nullptr;
    uint32_t n = 0, num_reachable = 0;
    std::vector<uint8_t>  reachable, is_output;
    std::vector<uint32_t> topo, depth, consumer_count, root_ids;
    std::vector<int32_t>  root_index_of;
    std::vector<std::vector<uint32_t>> consumers;
};

inline Graph prepare(const GraphBuilder& gb) {
    const auto& src = gb.nodes();
    if (src.empty())          throw std::invalid_argument("bake: пустой граф");
    if (gb.outputs().empty()) throw std::invalid_argument("bake: нет выходов");

    Graph g; g.gb = &gb;
    const uint32_t N = uint32_t(src.size());
    g.n = N;
    g.reachable.assign(N, 0); g.is_output.assign(N, 0);

    for (uint32_t o : gb.outputs()) {
        if (o >= N) throw std::invalid_argument("bake: output вне диапазона");
        // [FIX] erased-узел без copy_out ловим здесь, а не разыменованием nullptr в run()
        if (!src[o].copy_out) throw std::invalid_argument("bake: у выхода нет copy_out: " + src[o].label);
        g.is_output[o] = 1;
    }

    std::vector<uint32_t> st(gb.outputs().begin(), gb.outputs().end());
    while (!st.empty()) {
        uint32_t id = st.back(); st.pop_back();
        if (g.reachable[id]) continue;
        g.reachable[id] = 1; ++g.num_reachable;
        for (uint32_t p : src[id].parents) st.push_back(p);
    }

    std::vector<uint32_t> indeg(N, 0);
    g.consumers.assign(N, {});
    for (uint32_t i = 0; i < N; ++i) if (g.reachable[i])
        for (uint32_t p : src[i].parents) { g.consumers[p].push_back(i); ++indeg[i]; }

    g.depth.assign(N, 0);
    std::vector<uint32_t> q;
    for (uint32_t i = 0; i < N; ++i) if (g.reachable[i] && indeg[i] == 0) q.push_back(i);
    for (size_t h = 0; h < q.size(); ++h) {
        uint32_t i = q[h]; g.topo.push_back(i);
        for (uint32_t c : g.consumers[i]) {
            g.depth[c] = std::max(g.depth[c], g.depth[i] + 1);
            if (--indeg[c] == 0) q.push_back(c);
        }
    }
    if (g.topo.size() != g.num_reachable) throw std::invalid_argument("bake: цикл в графе");

    std::stable_sort(g.topo.begin(), g.topo.end(),
                     [&](uint32_t a, uint32_t b) { return g.depth[a] < g.depth[b]; });

    g.consumer_count.assign(N, 0);
    for (uint32_t i = 0; i < N; ++i) if (g.reachable[i])
        for (uint32_t p : src[i].parents) ++g.consumer_count[p];
    for (uint32_t o : gb.outputs()) ++g.consumer_count[o];   // выход держит слот живым

    g.root_index_of.assign(N, -1);
    for (uint32_t i : g.topo) if (src[i].external) {
        g.root_index_of[i] = int32_t(g.root_ids.size());
        g.root_ids.push_back(i);
    }
    return g;
}

inline ExecutionPlan compile(const Graph& g) {
    const auto& src   = g.gb->nodes();
    const auto& order = g.topo;
    const uint32_t N  = g.n;

    ExecutionPlan p;
    p.root_ids      = g.root_ids;
    p.root_index_of = g.root_index_of;
    for (uint32_t r : g.root_ids) p.root_types.push_back(src[r].type);

    std::vector<uint32_t> node_to_slot(N, arc::kInvalid);
    std::vector<DestroyFn> destroy_prev(order.size(), nullptr), slot_dtor;
    struct S { uint32_t size, align; };
    std::vector<S> slots;
    std::vector<uint32_t> free_ready, free_pending;
    auto counts = g.consumer_count;
    uint32_t cur_depth = 0;

    for (size_t k = 0; k < order.size(); ++k) {
        uint32_t i = order[k];
        if (src[i].external) continue;
        uint32_t d = g.depth[i];
        if (d != cur_depth) {
            cur_depth = d;
            free_ready.insert(free_ready.end(), free_pending.begin(), free_pending.end());
            free_pending.clear();
        }
        for (uint32_t par : src[i].parents)
            if (--counts[par] == 0 && node_to_slot[par] != arc::kInvalid)
                free_pending.push_back(node_to_slot[par]);

        uint32_t s;
        if (!free_ready.empty()) {
            s = free_ready.back(); free_ready.pop_back();
            slots[s].size  = std::max(slots[s].size,  src[i].size);
            slots[s].align = std::max(slots[s].align, src[i].align);
        } else {
            s = uint32_t(slots.size());
            slots.push_back({src[i].size, src[i].align});
            slot_dtor.push_back(nullptr);
        }
        node_to_slot[i] = s;
        destroy_prev[k] = slot_dtor[s];
        slot_dtor[s]    = src[i].destroy;
    }

    std::vector<uint32_t> so(slots.size());
    for (uint32_t i = 0; i < uint32_t(so.size()); ++i) so[i] = i;
    std::sort(so.begin(), so.end(), [&](uint32_t a, uint32_t b) { return slots[a].align > slots[b].align; });

    // [FIX] size_t вместо uint32: тихое переполнение раскладки на больших графах
    size_t off = 0; uint32_t ma = 1;
    p.slot_offsets.resize(slots.size());
    for (uint32_t s : so) {
        const size_t a = slots[s].align;
        off = arc::detail::align_up(off, a);
        if (off + slots[s].size > size_t(arc::kInvalid))
            throw std::invalid_argument("bake: scratch > 4 GiB");
        p.slot_offsets[s] = uint32_t(off);
        off += slots[s].size;
        ma = std::max(ma, slots[s].align);
    }
    const size_t total = arc::detail::align_up(off, ma);
    if (total > size_t(arc::kInvalid)) throw std::invalid_argument("bake: scratch > 4 GiB");
    p.scratch_size      = uint32_t(total);
    p.scratch_alignment = ma;

    for (const auto& s : slots) p.slot_sizes.push_back(s.size);
    p.slot_dtor = std::move(slot_dtor);

    std::vector<int32_t> exec_index(N, -1);
    for (size_t k = 0; k < order.size(); ++k) {
        uint32_t i = order[k];
        if (src[i].external) continue;
        ExecutionPlan::NodeExec e{};
        e.kernel = src[i].kernel; e.ctx = src[i].ctx.get();
        e.first_input = uint32_t(p.inputs.size());
        e.num_inputs  = uint32_t(src[i].parents.size());
        e.out_slot = node_to_slot[i]; e.destroy_prev = destroy_prev[k];
        e.destroy = src[i].destroy; e.original_id = i;
        e.depth = g.depth[i]; e.policy = src[i].policy; e.label = src[i].label;
        for (uint32_t par : src[i].parents) {
            if (src[par].external) p.inputs.push_back({uint32_t(g.root_index_of[par]), 1});
            else                   p.inputs.push_back({node_to_slot[par], 0});
        }
        exec_index[i] = int32_t(p.nodes.size());
        p.nodes.push_back(std::move(e));
        p.contexts.push_back(src[i].ctx);
    }

    p.node_deps.resize(p.nodes.size());
    for (size_t k = 0; k < order.size(); ++k) {
        uint32_t i = order[k];
        if (src[i].external) continue;
        for (uint32_t par : src[i].parents)
            if (exec_index[par] >= 0)
                p.node_deps[exec_index[i]].push_back(uint32_t(exec_index[par]));
    }

    for (uint32_t o : g.gb->outputs()) {
        ExecutionPlan::OutputRef r{ o, arc::kInvalid, arc::kInvalid, src[o].copy_out, src[o].type };
        if (src[o].external) r.root = uint32_t(g.root_index_of[o]);
        else                 r.slot = node_to_slot[o];
        p.outputs.push_back(r);
    }

    for (size_t k = 0; k < p.nodes.size();) {
        size_t j = k; uint32_t d = p.nodes[k].depth;
        while (j < p.nodes.size() && p.nodes[j].depth == d) ++j;
        p.levels.push_back({uint32_t(k), uint32_t(j - k)});
        k = j;
    }
    return p;
}

} // namespace detail

inline ExecutionPlan bake(const GraphBuilder& gb) { return detail::compile(detail::prepare(gb)); }

// ═══ Executor: референсный синхронный backend ═══
class Executor {
public:
    struct Status {
        bool ok = false;
        size_t node = size_t(-1);
        const char* what = nullptr;
        uint32_t id = arc::kInvalid;      // [FIX] исходный id узла
        explicit operator bool() const noexcept { return ok; }
    };

    explicit Executor(ExecutionPlan plan) : plan_(std::move(plan)) {
        const uint32_t al = std::max(plan_.scratch_alignment, uint32_t(alignof(std::max_align_t)));
        storage_.reset(new std::byte[size_t(plan_.scratch_size) + al + 1]);
        auto a = reinterpret_cast<std::uintptr_t>(storage_.get());
        scratch_ = reinterpret_cast<std::byte*>((a + al - 1) & ~std::uintptr_t(al - 1));

        ins_buf_.assign(plan_.inputs.size(), nullptr);
        root_sites_.resize(plan_.root_ids.size());
        root_ptrs_.assign(plan_.root_ids.size(), nullptr);
        roots_bound_.assign(plan_.root_ids.size(), 0);
        for (size_t i = 0; i < plan_.inputs.size(); ++i) {
            const auto& r = plan_.inputs[i];
            if (r.external) root_sites_[r.index].push_back(uint32_t(i));
            else            ins_buf_[i] = scratch_ + plan_.slot_offsets[r.index];
        }
        out_ptrs_.resize(plan_.nodes.size());
        for (size_t k = 0; k < plan_.nodes.size(); ++k)
            out_ptrs_[k] = scratch_ + plan_.slot_offsets[plan_.nodes[k].out_slot];

        out_dst_.assign(plan_.outputs.size(), nullptr);
        slot_live_.assign(plan_.slot_offsets.size(), 0);
        slot_cur_.assign(plan_.slot_offsets.size(), nullptr);
        tracking_ = false;
        for (const auto& n : plan_.nodes) if (n.destroy) { tracking_ = true; break; }
    }

    Executor(const Executor&) = delete;
    Executor& operator=(const Executor&) = delete;

    Executor(Executor&& o) noexcept
        : plan_(std::move(o.plan_)), storage_(std::move(o.storage_)), scratch_(o.scratch_),
          ins_buf_(std::move(o.ins_buf_)), out_ptrs_(std::move(o.out_ptrs_)),
          out_dst_(std::move(o.out_dst_)), root_ptrs_(std::move(o.root_ptrs_)),
          root_sites_(std::move(o.root_sites_)), roots_bound_(std::move(o.roots_bound_)),
          slot_live_(std::move(o.slot_live_)), slot_cur_(std::move(o.slot_cur_)),
          tracking_(o.tracking_) {
        // [FIX] moved-from не должен разрушать чужие слоты своим деструктором
        o.scratch_ = nullptr; o.slot_live_.clear(); o.slot_cur_.clear(); o.tracking_ = false;
        rebase_storage();
    }

    Executor& operator=(Executor&& o) noexcept {
        if (this != &o) {
            cleanup();
            plan_        = std::move(o.plan_);
            storage_     = std::move(o.storage_);
            scratch_     = o.scratch_;
            ins_buf_     = std::move(o.ins_buf_);
            out_ptrs_    = std::move(o.out_ptrs_);
            out_dst_     = std::move(o.out_dst_);
            root_ptrs_   = std::move(o.root_ptrs_);
            root_sites_  = std::move(o.root_sites_);
            roots_bound_ = std::move(o.roots_bound_);
            slot_live_   = std::move(o.slot_live_);
            slot_cur_    = std::move(o.slot_cur_);
            tracking_    = o.tracking_;
            o.scratch_ = nullptr; o.slot_live_.clear(); o.slot_cur_.clear(); o.tracking_ = false;
            rebase_storage();
        }
        return *this;
    }

    const ExecutionPlan& plan() const noexcept { return plan_; }

    template <class T> void bind_root(NodeId<T> n, T* data) {
        if (!bind_root_erased(n.id, data, std::type_index(typeid(T))))
            throw std::invalid_argument("bake: bind_root — не root, nullptr или тип не совпал");
    }

    template <class T> void bind_output(NodeId<T> n, T* dst) {
        if (!dst) throw std::invalid_argument("bake: bind_output — nullptr");   // [FIX]
        bool found = false;
        for (size_t k = 0; k < plan_.outputs.size(); ++k)
            if (plan_.outputs[k].original_id == n.id) {
                if (plan_.outputs[k].type != std::type_index(typeid(T)))
                    throw std::invalid_argument("bake: bind_output — тип не совпал");
                out_dst_[k] = dst; found = true;
            }
        if (!found) throw std::invalid_argument("bake: узел не отмечен mark_output");
    }

    bool bind_root_erased(uint32_t id, void* data, std::type_index t) {
        if (!data) return false;                                              // [FIX] ready() больше не врёт
        if (id >= plan_.root_index_of.size()) return false;
        const int32_t ri = plan_.root_index_of[id];
        if (ri < 0 || plan_.root_types[ri] != t) return false;
        root_ptrs_[ri] = data; roots_bound_[ri] = 1;
        for (uint32_t site : root_sites_[ri]) ins_buf_[site] = data;
        return true;
    }

    bool ready() const noexcept {
        for (auto b : roots_bound_) if (!b) return false;
        for (auto* d : out_dst_)    if (!d) return false;
        return true;
    }

    Status run() noexcept {
        if (!ready()) return { false, size_t(-1), "не все входы/выходы привязаны", arc::kInvalid };
        void** ins = ins_buf_.data();
        for (size_t k = 0; k < plan_.nodes.size(); ++k) {
            const auto& n = plan_.nodes[k];
            if (!n.kernel(out_ptrs_[k], ins + n.first_input, n.ctx, n.destroy_prev)) {
                cleanup();
                return { false, k, n.label.c_str(), n.original_id };
            }
            if (tracking_) {
                slot_live_[n.out_slot] = 1;
                slot_cur_[n.out_slot]  = n.destroy;   // [FIX] деструктор ТОГО, что реально лежит в слоте
            }
        }
        for (size_t k = 0; k < plan_.outputs.size(); ++k) {
            const auto& o = plan_.outputs[k];
            const void* s = (o.slot == arc::kInvalid) ? root_ptrs_[o.root]
                                                      : scratch_ + plan_.slot_offsets[o.slot];
            if (!o.copy(out_dst_[k], s)) { cleanup(); return { false, size_t(-1), "copy_out", o.original_id }; }
        }
        cleanup();
        return { true, 0, nullptr, arc::kInvalid };
    }

    ~Executor() { cleanup(); }

private:
    void rebase_storage() noexcept {
        if (!storage_) return;
        const uint32_t al = std::max(plan_.scratch_alignment, uint32_t(alignof(std::max_align_t)));
        auto a = reinterpret_cast<std::uintptr_t>(storage_.get());
        scratch_ = reinterpret_cast<std::byte*>((a + al - 1) & ~std::uintptr_t(al - 1));
        for (size_t i = 0; i < plan_.inputs.size(); ++i) {
            const auto& r = plan_.inputs[i];
            if (!r.external) ins_buf_[i] = scratch_ + plan_.slot_offsets[r.index];
        }
        for (size_t k = 0; k < plan_.nodes.size(); ++k)
            out_ptrs_[k] = scratch_ + plan_.slot_offsets[plan_.nodes[k].out_slot];
    }

    // [FIX] было plan_.slot_dtor[s] — деструктор ПОСЛЕДНЕГО обитателя.
    // При падении кернела в слоте ещё жив ПРЕДЫДУЩИЙ объект -> чужой деструктор / утечка.
    void cleanup() noexcept {
        if (!tracking_) return;                       // [FIX] весь граф тривиален -> нулевая работа
        for (size_t s = 0; s < slot_live_.size(); ++s)
            if (slot_live_[s]) {
                if (slot_cur_[s]) slot_cur_[s](scratch_ + plan_.slot_offsets[s]);
                slot_cur_[s]  = nullptr;
                slot_live_[s] = 0;
            }
    }

    ExecutionPlan plan_;
    std::unique_ptr<std::byte[]> storage_;
    std::byte* scratch_ = nullptr;
    std::vector<void*> ins_buf_, out_ptrs_, out_dst_, root_ptrs_;
    std::vector<std::vector<uint32_t>> root_sites_;
    std::vector<uint8_t>   roots_bound_, slot_live_;
    std::vector<DestroyFn> slot_cur_;
    bool tracking_ = false;
};

} // namespace bake
#endif