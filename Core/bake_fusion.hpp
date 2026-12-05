#ifndef BAKE_FUSION_HPP
#define BAKE_FUSION_HPP
#include "bake.hpp"

namespace bake {

struct FusedPlan {
    ExecutionPlan plan;
    std::vector<std::vector<uint32_t>> chains;   // исходные id, для отладки
};

namespace detail {

inline bool same_policy(const arc::Policy& a, const arc::Policy& b) noexcept {
    return a.space == b.space && a.phase == b.phase &&
           a.domain == b.domain && a.tile == b.tile;
}

// Промежуточные значения живут в двух ping-pong буферах внутри ctx,
// а не в слотах плана. Каждый уничтожается сразу после потребления.
struct ChainCtx {
    std::vector<CompiledNode> nodes;
    std::unique_ptr<std::byte[]> mem;
    std::byte* buf[2]{};
};

inline bool chain_kernel(void* out, void* const* ins, void* ctx, DestroyFn dt) noexcept {
    auto& c = *static_cast<ChainCtx*>(ctx);
    const size_t n = c.nodes.size();
    for (size_t i = 0; i < n; ++i) {
        const auto& nd = c.nodes[i];
        const bool last = (i + 1 == n);
        void* one[1];
        void* const* ip;
        if (i == 0) ip = ins;
        else { one[0] = c.buf[(i - 1) & 1]; ip = one; }

        const bool ok = nd.kernel(last ? out : c.buf[i & 1], ip, nd.ctx.get(),
                                  last ? dt : nullptr);
        if (i > 0) {
            const auto& pn = c.nodes[i - 1];
            if (pn.destroy) pn.destroy(c.buf[(i - 1) & 1]);
        }
        if (!ok) return false;
    }
    return true;
}

inline CompiledNode make_chain_node(std::vector<CompiledNode> nodes,
                                    std::vector<uint32_t> parents) {
    CompiledNode cn;
    const auto& first = nodes.front();
    const auto& last  = nodes.back();
    cn.type = last.type; cn.size = last.size; cn.align = last.align;
    cn.destroy = last.destroy; cn.copy_out = last.copy_out;
    cn.input_types = first.input_types;
    cn.parents = std::move(parents);
    cn.policy = first.policy;
    cn.label = first.label + " -> " + last.label;

    uint32_t sz = 0, al = 1;
    for (size_t i = 0; i + 1 < nodes.size(); ++i) {
        sz = std::max(sz, nodes[i].size);
        al = std::max(al, nodes[i].align);
    }
    auto c = std::make_shared<ChainCtx>();
    c->nodes = std::move(nodes);
    if (sz) {
        c->mem.reset(new std::byte[2 * static_cast<size_t>(sz) + 2 * al]);
        const auto base = reinterpret_cast<std::uintptr_t>(c->mem.get());
        const auto a0 = (base + al - 1) & ~static_cast<std::uintptr_t>(al - 1);
        c->buf[0] = reinterpret_cast<std::byte*>(a0);
        const auto a1 = (a0 + sz + al - 1) & ~static_cast<std::uintptr_t>(al - 1);
        c->buf[1] = reinterpret_cast<std::byte*>(a1);
    }
    cn.ctx = std::move(c);
    cn.kernel = &chain_kernel;
    return cn;
}

} // namespace detail

inline FusedPlan bake_fused(const GraphBuilder& gb) {
    auto g = detail::prepare(gb);
    const auto& src = gb.nodes();
    const uint32_t N = g.n;
    FusedPlan fp;
    std::vector<uint32_t> chain_of(N, arc::kInvalid);

    for (uint32_t start : g.topo) {
        if (src[start].external || chain_of[start] != arc::kInvalid) continue;
        std::vector<uint32_t> chain{start};
        uint32_t cur = start;
        for (;;) {
            if (g.is_output[cur] || g.consumers[cur].size() != 1) break;
            uint32_t next = g.consumers[cur][0];
            if (chain_of[next] != arc::kInvalid) break;
            if (src[next].parents.size() != 1 || src[next].parents[0] != cur) break;
            if (!detail::same_policy(src[cur].policy, src[next].policy)) break;
            chain.push_back(next);
            cur = next;
        }
        const uint32_t ci = uint32_t(fp.chains.size());
        for (uint32_t id : chain) chain_of[id] = ci;
        fp.chains.push_back(std::move(chain));
    }

    GraphBuilder cb;
    std::vector<uint32_t> map(N, arc::kInvalid);
    for (uint32_t i : g.topo) if (src[i].external) {
        CompiledNode n = src[i];
        n.parents.clear(); n.input_types.clear();
        map[i] = cb.add_erased(std::move(n));
    }
    for (const auto& chain : fp.chains) {
        std::vector<uint32_t> parents;
        for (uint32_t p : src[chain.front()].parents) {
            if (map[p] == arc::kInvalid) throw std::logic_error("fusion: parent not mapped");
            parents.push_back(map[p]);
        }
        if (chain.size() == 1) {
            CompiledNode n = src[chain[0]];
            n.parents = std::move(parents);
            map[chain[0]] = cb.add_erased(std::move(n));
        } else {
            std::vector<CompiledNode> nodes;
            for (uint32_t id : chain) nodes.push_back(src[id]);
            map[chain.back()] = cb.add_erased(
                detail::make_chain_node(std::move(nodes), std::move(parents)));
        }
    }
    for (uint32_t o : gb.outputs()) cb.mark_output(NodeId<void>{map[o]});
    fp.plan = bake(cb);

    // plan в индексах сжатого графа; пользователь биндит по id исходного gb
    std::vector<uint32_t> back(cb.nodes().size(), arc::kInvalid);
    for (uint32_t i = 0; i < N; ++i) if (map[i] != arc::kInvalid) back[map[i]] = i;
    for (auto& o : fp.plan.outputs) o.original_id = back[o.original_id];
    for (auto& rid : fp.plan.root_ids) rid = back[rid];
    fp.plan.root_index_of.assign(N, -1);
    for (uint32_t k = 0; k < fp.plan.root_ids.size(); ++k)
        fp.plan.root_index_of[fp.plan.root_ids[k]] = int32_t(k);
    return fp;
}

} // namespace bake
#endif