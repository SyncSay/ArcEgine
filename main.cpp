#include "Interop/EnTTInterop.hpp"
#include "bench/bench.hpp"
#include <cstdint>

struct Position { float x = 0, y = 0; };
struct Velocity { float dx = 0, dy = 0; };

int main() {
    // 1) непосредственный спавн+уничтожение
    {
        arc::World w; arc::ecs::EntityWorld ew(w);
        const int N = 1000;
        bench::Run("entt immediate spawn+destroy (ns/op)", [&] {
            for (int i = 0; i < N; ++i) {
                auto e = arc::ecs::spawn(ew, Position{}, Velocity{});
                ew.registry().destroy(e);
            }
        }, double(2 * N));
    }

    // 2) отложенный спавн + слив — цена контракта через CmdBuffer
    {
        arc::World w; arc::ecs::EntityWorld ew(w);
        const int N = 1000;
        bench::Run("entt deferred spawn+sync (ns/op)", [&] {
            for (int i = 0; i < N; ++i)
                arc::ecs::spawn_deferred(ew, Position{}, Velocity{});
            w.sync_point();
            // зачистка, чтобы не росло между итерациями
            ew.registry().view<Position>().each([&](entt::entity e, Position&) {
    ew.registry().destroy(e);
});
        }, double(N));
    }

    // 3) итерация: мультивью (два компонента)
    {
        arc::World w; arc::ecs::EntityWorld ew(w);
        const int N = 10000;
        for (int i = 0; i < N; ++i)
            arc::ecs::spawn(ew, Position{float(i), 0.f}, Velocity{1.f, 0.f});
        uint64_t sink = 0;
        bench::Run("entt view<Position,Velocity> each (ns/entity)", [&] {
            uint64_t s = 0;
            ew.registry().view<Position, Velocity>().each(
                [&](entt::entity, Position& p, Velocity& v) {
                    p.x += v.dx; s += static_cast<uint64_t>(p.x);
                });
            sink ^= s;
        }, double(N));
        bench::DoNotOptimize(sink);
    }

    // 4) итерация: один компонент (быстрый путь)
    {
        arc::World w; arc::ecs::EntityWorld ew(w);
        const int N = 10000;
        for (int i = 0; i < N; ++i)
            arc::ecs::spawn(ew, Position{float(i), 0.f});
        uint64_t sink = 0;
        bench::Run("entt view<Position> each (ns/entity)", [&] {
            uint64_t s = 0;
            ew.registry().view<Position>().each(
                [&](entt::entity, Position& p) {
                    p.x += 1.f; s += static_cast<uint64_t>(p.x);
                });
            sink ^= s;
        }, double(N));
        bench::DoNotOptimize(sink);
    }

    {   // batch: reserve после move, чтобы не ловить реаллокации
        arc::World w; arc::ecs::EntityWorld ew(w);
        const int N = 1000;
        std::vector<std::tuple<Position, Velocity>> batch;
        batch.reserve(N);
        for (int i = 0; i < N; ++i) batch.emplace_back(Position{}, Velocity{});

        bench::Run("entt batch spawn+sync (ns/entity)", [&] {
            auto ids = arc::ecs::spawn_deferred_batch(ew, std::move(batch));
            w.sync_point();
            for (auto e : ids) ew.registry().destroy(e);
            batch.clear();
            batch.reserve(N);                       // ← ключевая правка
            for (int i = 0; i < N; ++i) batch.emplace_back(Position{}, Velocity{});
        }, static_cast<double>(N));
    }

    // 5) владеющая группа — самый быстрый путь для горячих циклов
    {
        arc::World w; arc::ecs::EntityWorld ew(w);
        const int N = 10000;
        for (int i = 0; i < N; ++i)
            arc::ecs::spawn(ew, Position{float(i), 0.f}, Velocity{1.f, 0.f});
        auto grp = ew.registry().group<Position, Velocity>();
        uint64_t sink = 0;
        bench::Run("entt owning group each (ns/entity)", [&] {
            uint64_t s = 0;
            grp.each([&](entt::entity, Position& p, Velocity& v) {
                p.x += v.dx; s += static_cast<uint64_t>(p.x);
            });
            sink ^= s;
        }, double(N));
        bench::DoNotOptimize(sink);
    }

    bench::PrintAll();
    return 0;
}