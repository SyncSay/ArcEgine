#ifndef BAKE_HPP
#define BAKE_HPP

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <tuple>
#include <type_traits>
#include <typeindex>
#include <typeinfo>
#include <utility>
#include <vector>

#include "arc_core.hpp"

namespace bake {

// destroy_prev вызывается ПЕРЕД конструкцией нового значения в слоте.
using DestroyFn = void (*)(void*) noexcept;
using KernelFn  = void (*)(void* out, void* const* ins, void* ctx, DestroyFn destroy_prev);
using CopyOutFn = void (*)(void* dst, const void* src);
using AnyCall   = void* (*)(void* const*, void*);   // стирание сигнатуры продюсера

// ═════════════════════════════════════════════════════════════
// detail: типизированные помощники
// ═════════════════════════════════════════════════════════════
namespace detail {

template <typename To, typename Func, typename... Froms>
inline To invoke_erased(Func& self, void* const* ins) {
    return [&]<std::size_t... Is>(std::index_sequence<Is...>) -> To {
        return self(*static_cast<const Froms*>(ins[Is])...);
    }(std::index_sequence_for<Froms...>{});
}

template <typename To> inline DestroyFn make_destroy() {
    if constexpr (std::is_trivially_destructible_v<To>) return nullptr;
    else return +[](void* p) noexcept { static_cast<To*>(p)->~To(); };
}

template <typename To> inline CopyOutFn make_copy_out() {
    if constexpr (std::is_trivially_copyable_v<To>)
        return +[](void* d, const void* s) { std::memcpy(d, s, sizeof(To)); };
    else {
        static_assert(std::is_copy_assignable_v<To>,
                      "netrivial'ный output должен быть copy-assignable");
        return +[](void* d, const void* s) { *static_cast<To*>(d) = *static_cast<const To*>(s); };
    }
}

// compile-time цепочка: вывод финального типа
template <class T, class... Fs> struct LastType;
template <class T> struct LastType<T> { using type = std::decay_t<T>; };
template <class T, class F, class... R>
struct LastType<T, F, R...> : LastType<std::invoke_result_t<const F&, T>, R...> {};

template <std::size_t I, std::size_t N> struct ChainRunner {
    template <class Tup, class V> static auto run(const Tup& fs, V&& v) {
        return ChainRunner<I + 1, N>::run(fs, std::get<I>(fs)(std::forward<V>(v)));
    }
};
template <std::size_t N> struct ChainRunner<N, N> {
    template <class Tup, class V> static auto run(const Tup&, V&& v) -> std::decay_t<V> {
        return std::forward<V>(v);
    }
};

} // namespace detail

// ═════════════════════════════════════════════════════════════
// Producer: типизированный накопитель цепочки (для fusion)
// ═════════════════════════════════════════════════════════════
struct Producer {
    std::type_index       last{typeid(void)};
    std::shared_ptr<void> holder;
    AnyCall               call = nullptr;
    KernelFn              finish_safe   = nullptr;   // temp -> destroy -> move
    KernelFn              finish_direct = nullptr;   // конструкция прямо в out
};

namespace detail {

template <typename To, typename Func, typename... Froms>
struct HeadLink {
    static To call(void* const* ins, void* h) {
        return invoke_erased<To, Func, Froms...>(*static_cast<Func*>(h), ins);
    }
    static void finish_safe(void* out, void* const* ins, void* ctx, DestroyFn dt) {
        To tmp = call(ins, ctx);
        if (dt) dt(out);
        ::new (static_cast<void*>(out)) To(std::move(tmp));
    }
    static void finish_direct(void* out, void* const* ins, void* ctx, DestroyFn dt) {
        if (dt) dt(out);
        ::new (static_cast<void*>(out)) To(call(ins, ctx));
    }
};

template <typename To, typename From0, typename Func>
struct TailLink {
    struct Cap {
        std::shared_ptr<void> prev_holder;
        From0 (*prev_call)(void* const*, void*);
        std::shared_ptr<Func> f;
    };
    static To call(void* const* ins, void* h) {
        auto* c = static_cast<Cap*>(h);
        From0 v = c->prev_call(ins, c->prev_holder.get());   // значение на стеке, не в scratch
        return (*c->f)(v);                                   // Func конкретен -> инлайнится
    }
    static void finish_safe(void* out, void* const* ins, void* ctx, DestroyFn dt) {
        To tmp = call(ins, ctx);
        if (dt) dt(out);
        ::new (static_cast<void*>(out)) To(std::move(tmp));
    }
    static void finish_direct(void* out, void* const* ins, void* ctx, DestroyFn dt) {
        if (dt) dt(out);
        ::new (static_cast<void*>(out)) To(call(ins, ctx));
    }
    static bool append(Producer& acc, const std::shared_ptr<void>& ctx) {
        auto cap = std::make_shared<Cap>(Cap{
            acc.holder,
            reinterpret_cast<From0 (*)(void* const*, void*)>(acc.call),
            std::static_pointer_cast<Func>(ctx)});
        acc.last          = std::type_index(typeid(To));
        acc.holder        = std::move(cap);
        acc.call          = reinterpret_cast<AnyCall>(&call);
        acc.finish_safe   = &finish_safe;
        acc.finish_direct = &finish_direct;
        return true;
    }
};

} // namespace detail

// ═════════════════════════════════════════════════════════════
// CompiledNode: стёртое описание узла
// ═════════════════════════════════════════════════════════════
struct CompiledNode {
    std::type_index       type{typeid(void)};
    uint32_t              size = 0, align = 1;
    KernelFn              kernel_safe = nullptr, kernel_direct = nullptr;
    DestroyFn             destroy  = nullptr;
    CopyOutFn             copy_out = nullptr;
    std::vector<uint32_t> parents;
    std::shared_ptr<void> ctx;
    const char*           name = "";
    bool                  external = false;   // add_root: значение извне, слот не нужен

