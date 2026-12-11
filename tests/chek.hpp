#ifndef ARC_CHECK_HPP
#define ARC_CHECK_HPP
#include <cstdio>

inline int g_total = 0, g_failed = 0;

// [FIX] __VA_ARGS__: запятые внутри <> больше не режут аргументы
#define CHECK(...) do { ++g_total; if (!(__VA_ARGS__)) { ++g_failed; \
    std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #__VA_ARGS__); } } while (0)

#define RUN(fn) do { std::printf("-- %s\n", #fn); fn(); } while (0)

#define TEST_SUMMARY() (std::printf("\n%d/%d checks passed, %d failed\n", \
    g_total - g_failed, g_total, g_failed), g_failed ? 1 : 0)
#endif