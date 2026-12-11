//
// Created by victor on 03.12.2026.
//
// tests/compile_fail/seam_host_reads_device.cpp
#include "../../Core/arc_core.hpp"
struct A { int v; }; struct B { int v; };
int main() {
    auto e = arc::edge([](const arc::DeviceBuffer<A>&) { return B{0}; });
    arc::DeviceBuffer<A> db{nullptr, 0};
    e(db);                        // host-шаг читает device без readback
}