    Producer (*make_producer)(const CompiledNode&)            = nullptr;
    bool     (*extend_producer)(Producer&, const CompiledNode&) = nullptr;
};

// ═════════════════════════════════════════════════════════════
// GraphBuilder
// ═════════════════════════════════════════════════════════════
class GraphBuilder {
    std::vector<CompiledNode> nodes_;
    std::vector<uint32_t>     outputs_;
public:
    uint32_t add_compiled(CompiledNode n) {
        for (uint32_t p : n.parents)
            assert(p < nodes_.size() && "родитель обязан быть зарегистрирован раньше (DAG)");
        nodes_.push_back(std::move(n));
        return static_cast<uint32_t>(nodes_.size() - 1);
    }

    template <typename To>
    uint32_t add_root() {
        static_assert(std::is_copy_constructible_v<To>, "root должен быть copy-constructible");
        CompiledNode n;
        n.type     = std::type_index(typeid(To));
        n.size     = sizeof(To);
        n.align    = alignof(To);
        n.destroy  = detail::make_destroy<To>();
        n.copy_out = detail::make_copy_out<To>();
        n.external = true;
        n.name     = typeid(To).name();
        return add_compiled(std::move(n));
    }

    template <typename To, typename... Froms, typename Func>
    uint32_t add(std::vector<uint32_t> parents, Func f) {
        static_assert(sizeof...(Froms) > 0, "для внешнего входа используй add_root<To>()");
        static_assert(std::is_move_constructible_v<To>,   "To должен быть move-constructible");
        static_assert(std::is_nothrow_destructible_v<To>, "To должен быть nothrow-destructible");
        assert(parents.size() == sizeof...(Froms));

        // Проверка типов рёбер — раньше её не было вообще.
        [&]<std::size_t... Is>(std::index_sequence<Is...>) {
            ((assert(parents[Is] < nodes_.size() &&
                     nodes_[parents[Is]].type == std::type_index(typeid(Froms)) &&
                     "тип родителя не совпадает с объявленным From")), ...);
        }(std::index_sequence_for<Froms...>{});

        CompiledNode n;
        n.type     = std::type_index(typeid(To));
        n.size     = sizeof(To);
        n.align    = alignof(To);
        n.destroy  = detail::make_destroy<To>();
        n.copy_out = detail::make_copy_out<To>();
        n.ctx      = std::make_shared<Func>(std::move(f));
        n.name     = typeid(To).name();

        n.kernel_safe = +[](void* out, void* const* ins, void* ctx, DestroyFn dt) {
            To tmp = detail::invoke_erased<To, Func, Froms...>(*static_cast<Func*>(ctx), ins);
            if (dt) dt(out);
            ::new (static_cast<void*>(out)) To(std::move(tmp));
        };
        n.kernel_direct = +[](void* out, void* const* ins, void* ctx, DestroyFn dt) {
            if (dt) dt(out);
            ::new (static_cast<void*>(out))
                To(detail::invoke_erased<To, Func, Froms...>(*static_cast<Func*>(ctx), ins));
        };
        n.make_producer = +[](const CompiledNode& self) -> Producer {
            using H = detail::HeadLink<To, Func, Froms...>;
            Producer p;
            p.last          = std::type_index(typeid(To));
            p.holder        = self.ctx;
            p.call          = reinterpret_cast<AnyCall>(&H::call);
            p.finish_safe   = &H::finish_safe;
            p.finish_direct = &H::finish_direct;
            return p;
        };
        if constexpr (sizeof...(Froms) == 1) {
            using From0 = std::tuple_element_t<0, std::tuple<Froms...>>;
            n.extend_producer = +[](Producer& acc, const CompiledNode& self) -> bool {
                if (acc.last != std::type_index(typeid(From0))) return false;
                return detail::TailLink<To, From0, Func>::append(acc, self.ctx);
            };
        }
        n.parents = std::move(parents);
        return add_compiled(std::move(n));
    }

