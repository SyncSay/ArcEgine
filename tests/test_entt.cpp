#include "../Interop/EnTTInterop.hpp"
#include "../Core/bake.hpp"
#include "chek.hpp"

struct Position { float x = 0, y = 0; };
struct Velocity { float dx = 0, dy = 0; };

struct Heavy {
    inline static int live = 0;
    int id = -1;
    Heavy() = default;
    explicit Heavy(int i) : id(i) { ++live; }
    Heavy(Heavy&& o) noexcept : id(o.id) { o.id = -1; }
    Heavy(const Heavy&) = delete;
    Heavy& operator=(Heavy&& o) noexcept {
        if (id >= 0) --live; id = o.id; o.id = -1; return *this;
    }
    ~Heavy() { if (id >= 0) --live; }
};

static void spawn_and_read() {
    arc::World w; arc::ecs::EntityWorld ew(w);
    auto e = arc::ecs::spawn(ew, Position{1, 2}, Velocity{3, 4});
    CHECK(ew.registry().valid(e));
    CHECK(ew.registry().all_of<Position, Velocity>(e));
    CHECK(ew.registry().get<Position>(e).x == 1);
    ew.registry().destroy(e);
    CHECK(!ew.registry().valid(e));
}

// [FIX] тест переписан под реальную модель владения (реестр — член, не shared_ptr)
static void entity_world_drains_before_registry_dies() {
    arc::World w;
    {
        arc::ecs::EntityWorld ew(w);
        arc::ecs::spawn_deferred(ew, Heavy{9});
        CHECK(Heavy::live == 1);
    }
    CHECK(Heavy::live == 0);
    CHECK(w.cmd.pending() == 0);
}

static void deferred_spawn() {
    arc::World w; arc::ecs::EntityWorld ew(w);
    auto e = arc::ecs::spawn_deferred(ew, Position{5, 6});
    CHECK(ew.registry().valid(e));
    CHECK(!ew.registry().all_of<Position>(e));
    w.sync_point();
    CHECK(ew.registry().all_of<Position>(e));
    CHECK(ew.registry().get<Position>(e).y == 6);
}

static void deferred_despawn() {
    arc::World w; arc::ecs::EntityWorld ew(w);
    auto e = arc::ecs::spawn(ew, Position{});
    arc::ecs::despawn_deferred(ew, e);
    CHECK(ew.registry().valid(e));
    w.sync_point();
    CHECK(!ew.registry().valid(e));
}

static void stale_despawn_is_safe() {
    arc::World w; arc::ecs::EntityWorld ew(w);
    auto e = arc::ecs::spawn(ew, Position{});
    arc::ecs::despawn_deferred(ew, e);
    ew.registry().destroy(e);
    w.sync_point();
    CHECK(!ew.registry().valid(e));
}

static void fifo_spawn_then_despawn() {
    arc::World w; arc::ecs::EntityWorld ew(w);
    auto e = arc::ecs::spawn_deferred(ew, Position{1, 1});
    arc::ecs::despawn_deferred(ew, e);
    w.sync_point();
    CHECK(!ew.registry().valid(e));
}

static void generational_aba() {
    arc::World w; arc::ecs::EntityWorld ew(w);
    auto e1 = arc::ecs::spawn(ew, Position{});
    ew.registry().destroy(e1);
    auto e2 = arc::ecs::spawn(ew, Position{});
    CHECK(!ew.registry().valid(e1));
    CHECK(ew.registry().valid(e2));
}

static void deferred_emplace_remove() {
    arc::World w; arc::ecs::EntityWorld ew(w);
    auto e = arc::ecs::spawn(ew, Position{});
    arc::ecs::emplace_deferred<Velocity>(ew, e, Velocity{1, 2});
    CHECK(!ew.registry().all_of<Velocity>(e));
    w.sync_point();
    CHECK(ew.registry().all_of<Velocity>(e));
    arc::ecs::remove_deferred<Velocity>(ew, e);
    CHECK(ew.registry().all_of<Velocity>(e));
    w.sync_point();
    CHECK(!ew.registry().all_of<Velocity>(e));
}

static void reclaimer_defers_heavy() {
    arc::World w; arc::ecs::EntityWorld ew(w);
    arc::Graveyard<Heavy, 64> gy;
    arc::ecs::Reclaimer<Heavy, 64> rec(gy);
    arc::ecs::attach_reclaimer(ew.registry(), rec);
    auto e = arc::ecs::spawn(ew, Heavy{5});
    CHECK(Heavy::live == 1);
    ew.registry().destroy(e);
    CHECK(Heavy::live == 1);
    CHECK(gy.pop_destroy());
    CHECK(Heavy::live == 0);
}

