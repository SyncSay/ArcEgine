#ifndef BAKE_FUSION_HPP
#define BAKE_FUSION_HPP

#include "../bake.hpp"

namespace bake {

struct FusedPlan {
    ExecutionPlan plan;
    std::vector<std::vector<uint32_t>> chains;   // исходные id, для отладки
    std::vector<uint32_t> chain_sizes;
};

// Цепочка схлопывается в ОДИН CompiledNode. Промежуточные значения
// вообще не получают слотов — они живут на стеке внутри продюсера.
// Дальше работает тот же bake() и тот же Executor.
inline FusedPlan bake_fused(const GraphBuilder& gb) {
    auto g = detail::prepare(gb);
    const auto& src = gb.nodes();
    const uint32_t N = g.n;

    std::vector<uint32_t> chain_of(N, UINT32_MAX);
    FusedPlan fp;
    std::vector<Producer> producers;

    for (uint32_t start : g.topo) {
        if (src[start].external || chain_of[start] != UINT32_MAX) continue;
        assert(src[start].make_producer);

        std::vector<uint32_t> chain{start};
        Producer prod = src[start].make_producer(src[start]);
        uint32_t cur = start;
        for (;;) {
            if (g.is_output[cur]) break;                  // output всегда конец цепочки
            if (g.consumers[cur].size() != 1) break;
            uint32_t next = g.consumers[cur][0];
            if (chain_of[next] != UINT32_MAX) break;
            if (src[next].parents.size() != 1 || src[next].parents[0] != cur) break;
            if (!src[next].extend_producer) break;
            Producer trial = prod;
            if (!src[next].extend_producer(trial, src[next])) break;   // типы не сошлись
            prod = std::move(trial);
            chain.push_back(next);
            cur = next;
        }
        uint32_t ci = static_cast<uint32_t>(fp.chains.size());
        for (uint32_t id : chain) chain_of[id] = ci;
        fp.chain_sizes.push_back(static_cast<uint32_t>(chain.size()));
        fp.chains.push_back(std::move(chain));
        producers.push_back(std::move(prod));
    }

    // ── Сжатый граф ──────────────────────────────────────────
    GraphBuilder cb;
    std::vector<uint32_t> map(N, UINT32_MAX);
    for (uint32_t i : g.topo) if (src[i].external) {
        CompiledNode n = src[i];
        n.parents.clear();
        map[i] = cb.add_compiled(std::move(n));
    }
    for (std::size_t ci = 0; ci < fp.chains.size(); ++ci) {
        const auto& chain = fp.chains[ci];
        uint32_t first = chain.front(), last = chain.back();
        const auto& prod = producers[ci];

        CompiledNode cn;
        cn.type          = src[last].type;
        cn.size          = src[last].size;
        cn.align         = src[last].align;
        cn.destroy       = src[last].destroy;
        cn.copy_out      = src[last].copy_out;
        cn.kernel_safe   = prod.finish_safe;
        cn.kernel_direct = prod.finish_direct;
        cn.ctx           = prod.holder;
        cn.name          = src[last].name;
        for (uint32_t p : src[first].parents) {
            assert(map[p] != UINT32_MAX && "внешний родитель обязан быть уже схлопнут");
            cn.parents.push_back(map[p]);
        }
        map[last] = cb.add_compiled(std::move(cn));
    }
    for (uint32_t o : gb.outputs()) { assert(map[o] != UINT32_MAX); cb.mark_output(map[o]); }

    fp.plan = bake(cb);

    // ── plan живёт в индексах сжатого графа cb.
    //    Пользователь биндит по id исходного gb — переводим обратно.
    std::vector<uint32_t> back(cb.nodes().size(), UINT32_MAX);
    for (uint32_t i = 0; i < N; ++i)
        if (map[i] != UINT32_MAX) back[map[i]] = i;

    for (auto& o : fp.plan.outputs) {
        assert(o.original_id < back.size() && back[o.original_id] != UINT32_MAX);
        o.original_id = back[o.original_id];
    }
    for (auto& rid : fp.plan.root_ids) {
        assert(rid < back.size() && back[rid] != UINT32_MAX);
        rid = back[rid];
    }
    fp.plan.root_index_of.assign(N, -1);
    for (uint32_t k = 0; k < fp.plan.root_ids.size(); ++k)
        fp.plan.root_index_of[fp.plan.root_ids[k]] = static_cast<int32_t>(k);

    return fp;
}
}
// namespace bake
#endif // BAKE_FUSION_HPP