    // Compile-time fusion: вся цепочка = ОДИН узел = ОДИН indirect call.
    template <typename Root, typename... Fs>
    uint32_t add_chain(uint32_t root_id, Fs... fs) {
        static_assert(sizeof...(Fs) > 0);
        using Last = typename detail::LastType<const Root&, Fs...>::type;
        return add<Last, Root>({root_id},
            [tup = std::make_tuple(std::move(fs)...)](const Root& r) -> Last {
                return detail::ChainRunner<0, sizeof...(Fs)>::run(tup, r);
            });
    }

    // внутри bake::GraphBuilder
    template <class To = void, class E>
        requires arc::is_edge_v<E>
              && requires { typename arc::fn_traits<typename std::decay_t<E>::fn_type>::args; }
    uint32_t add(const E& e, std::vector<uint32_t> parents) {
        using Tr  = arc::fn_traits<typename std::decay_t<E>::fn_type>;
        using Out = std::conditional_t<std::is_void_v<To>, arc::drained_t<typename Tr::ret>, To>;
        return expand_edge<Out>(e.f, std::move(parents), typename Tr::args{});
    }

    void mark_output(uint32_t id) { assert(id < nodes_.size()); outputs_.push_back(id); }
    const std::vector<CompiledNode>& nodes()   const noexcept { return nodes_; }
    const std::vector<uint32_t>&     outputs() const noexcept { return outputs_; }

private:
    template <class To, class F, class... Froms>
    uint32_t expand_edge(const F& f, std::vector<uint32_t> parents, std::tuple<Froms...>) {
        return add<To, Froms...>(std::move(parents),
            [f](const Froms&... froms) -> To { return f(froms...); });
    }
};

// ═════════════════════════════════════════════════════════════
// ExecutionPlan
// ═════════════════════════════════════════════════════════════
struct ExecutionPlan {
    struct NodeExec {
        KernelFn  kernel;
        void*     ctx;
        uint32_t  first_input, num_inputs;
        uint32_t  out_slot;
        DestroyFn destroy_prev;
        uint32_t  depth;
        const char* name;
    };
    struct InputRef { uint32_t index; uint32_t external; };  // slot | root index
    struct OutputRef {
        uint32_t  original_id;
        uint32_t  slot;        // UINT32_MAX -> брать root pointer
        uint32_t  root;
        CopyOutFn copy;
    };
    struct Level { uint32_t first, count; };

    std::vector<NodeExec>  nodes;
    std::vector<InputRef>  inputs;
    std::vector<OutputRef> outputs;
    std::vector<uint32_t>  slot_offsets, slot_sizes;
    std::vector<uint32_t>  root_ids;
    std::vector<int32_t>   root_index_of;
    std::vector<std::pair<uint32_t, DestroyFn>> final_destroy;
    std::vector<Level>     levels;
    uint32_t scratch_size = 0, scratch_alignment = 1;
    std::vector<std::shared_ptr<void>> contexts;
    std::vector<std::string> debug_names;
};

// ═════════════════════════════════════════════════════════════
// detail: анализ графа (общий для bake и bake_fused)
// ═════════════════════════════════════════════════════════════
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
    Graph g; g.gb = &gb;
    const auto& src = gb.nodes();
    const uint32_t N = static_cast<uint32_t>(src.size());
    assert(N > 0 && "пустой граф");
    assert(!gb.outputs().empty() && "нет отмеченных выходов");
    g.n = N;
    g.reachable.assign(N, 0);
    g.is_output.assign(N, 0);

