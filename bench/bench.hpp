#pragma once
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace bench {

using clock = std::chrono::steady_clock;

template <class T>
inline void DoNotOptimize(T const& v) {
#if defined(__GNUC__) || defined(__clang__)
    asm volatile("" : : "r,m"(std::addressof(v)) : "memory");
#else
    static volatile const void* sink = nullptr;
    sink = static_cast<const void*>(std::addressof(v));
#endif
}
inline void ClobberMemory() {
#if defined(__GNUC__) || defined(__clang__)
    asm volatile("" : : : "memory");
#endif
}

struct Row { std::string name; double ns_per_op; uint64_t iters; };
inline std::vector<Row>& rows() { static std::vector<Row> v; return v; }

// body() зовётся много раз; ops_per_call — логических операций за один вызов.
// Калибровка под target_ms, потом best-of-5 (минимум — меньше шума).
template <class F>
void Run(const char* name, F&& body, double ops_per_call = 1.0, double target_ms = 80.0) {
    auto time_n = [&](uint64_t n) {
        auto t0 = clock::now();
        for (uint64_t i = 0; i < n; ++i) body();
        auto t1 = clock::now();
        return std::chrono::duration<double, std::milli>(t1 - t0).count();
    };
    time_n(1000);
    uint64_t iters = 1000;
    for (int i = 0; i < 40; ++i) {
        double ms = time_n(iters);
        if (ms >= target_ms * 0.4) break;
        if (ms <= 0.0) { iters *= 1000; continue; }
        uint64_t next = (uint64_t)(iters * (target_ms / ms));
        iters = (next > iters) ? next : iters * 2;
    }
    double best = 1e300;
    for (int r = 0; r < 5; ++r) {
        double per = (time_n(iters) * 1e6) / (double(iters) * ops_per_call);
        best = std::min(best, per);
    }
    rows().push_back({name, best, iters});
    ClobberMemory();
}

inline void PrintAll() {
    std::printf("\n%-52s %12s %14s\n", "benchmark", "ns/op", "iters");
    std::printf("%-52s %12s %14s\n",
        "------------------------------------------------", "------", "-----");
    for (auto& r : rows())
        std::printf("%-52s %12.2f %14llu\n", r.name.c_str(), r.ns_per_op,
                    (unsigned long long)r.iters);
}

} // namespace bench