// [REG] рекламатор умер раньше реестра -> обязан отключиться от сигнала
static void reclaimer_detaches_on_death() {
    arc::World w; arc::ecs::EntityWorld ew(w);
    arc::Graveyard<Heavy, 64> gy;
    {
        arc::ecs::Reclaimer<Heavy, 64> rec(gy);
        arc::ecs::attach_reclaimer(ew.registry(), rec);
        auto e = arc::ecs::spawn(ew, Heavy{1});
        ew.registry().destroy(e);
        CHECK(Heavy::live == 1);
        CHECK(gy.pop_destroy());
        CHECK(Heavy::live == 0);
    }
    auto e2 = arc::ecs::spawn(ew, Heavy{2});
    ew.registry().destroy(e2);
    CHECK(Heavy::live == 0);
}

static void reclaimer_overflow() {
    arc::World w; arc::ecs::EntityWorld ew(w);
    arc::Graveyard<Heavy, 2> gy;
    arc::ecs::Reclaimer<Heavy, 2> rec(gy);
    arc::ecs::attach_reclaimer(ew.registry(), rec);
    for (int i = 0; i < 32; ++i) {
        auto e = arc::ecs::spawn(ew, Heavy{i});
        ew.registry().destroy(e);
    }
    while (gy.pop_destroy()) {}
    CHECK(Heavy::live == 0);
    CHECK(rec.inline_destroyed() == 0);
}

static void iteration() {
    arc::World w; arc::ecs::EntityWorld ew(w);
    for (int i = 0; i < 10; ++i)
        arc::ecs::spawn(ew, Position{float(i), 0}, Velocity{1, 0});
    int n = 0;
    arc::ecs::each<Position, Velocity>(ew, [&](entt::entity, Position& p, Velocity& v) {
        p.x += v.dx; ++n;
    });
    CHECK(n == 10);
}

static void world_isolation_registries() {
    arc::World w1, w2;
    arc::ecs::EntityWorld a(w1), b(w2);
    arc::ecs::spawn(a, Position{1, 1});
    CHECK(a.registry().view<Position>().size() == 1);
    CHECK(b.registry().view<Position>().size() == 0);
}

static void provenance_through_edge() {
    arc::World w; arc::ecs::EntityWorld ew(w);
    auto e = arc::ecs::spawn(ew, Position{7, 8});
    auto read_pos = arc::edge([](arc::ecs::RegistryRef r, entt::entity en) {
        return r.reg->get<Position>(en);
    });
    auto v = read_pos(ew.ref(), e);
    static_assert(std::is_same_v<arc::payload_t<decltype(v)>, Position>);
    static_assert(std::tuple_size_v<typename arc::origins_of<decltype(v)>::type> == 3);
    CHECK(v.x == 7);

    auto tagged = arc::ecs::spawn_tagged(ew, Position{});
    static_assert(std::is_same_v<arc::payload_t<decltype(tagged)>, entt::entity>);
    CHECK(ew.registry().valid(arc::take(std::move(tagged))));
}

static void bake_integration() {
    arc::World w; arc::ecs::EntityWorld ew(w);
    auto e = arc::ecs::spawn(ew, Position{3, 4});
    bake::GraphBuilder gb;
    auto rr = gb.add_root<arc::ecs::RegistryRef>("registry");
    auto er = gb.add_root<entt::entity>("entity");
    auto pr = gb.add<Position>("read_pos",
        [](arc::ecs::RegistryRef r, entt::entity en) { return r.reg->get<Position>(en); }, rr, er);
    gb.mark_output(pr);
    bake::Executor ex(bake::bake(gb));
    auto ref = ew.ref();
    Position out{};
    ex.bind_root(rr, &ref);
    ex.bind_root(er, &e);
    ex.bind_output(pr, &out);
    CHECK(bool(ex.run()));
    CHECK(out.x == 3 && out.y == 4);
}

static void lua_boundary() {
    arc::World w; arc::ecs::EntityWorld ew(w);
    auto e = arc::ecs::spawn(ew, Position{});
    const uint32_t raw = arc::ecs::to_u32(e);
    CHECK(arc::ecs::alive(ew, raw));
    ew.registry().destroy(e);
    CHECK(!arc::ecs::alive(ew, raw));
    CHECK(!arc::ecs::alive(ew, arc::kInvalid));      // [REG] null-граница
}

int main() {
    RUN(spawn_and_read);
    RUN(entity_world_drains_before_registry_dies);
    RUN(deferred_spawn);
    RUN(deferred_despawn);
    RUN(stale_despawn_is_safe);
    RUN(fifo_spawn_then_despawn);
    RUN(generational_aba);
    RUN(deferred_emplace_remove);
    RUN(reclaimer_defers_heavy);
    RUN(reclaimer_detaches_on_death);
    RUN(reclaimer_overflow);
    RUN(iteration);
    RUN(world_isolation_registries);
    RUN(provenance_through_edge);
    RUN(bake_integration);
    RUN(lua_boundary);
    return TEST_SUMMARY();
}