    std::vector<uint32_t> st(gb.outputs().begin(), gb.outputs().end());
    for (uint32_t o : gb.outputs()) { assert(o < N); g.is_output[o] = 1; }
    while (!st.empty()) {
        uint32_t id = st.back(); st.pop_back();
        if (g.reachable[id]) continue;
        g.reachable[id] = 1; ++g.num_reachable;
        for (uint32_t p : src[id].parents) st.push_back(p);
    }

    // Kahn по реальным рёбрам + depth = длина максимального пути от входа
    std::vector<uint32_t> indeg(N, 0);
    g.consumers.assign(N, std::vector<uint32_t>{});
    for (uint32_t i = 0; i < N; ++i) if (g.reachable[i])
        for (uint32_t p : src[i].parents) {
            assert(g.reachable[p]);
            g.consumers[p].push_back(i);
            ++indeg[i];
        }
    g.depth.assign(N, 0);
    std::vector<uint32_t> q;
    for (uint32_t i = 0; i < N; ++i) if (g.reachable[i] && indeg[i] == 0) q.push_back(i);
    for (std::size_t h = 0; h < q.size(); ++h) {
        uint32_t i = q[h];
        g.topo.push_back(i);
        for (uint32_t c : g.consumers[i]) {
            g.depth[c] = std::max(g.depth[c], g.depth[i] + 1);
            if (--indeg[c] == 0) q.push_back(c);
        }
    }
    assert(g.topo.size() == g.num_reachable && "цикл в графе");

    // depth-сортировка — тоже топологический порядок, но даёт непрерывные уровни
    std::stable_sort(g.topo.begin(), g.topo.end(),
                     [&](uint32_t a, uint32_t b) { return g.depth[a] < g.depth[b]; });

    g.consumer_count.assign(N, 0);
    for (uint32_t i = 0; i < N; ++i) if (g.reachable[i])
        for (uint32_t p : src[i].parents) ++g.consumer_count[p];
    for (uint32_t o : gb.outputs()) ++g.consumer_count[o];

    g.root_index_of.assign(N, -1);
    for (uint32_t i : g.topo) if (src[i].external) {
        g.root_index_of[i] = static_cast<int32_t>(g.root_ids.size());
        g.root_ids.push_back(i);
    }
    return g;
}

struct Layout {
    std::vector<uint32_t> node_to_slot, slot_offsets, slot_sizes;
    uint32_t scratch_size = 0, scratch_alignment = 1;
    std::vector<DestroyFn> destroy_prev;
    std::vector<uint8_t>   needs_safe;
    std::vector<std::pair<uint32_t, DestroyFn>> final_destroy;
};

