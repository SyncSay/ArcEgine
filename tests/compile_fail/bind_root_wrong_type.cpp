//
// Created by victor on 03.12.2026.
//
// tests/compile_fail/bind_root_wrong_type.cpp
#include "../../Core/bake.hpp"
struct A { int v; }; struct B { int v; };
int main() {
    bake::GraphBuilder gb;
    auto r = gb.add_root<A>();
    auto b = gb.add<B>("b", [](const A& a) { return B{a.v}; }, r);
    gb.mark_output(b);
    bake::Executor ex(bake::bake(gb));
    float wrong = 0;
    ex.bind_root(b, &wrong);      // конфликт вывода T: B vs float
}