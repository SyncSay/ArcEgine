#include "arc_core.hpp"
#include "bake.hpp"
#include "bake_fusion.hpp"
#include <cstdio>

struct In  { float x; };
struct S1  { float y; };
struct S2  { float z; };
struct Out { float w; };

int main() {
    auto e1 = arc::edge([](const In& i) -> S1  { return { i.x * 2.0f }; });
    auto e2 = arc::edge([](const S1& s) -> S2  { return { s.y + 1.0f }; });
    auto e3 = arc::edge([](const S2& s) -> Out { return { s.z * 0.5f }; });

    // ── первичный путь: compile-time ──
    In in{5.0f};
    auto r = in | e1 | arc::at<struct AfterS1> | e2 | e3;
    std::printf("ct = %.2f\n", arc::payload(r).w);
    arc::dump_origins<decltype(r)>();

    auto h = arc::persist(r);                 // единственная граница арены
    std::printf("persist = %.2f\n", (*h).w);

    // ── запасной путь: ТЕ ЖЕ рёбра в runtime-граф ──
    bake::GraphBuilder gb;
    auto in_id = gb.add_root<In>();
    auto s1    = gb.add(e1, {in_id});
    auto s2    = gb.add(e2, {s1});
    auto out   = gb.add(e3, {s2});
    gb.mark_output(out);

    auto fp = bake::bake_fused(gb);
    bake::Executor ex(std::move(fp.plan));
    In iv{0}; Out ov{0};
    ex.bind_root(in_id, &iv);
    ex.bind_output(out, &ov);
    for (uint32_t i = 0; i < 5; ++i) {
        iv.x = float(i); ex.run();
        std::printf("rt %u = %.2f\n", i, ov.w);
    }
}