// Аллокация идёт по ФАКТИЧЕСКОМУ порядку исполнения — иначе слот может быть
// переиспользован раньше, чем его прочитает запоздавший consumer.
inline Layout allocate(const Graph& g, const std::vector<uint32_t>& order) {
    const auto& src = g.gb->nodes();
    const uint32_t N = g.n;

    std::vector<uint32_t> pos(N, UINT32_MAX);
    for (uint32_t k = 0; k < order.size(); ++k) pos[order[k]] = k;
    for (uint32_t i : order) for (uint32_t p : src[i].parents) assert(pos[p] < pos[i]);
    (void)pos;

    Layout L;
    L.node_to_slot.assign(N, UINT32_MAX);
    L.destroy_prev.assign(order.size(), nullptr);
    L.needs_safe.assign(order.size(), 0);

    struct S { uint32_t size, align; };
    std::vector<S>         slots;
    std::vector<uint32_t>  free_slots;
    std::vector<DestroyFn> slot_dtor;
    auto counts = g.consumer_count;

    for (uint32_t k = 0; k < order.size(); ++k) {
        uint32_t i = order[k];
        if (src[i].external) continue;

        for (uint32_t p : src[i].parents)
            if (--counts[p] == 0 && L.node_to_slot[p] != UINT32_MAX)
                free_slots.push_back(L.node_to_slot[p]);

        uint32_t s;
        if (!free_slots.empty()) {
            s = free_slots.back(); free_slots.pop_back();
            slots[s].size  = std::max(slots[s].size,  src[i].size);
            slots[s].align = std::max(slots[s].align, src[i].align);
        } else {
            s = static_cast<uint32_t>(slots.size());
            slots.push_back({src[i].size, src[i].align});
            slot_dtor.push_back(nullptr);
        }
        L.node_to_slot[i] = s;
        L.destroy_prev[k] = slot_dtor[s];
        slot_dtor[s]      = src[i].destroy;

        bool alias = false;
        for (uint32_t p : src[i].parents) if (L.node_to_slot[p] == s) alias = true;
        L.needs_safe[k] = alias ? 1 : 0;   // aliased out -> только temp+move
    }

    std::vector<uint32_t> so(slots.size());
    for (uint32_t i = 0; i < so.size(); ++i) so[i] = i;
    std::sort(so.begin(), so.end(), [&](uint32_t a, uint32_t b) {
        return slots[a].align > slots[b].align;
    });
    uint32_t off = 0, ma = 1;
    L.slot_offsets.resize(slots.size());
    for (uint32_t s : so) {
        uint32_t a = slots[s].align;
        off = (off + a - 1) & ~(a - 1);
        L.slot_offsets[s] = off;
        off += slots[s].size;
        ma = std::max(ma, a);
    }
    L.scratch_size      = (off + ma - 1) & ~(ma - 1);
    L.scratch_alignment = ma;
    for (const auto& s : slots) L.slot_sizes.push_back(s.size);
    for (uint32_t s = 0; s < slots.size(); ++s)
        if (slot_dtor[s]) L.final_destroy.emplace_back(s, slot_dtor[s]);
    return L;
}

inline ExecutionPlan compile(const Graph& g, const std::vector<uint32_t>& order) {
    const auto& src = g.gb->nodes();
    auto L = allocate(g, order);

    ExecutionPlan p;
    p.slot_offsets      = std::move(L.slot_offsets);
    p.slot_sizes        = std::move(L.slot_sizes);
    p.scratch_size      = L.scratch_size;
    p.scratch_alignment = L.scratch_alignment;
    p.final_destroy     = std::move(L.final_destroy);
    p.root_ids          = g.root_ids;
    p.root_index_of     = g.root_index_of;

    for (uint32_t k = 0; k < order.size(); ++k) {
        uint32_t i = order[k];
        if (src[i].external) continue;
        ExecutionPlan::NodeExec e{};
        e.kernel       = L.needs_safe[k] ? src[i].kernel_safe : src[i].kernel_direct;
        e.ctx          = src[i].ctx.get();
        e.first_input  = static_cast<uint32_t>(p.inputs.size());
        e.num_inputs   = static_cast<uint32_t>(src[i].parents.size());
        e.out_slot     = L.node_to_slot[i];
        e.destroy_prev = L.destroy_prev[k];
        e.depth        = g.depth[i];
        e.name         = src[i].name;
        for (uint32_t par : src[i].parents) {
            if (src[par].external)
                p.inputs.push_back({static_cast<uint32_t>(g.root_index_of[par]), 1});
            else
                p.inputs.push_back({L.node_to_slot[par], 0});
        }
        p.nodes.push_back(e);
        p.contexts.push_back(src[i].ctx);
        p.debug_names.emplace_back(src[i].name);
    }
    for (uint32_t o : g.gb->outputs()) {
        ExecutionPlan::OutputRef r{};
        r.original_id = o;
        r.copy        = src[o].copy_out;
        if (src[o].external) { r.slot = UINT32_MAX; r.root = static_cast<uint32_t>(g.root_index_of[o]); }
        else                 { r.slot = L.node_to_slot[o]; r.root = UINT32_MAX; }
        p.outputs.push_back(r);
    }
    for (std::size_t k = 0; k < p.nodes.size();) {
        std::size_t j = k; uint32_t d = p.nodes[k].depth;
        while (j < p.nodes.size() && p.nodes[j].depth == d) ++j;
        p.levels.push_back({static_cast<uint32_t>(k), static_cast<uint32_t>(j - k)});
        k = j;
    }
    return p;
}

} // namespace detail

inline ExecutionPlan bake(const GraphBuilder& gb) {
    auto g = detail::prepare(gb);
    return detail::compile(g, g.topo);
}

