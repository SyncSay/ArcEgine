#include "Interop/EnTTInterop.hpp"
#include "bench/bench.hpp"
#include <cstdint>
#include <vector>

struct Position { float x = 0, y = 0; };
struct Velocity { float dx = 0, dy = 0; };

int main() {
    {   // immediate: спавн + уничтожение
        arc::World w; arc::ecs::EntityWorld ew(w);
        const int N = 1000;
        bench::Run("entt immediate spawn+destroy (ns/op)", [&] {
            for (int i = 0; i < N; ++i) {
                auto e = arc::ecs::spawn(ew, Position{}, Velocity{});
                ew.registry().destroy(e);
            }
        }, double(2 * N));
    }

    {   // [FIX] имя честное: цикл включает destroy; уничтожение по id, а не внутри view.each()
        arc::World w; arc::ecs::EntityWorld ew(w);
        const int N = 1000;
        std::vector<entt::entity> ids;
        ids.reserve(N);
        bench::Run("entt deferred spawn+sync+destroy (ns/entity)", [&] {
            ids.clear();
            for (int i = 0; i < N; ++i)
                ids.push_back(arc::ecs::spawn_deferred(ew, Position{}, Velocity{}));
            w.sync_point();
            for (auto e : ids) ew.registry().destroy(e);
        }, double(N));
    }

    {   // мультивью
        arc::World w; arc::ecs::EntityWorld ew(w);
        const int N = 10000;
        for (int i = 0; i < N; ++i)
            arc::ecs::spawn(ew, Position{float(i), 0.f}, Velocity{1.f, 0.f});
        uint64_t sink = 0;
        bench::Run("entt view<Position,Velocity> each (ns/entity)", [&] {
            uint64_t s = 0;
            ew.registry().view<Position, Velocity>().each(
                [&](entt::entity, Position& p, Velocity& v) {
                    p.x += v.dx; s += uint64_t(p.x);
                });
            sink ^= s;
        }, double(N));
        bench::DoNotOptimize(sink);
    }

    {   // один компонент
        arc::World w; arc::ecs::EntityWorld ew(w);
        const int N = 10000;
        for (int i = 0; i < N; ++i) arc::ecs::spawn(ew, Position{float(i), 0.f});
        uint64_t sink = 0;
        bench::Run("entt view<Position> each (ns/entity)", [&] {
            uint64_t s = 0;
            ew.registry().view<Position>().each(
                [&](entt::entity, Position& p) { p.x += 1.f; s += uint64_t(p.x); });
            sink ^= s;
        }, double(N));
        bench::DoNotOptimize(sink);
    }

    {   // [FIX] batch готовится ОДИН раз снаружи; копия в spawn_deferred_batch — часть цены API
        arc::World w; arc::ecs::EntityWorld ew(w);
        const int N = 1000;
        std::vector<std::tuple<Position, Velocity>> src;
        src.reserve(N);
        for (int i = 0; i < N; ++i) src.emplace_back(Position{}, Velocity{});
        bench::Run("entt batch spawn+sync+destroy (ns/entity)", [&] {
            auto ids = arc::ecs::spawn_deferred_batch(ew, src);
            w.sync_point();
            for (auto e : ids) ew.registry().destroy(e);
        }, double(N));
    }

    {   // владеющая группа
        arc::World w; arc::ecs::EntityWorld ew(w);
        const int N = 10000;
        for (int i = 0; i < N; ++i)
            arc::ecs::spawn(ew, Position{float(i), 0.f}, Velocity{1.f, 0.f});
        auto grp = ew.registry().group<Position, Velocity>();
        uint64_t sink = 0;
        bench::Run("entt owning group each (ns/entity)", [&] {
            uint64_t s = 0;
            grp.each([&](entt::entity, Position& p, Velocity& v) {
                p.x += v.dx; s += uint64_t(p.x);
            });
            sink ^= s;
        }, double(N));
        bench::DoNotOptimize(sink);
    }

    bench::PrintAll();
    return 0;
}