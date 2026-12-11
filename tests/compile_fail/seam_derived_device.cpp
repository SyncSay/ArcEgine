#include "../../Core/arc_core.hpp"
struct A { int v; };
int main() {
    auto pass = arc::edge([](const arc::DeviceBuffer<A>& d) { return d; }).device();
    auto host = arc::edge([](const arc::DeviceBuffer<A>&) { return A{0}; });
    arc::DeviceBuffer<A> db{nullptr, 0};
    auto wrapped = pass(db);      // Derived<DeviceBuffer<A>, ...> — пространство обязано сохраниться
    host(wrapped);                // ДОЛЖНО не компилироваться
}