// ═════════════════════════════════════════════════════════════
// Executor: все указатели предпосчитаны, run() — плоский цикл
// ═════════════════════════════════════════════════════════════
class Executor {
public:
    explicit Executor(ExecutionPlan plan) : plan_(std::move(plan)) {
        const uint32_t al = std::max(plan_.scratch_alignment,
                                     static_cast<uint32_t>(alignof(std::max_align_t)));
        storage_.reset(new std::byte[plan_.scratch_size + al + 1]);
        auto a = reinterpret_cast<std::uintptr_t>(storage_.get());
        scratch_ = reinterpret_cast<std::byte*>((a + al - 1) & ~static_cast<std::uintptr_t>(al - 1));

        ins_buf_.assign(plan_.inputs.size(), nullptr);
        root_sites_.resize(plan_.root_ids.size());
        root_ptrs_.assign(plan_.root_ids.size(), nullptr);
        roots_bound_.assign(plan_.root_ids.size(), 0);
        for (std::size_t i = 0; i < plan_.inputs.size(); ++i) {
            const auto& r = plan_.inputs[i];
            if (r.external) root_sites_[r.index].push_back(static_cast<uint32_t>(i));
            else            ins_buf_[i] = scratch_ + plan_.slot_offsets[r.index];
        }
        out_ptrs_.resize(plan_.nodes.size());
        for (std::size_t k = 0; k < plan_.nodes.size(); ++k)
            out_ptrs_[k] = scratch_ + plan_.slot_offsets[plan_.nodes[k].out_slot];
        out_dst_.assign(plan_.outputs.size(), nullptr);
    }
    Executor(const Executor&)            = delete;
    Executor& operator=(const Executor&) = delete;
    Executor(Executor&&)                 = default;   // буферы на куче -> адреса стабильны
    Executor& operator=(Executor&&)      = default;

    const ExecutionPlan& plan() const noexcept { return plan_; }

    void bind_root(const uint32_t original_id, void* data) {
        assert(original_id < plan_.root_index_of.size());
        const int32_t ri = plan_.root_index_of[original_id];
        assert(ri >= 0 && "узел не является внешним входом (add_root)");
        root_ptrs_[ri] = data;
        roots_bound_[ri] = 1;
        for (const uint32_t site : root_sites_[ri]) ins_buf_[site] = data;
    }
    void bind_output(const uint32_t original_id, void* dst) {
        for (std::size_t k = 0; k < plan_.outputs.size(); ++k)
            if (plan_.outputs[k].original_id == original_id) { out_dst_[k] = dst; return; }
        assert(false && "узел не отмечен через mark_output");
    }
    bool ready() const noexcept {
        for (const auto b : roots_bound_) if (!b) return false;
        for (const auto* d : out_dst_)    if (!d) return false;
        return true;
    }

    void run() {
        assert(ready() && "не все входы/выходы привязаны");
        void** ins = ins_buf_.data();
        for (std::size_t k = 0; k < plan_.nodes.size(); ++k) {
            const auto& n = plan_.nodes[k];
            n.kernel(out_ptrs_[k], ins + n.first_input, n.ctx, n.destroy_prev);
        }
        for (std::size_t k = 0; k < plan_.outputs.size(); ++k) {
            const auto& o = plan_.outputs[k];
            const void* s = (o.slot == UINT32_MAX)
                ? root_ptrs_[o.root]
                : scratch_ + plan_.slot_offsets[o.slot];
            o.copy(out_dst_[k], s);
        }
        for (const auto& [slot, dt] : plan_.final_destroy)
            dt(scratch_ + plan_.slot_offsets[slot]);
    }

    // совместимость: roots в порядке plan().root_ids, outputs в порядке mark_output
    void run(void* const* root_data, void* const* out_data) {
        for (std::size_t i = 0; i < plan_.root_ids.size(); ++i)
            bind_root(plan_.root_ids[i], root_data[i]);
        for (std::size_t k = 0; k < plan_.outputs.size(); ++k) out_dst_[k] = out_data[k];
        run();
    }

private:
    ExecutionPlan               plan_;
    std::unique_ptr<std::byte[]> storage_;
    std::byte*                  scratch_ = nullptr;
    std::vector<void*>          ins_buf_, out_ptrs_, out_dst_, root_ptrs_;
    std::vector<std::vector<uint32_t>> root_sites_;
    std::vector<uint8_t>        roots_bound_;
};

} // namespace bake
#endif // BAKE_HPP