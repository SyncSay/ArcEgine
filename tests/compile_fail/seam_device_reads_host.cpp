#include "../../Core/arc_core.hpp"
struct A { int v; }; struct B { int v; };
int main() {
    const auto e = arc::edge([](const A& a) { return B{a.v}; }).device();
    e(A{1});                      // device читает host
}