//
// Created by victor on 03.12.2026.
//
// tests/compile_fail/moveonly_bake_output.cpp
#include "../../Core/bake.hpp"
#include <memory>
struct A { int v; };
struct M { std::unique_ptr<int> p; };
int main() {
    bake::GraphBuilder gb;
    auto r = gb.add_root<A>();
    auto m = gb.add<M>("m", [](const A& a) { return M{std::make_unique<int>(a.v)}; }, r);
    gb.mark_output(m);            // move-only не может быть output: copy-assignable
}