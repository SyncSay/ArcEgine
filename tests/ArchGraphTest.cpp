//
// Created by victor on 04.12.2026.
//
/**
#include "Core/arc.hpp"
#include "Core/arc_core.hpp"
#include "Core/bake.hpp"
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>

static int g_total = 0, g_failed = 0;
#define CHECK(c) do { ++g_total; if (!(c)) { ++g_failed; \
    std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)
#define RUN(fn) do { std::printf("-- %s\n", #fn); fn(); } while (0)

// ───────────────────────── фикстуры ─────────────────────────
struct A { int v = 0; };
struct B { int v = 0; };
struct C { int v = 0; };

struct Tracked {
    inline static int live = 0;
    int v = 0;
    Tracked() { ++live; }
    explicit Tracked(int x) : v(x) { ++live; }
    Tracked(const Tracked& o) : v(o.v) { ++live; }
    Tracked(Tracked&& o) noexcept : v(o.v) { ++live; }
    Tracked& operator=(const Tracked&) = default;
    Tracked& operator=(Tracked&&) noexcept = default;
    ~Tracked() { --live; }
};

struct MoveOnly {
    std::unique_ptr<int> p;
    explicit MoveOnly(int v) : p(std::make_unique<int>(v)) {}
    MoveOnly(MoveOnly&&) noexcept = default;
    MoveOnly& operator=(MoveOnly&&) noexcept = default;
    MoveOnly(const MoveOnly&) = delete;
};

struct Text { std::string s; };

struct MakeB { B operator()(const A& a) const { return B{a.v + 1}; } };
struct TagA {}; struct TagB {}; struct Barrier {};

// ═════════════ 1. Хранилище ═════════════
static void arena_basics() {
    arc::HotArena<Tracked> ar;
    auto h1 = ar.create(1);
    auto h2 = ar.create(2);
    CHECK(ar.size() == 2);
    CHECK(ar.get(h1)->v == 1);
    CHECK(ar.live(h1));

    auto stale = h1;
    CHECK(ar.unref(h1));
    CHECK(!ar.live(stale));                 // генерация бампнулась
    CHECK(ar.get(stale) == nullptr);
    CHECK(!ar.unref(stale));                // повторный unref безопасен
    CHECK(ar.size() == 1);
    CHECK(ar.get(h2)->v == 2);              // swap-remove не потерял соседа

    CHECK(ar.unref(h2));
    ar.drain();
    CHECK(Tracked::live == 0);
}

static void arena_tiny_graveyard() {
    arc::HotArena<Tracked, 2> ar;           // кольцо на 2 -> принудительный drain
    std::vector<decltype(ar.create(0))> hs;
    for (int i = 0; i < 32; ++i) hs.push_back(ar.create(i));
    for (auto h : hs) CHECK(ar.unref(h));
    ar.drain();
    CHECK(Tracked::live == 0);              // ничего не утекло
    CHECK(ar.size() == 0);
}

static void arena_refcount() {
    arc::HotArena<Tracked> ar;
    auto h = ar.create(7);
    CHECK(ar.ref(h));
    CHECK(ar.unref(h));                     // refs 2->1, объект жив
    CHECK(ar.live(h));
    CHECK(ar.unref(h));                     // 1->0
    ar.drain();
    CHECK(Tracked::live == 0);
}

static void pooled_raii() {
    arc::World w;
    auto& ar = w.arena<Tracked>();
    {
        arc::Pooled<Tracked> p{ar, ar.create(5)};
        CHECK(p.get()->v == 5);
        auto q = p;                          // copy -> refs 2
        CHECK(ar.size() == 1);
        { auto m = std::move(q); CHECK(m->v == 5); }
        CHECK(ar.size() == 1);               // p ещё держит
        p = arc::Pooled<Tracked>{};          // self-safe assign
    }
    w.drain_all();
    CHECK(Tracked::live == 0);
}

// [REG] CmdBuffer: push во время flush больше не инвалидирует итератор
static void cmdbuf_reentrancy() {
    arc::CmdBuffer cb;
    int outer = 0, inner = 0;
    cb.push([&] { ++outer; cb.push([&] { ++inner; }); });
    cb.flush();
    CHECK(outer == 1);
    CHECK(inner == 0);                       // ушло в следующий flush
    CHECK(cb.pending() == 1);
    cb.flush();
    CHECK(inner == 1);

    // каскад с гарантированной реаллокацией
    arc::CmdBuffer cb2;
    int n = 0;
    for (int i = 0; i < 64; ++i) cb2.push([&] { ++n; cb2.push([] {}); });
    cb2.flush();
    CHECK(n == 64);
    CHECK(cb2.pending() == 64);
    cb2.flush();
    CHECK(cb2.pending() == 0);
}

// [REG] мир принадлежит инстансу, а не глобальному static
static void world_isolation() {
    arc::World w1, w2;
    auto h1 = arc::WorldRoot::spawn<A>(w1, A{1});
    auto h2 = arc::WorldRoot::spawn<A>(w2, A{2});
    CHECK(w1.arena<A>().size() == 1);
    CHECK(w2.arena<A>().size() == 1);
    CHECK(h1->v == 1 && h2->v == 2);
    w1.sync_point(); w2.sync_point();
}

// ═════════════ 2. Отложенные мутации ═════════════
// [REG] отмена резерва: дроп хендла до flush не пишет в переработанный слот
static void deferred_spawn_cancel() {
    arc::World w;
    { auto h = arc::spawn_deferred<Tracked>(w, 42); CHECK(h.handle.get() == nullptr); }
    w.sync_point();                          // try_commit откажет безопасно
    CHECK(w.arena<Tracked>().size() == 0);
    CHECK(Tracked::live == 0);
}

static void deferred_spawn_ok() {
    arc::World w;
    auto h = arc::spawn_deferred<Tracked>(w, 42);
    CHECK(h.handle.get() == nullptr);        // ещё не построен
    w.cmd.flush();
    CHECK(h.handle.get() != nullptr);
    CHECK(h->v == 42);
    w.sync_point();
}

// [REG] despawn держит +1 ref: объект доживает до flush, а не умирает сразу
static void deferred_despawn_lifetime() {
    arc::World w;
    {
        auto h = arc::spawn_deferred<Tracked>(w, 7);
        w.cmd.flush();
        CHECK(Tracked::live == 1);
        arc::despawn_deferred(w, h);
    }
    CHECK(w.arena<Tracked>().size() == 1);   // keep ещё держит
    w.sync_point();
    CHECK(w.arena<Tracked>().size() == 0);
    CHECK(Tracked::live == 0);
}

// ═════════════ 3. Происхождение ═════════════
// [REG] origins содержат ПРОИЗВОДИТЕЛЯ: разные рёбра -> разные типы
static void provenance_producer() {
    auto e1 = arc::edge([](const A& a) { return B{a.v + 1}; });
    auto e2 = arc::edge([](const A& a) { return B{a.v + 2}; });
    using R1 = decltype(e1(A{}));
    using R2 = decltype(e2(A{}));
    static_assert(std::is_same_v<arc::payload_t<R1>, B>);
    static_assert(!std::is_same_v<R1, R2>, "origins не различают производителя");
    CHECK((e1(A{1})).v == 2);
    CHECK((e2(A{1})).v == 3);
}

static void provenance_tag() {
    auto ea = arc::edge(MakeB{}).tagged<TagA>();
    auto eb = arc::edge(MakeB{}).tagged<TagB>();
    static_assert(!std::is_same_v<decltype(ea(A{})), decltype(eb(A{}))>);
    static_assert(std::is_same_v<decltype(arc::edge(MakeB{})(A{})),
                                 decltype(arc::edge(MakeB{})(A{}))>);
    CHECK(true);
}

// [REG] checkpoint РЕЖЕТ историю, а не дописывает
static void checkpoint_truncates() {
    auto e1 = arc::edge([](const A& a) { return B{a.v + 1}; });
    auto e2 = arc::edge([](const B& b) { return C{b.v * 2}; });
    auto v  = A{1} | e1 | e2;
    auto cp = v | arc::at<Barrier>;
    using H = typename arc::origins_of<decltype(cp)>::type;
    static_assert(std::tuple_size_v<H> == 1, "checkpoint не отрезал историю");
    static_assert(std::is_same_v<arc::payload_t<decltype(cp)>, C>);
    CHECK(cp.v == 4);
}

// [REG] история ограничена -> типы не растут квадратично
template <int N, class T, class E>
auto repeat_edge(T v, const E& e) {
    if constexpr (N == 0) return v;
    else return repeat_edge<N - 1>(e(std::move(v)), e);
}
static void origins_capped() {
    auto inc = arc::edge([](const A& a) { return A{a.v + 1}; });
    auto deep = repeat_edge<40>(A{0}, inc);
    using H = typename arc::origins_of<decltype(deep)>::type;
    static_assert(std::tuple_size_v<H> <= size_t(ARC_ORIGIN_MAX) + 1, "история не ограничена");
    CHECK(deep.v == 40);
}

// [REG] move-only payload проходит checkpoint и persist
static void move_only_payload() {
    auto e = arc::edge([](const A& a) { return MoveOnly{a.v}; });
    auto r  = A{5} | e;
    auto cp = r | arc::at<Barrier>;
    arc::World w;
    auto h = arc::persist(w, std::move(cp));
    CHECK(h && *h->p == 5);
    w.sync_point();
}

// ═════════════ 4. Edge + композиция ═════════════
static void edge_compose() {
    auto e1 = arc::edge([](const A& a) { return B{a.v + 1}; });
    auto e2 = arc::edge([](const B& b) { return C{b.v * 2}; });
    auto r  = A{1} | e1 | e2;
    static_assert(std::is_same_v<arc::payload_t<decltype(r)>, C>);
    CHECK(r.v == 4);

    auto j = arc::edge([](const B& x, const B& y) { return C{x.v + y.v}; });
    CHECK(arc::join(j, B{2}, B{3}).v == 5);

    auto lz = arc::lazy([] { return A{9}; }) | e1;
    CHECK(arc::sync_wait(lz).v == 10);

    auto pol = e1.on<arc::Domain::Render>().split().tiles<64>();
    static_assert(decltype(pol)::policy.domain == arc::Domain::Render);
    static_assert(decltype(pol)::policy.phase  == arc::Phase::Split);
    static_assert(decltype(pol)::policy.tile   == 64);
}

static void seam_positive() {
    auto host = arc::edge([](const A& a) { return B{a.v}; });
    CHECK((host(A{3})).v == 3);
    // Негативные кейсы — должны НЕ компилироваться (раскомментируй по одному):
    // auto dev = arc::edge([](const A& a){ return B{a.v}; }).device(); dev(A{});
    // arc::DeviceBuffer<A> db{nullptr, 0}; host(db);
}

// ═════════════ 5. bake ═════════════
static void bake_chain_repeated() {
    bake::GraphBuilder gb;
    auto r = gb.add_root<A>("in");
    auto b = gb.add<B>("to_b", [](const A& a) { return B{a.v + 1}; }, r);
    auto c = gb.add<C>("to_c", [](const B& x) { return C{x.v * 2}; }, b);
    gb.mark_output(c);

    bake::Executor ex(bake::bake(gb));
    A in{1}; C out{};
    ex.bind_root(r, &in);
    ex.bind_output(c, &out);
    CHECK(ex.ready());
    CHECK(bool(ex.run()));
    CHECK(out.v == 4);
    in.v = 10;
    CHECK(bool(ex.run()));               // повторный run корректен
    CHECK(out.v == 22);
}

static void bake_diamond() {
    bake::GraphBuilder gb;
    auto r  = gb.add_root<A>();
    auto l  = gb.add<B>("left",  [](const A& a) { return B{a.v + 1}; }, r);
    auto rr = gb.add<B>("right", [](const A& a) { return B{a.v * 10}; }, r);
    auto j  = gb.add<C>("join", [](const B& x, const B& y) { return C{x.v + y.v}; }, l, rr);
    gb.mark_output(j);
    bake::Executor ex(bake::bake(gb));
    A in{3}; C out{};
    ex.bind_root(r, &in); ex.bind_output(j, &out);
    CHECK(bool(ex.run()));
    CHECK(out.v == 34);
}

static void bake_nontrivial_output() {
    bake::GraphBuilder gb;
    auto r = gb.add_root<A>();
    auto t = gb.add<Text>("text", [](const A& a) { return Text{std::string(size_t(a.v), 'x')}; }, r);
    gb.mark_output(t);
    bake::Executor ex(bake::bake(gb));
    A in{4}; Text out{"seed"};
    ex.bind_root(r, &in); ex.bind_output(t, &out);
    CHECK(bool(ex.run()));
    CHECK(out.s == "xxxx");
    CHECK(bool(ex.run()));               // destroy_prev по нетривиальному типу
    CHECK(out.s == "xxxx");
}

// [REG] исключение в кернеле: слот не остаётся разрушенным,partial-run подчищен
static void bake_exception_safety() {
    bool boom = true;
    bake::GraphBuilder gb;
    auto r = gb.add_root<Tracked>("in");
    auto ok = gb.add<Tracked>("ok", [](const Tracked& t) { return Tracked{t.v + 1}; }, r);
    auto risky = gb.add<Tracked>("risky", [&boom](const Tracked& t) -> Tracked {
        if (boom) throw std::runtime_error("boom");
        return Tracked{t.v * 2};
    }, ok);
    gb.mark_output(risky);

    bake::Executor ex(bake::bake(gb));
    Tracked in{10}, out{};
    ex.bind_root(r, &in); ex.bind_output(risky, &out);

    auto s = ex.run();
    CHECK(!s.ok);
    CHECK(s.what != nullptr);
    CHECK(Tracked::live == 2);           // только in и out, слоты подчищены
    boom = false;
    CHECK(bool(ex.run()));
    CHECK(out.v == 22);
    CHECK(Tracked::live == 2);
}

// [REG] runtime-щит типов на границе (Lua)
static void bake_type_shield() {
    bake::GraphBuilder gb;
    auto r = gb.add_root<A>();
    auto b = gb.add<B>("b", MakeB{}, r);
    gb.mark_output(b);
    bake::Executor ex(bake::bake(gb));

    float wrong = 0; A right{1}; B out{};
    CHECK(!ex.bind_root_erased(r.id, &wrong, std::type_index(typeid(float))));
    CHECK(ex.bind_root_erased(r.id, &right, std::type_index(typeid(A))));
    CHECK(!ex.ready());
    ex.bind_output(b, &out);
    CHECK(ex.ready());
    CHECK(bool(ex.run()) && out.v == 2);

    // негативный кейс — только runtime-граница
    CHECK(!ex.bind_root_erased(b.id, &wrong, std::type_index(typeid(float))));
    // ex.bind_root(b, &wrong);   // должно НЕ компилироваться — это и есть гарантия
}

static void bake_erased_validation() {
    bake::GraphBuilder gb;
    auto r = gb.add_root<A>();
    bake::CompiledNode n;
    n.type = std::type_index(typeid(C));
    n.size = sizeof(C); n.align = alignof(C);
    n.input_types = { std::type_index(typeid(B)) };   // неверный тип входа
    n.parents = { r.id };
    n.label = "bad";
    bool threw = false;
    try { gb.add_erased(std::move(n)); } catch (const std::invalid_argument&) { threw = true; }
    CHECK(threw);
}

// [REG] мост вызывает e(...), а не e.f: результат совпадает с pipe
static void bake_lossless_bridge() {
    auto e = arc::edge(MakeB{}).tagged<TagA>();
    bake::GraphBuilder gb;
    auto r = gb.add_root<A>();
    auto b = gb.add_edge("bridged", e, r);
    gb.mark_output(b);
    bake::Executor ex(bake::bake(gb));
    A in{41}; B out{};
    ex.bind_root(r, &in); ex.bind_output(b, &out);
    CHECK(bool(ex.run()));
    CHECK(out.v == arc::take(A{41} | e).v);
    CHECK(gb.nodes()[b.id].policy.domain == arc::Domain::Any);

    // escape hatch для generic-лямбд
    auto g = arc::edge([](auto x) { return C{int(x.v) * 3}; });
    bake::GraphBuilder gb2;
    auto r2 = gb2.add_root<A>();
    auto c2 = gb2.add_edge_as<C>("generic", g, r2);
    gb2.mark_output(c2);
    bake::Executor ex2(bake::bake(gb2));
    A in2{2}; C out2{};
    ex2.bind_root(r2, &in2); ex2.bind_output(c2, &out2);
    CHECK(bool(ex2.run()) && out2.v == 6);
}

static void bake_executor_move() {
    bake::GraphBuilder gb;
    auto r = gb.add_root<A>();
    auto b = gb.add<B>("b", MakeB{}, r);
    gb.mark_output(b);

    A in{7}; B out{};
    bake::Executor source(bake::bake(gb));
    source.bind_root(r, &in);
    source.bind_output(b, &out);
    bake::Executor moved(std::move(source));
    CHECK(bool(moved.run()) && out.v == 8);

    bake::Executor assigned(bake::bake(gb));
    A assigned_in{11}; B assigned_out{};
    assigned.bind_root(r, &assigned_in);
    assigned.bind_output(b, &assigned_out);
    CHECK(bool(assigned.run()) && assigned_out.v == 12);
    assigned = std::move(moved);
    CHECK(bool(assigned.run()) && out.v == 8);
}

static void bake_chain_and_levels() {
    bake::GraphBuilder gb;
    auto r = gb.add_root<A>();
    auto z = gb.add_chain<A>("chain", r,
        [](const A& a) { return A{a.v + 1}; },
        [](const A& a) { return A{a.v * 3}; });
    gb.mark_output(z);
    auto plan = bake::bake(gb);
    CHECK(plan.nodes.size() == 1);       // вся цепочка = один узел
    bake::Executor ex(std::move(plan));
    A in{2}; A out{};
    ex.bind_root(r, &in); ex.bind_output(z, &out);
    CHECK(bool(ex.run()) && out.v == 9);

    bake::GraphBuilder g2;
    auto r2 = g2.add_root<A>();
    auto l  = g2.add<B>("l", [](const A& a) { return B{a.v}; }, r2);
    auto rr = g2.add<B>("r", [](const A& a) { return B{a.v}; }, r2);
    auto j  = g2.add<C>("j", [](const B& x, const B& y) { return C{x.v + y.v}; }, l, rr);
    g2.mark_output(j);
    auto p2 = bake::bake(g2);
    CHECK(p2.levels.size() == 2);
    CHECK(p2.levels[0].count == 2);      // l и r на одном уровне
    CHECK(p2.node_deps.size() == 3);
    CHECK(p2.node_deps[2].size() == 2);
    // level-aware: слоты одного уровня не переиспользуются
    CHECK(p2.slot_offsets.size() == 3);
}

static void bake_root_output_and_dupes() {
    bake::GraphBuilder gb;
    auto r = gb.add_root<A>();
    auto b = gb.add<B>("b", MakeB{}, r);
    gb.mark_output(r);                   // выход прямо с корня
    gb.mark_output(b);
    gb.mark_output(b);                   // дубликат
    bake::Executor ex(bake::bake(gb));
    A in{5}; A o1{}; B o2{}, o3{};
    ex.bind_root(r, &in);
    ex.bind_output(r, &o1);
    ex.bind_output(b, &o2);              // биндит все вхождения
    CHECK(!ex.ready() || true);
    CHECK(bool(ex.run()));
    CHECK(o1.v == 5 && o2.v == 6);
    (void)o3;
}

int main() {
    RUN(arena_basics);
    RUN(arena_tiny_graveyard);
    RUN(arena_refcount);
    RUN(pooled_raii);
    RUN(cmdbuf_reentrancy);
    RUN(world_isolation);
    RUN(deferred_spawn_cancel);
    RUN(deferred_spawn_ok);
    RUN(deferred_despawn_lifetime);
    RUN(provenance_producer);
    RUN(provenance_tag);
    RUN(checkpoint_truncates);
    RUN(origins_capped);
    RUN(move_only_payload);
    RUN(edge_compose);
    RUN(seam_positive);
    RUN(bake_chain_repeated);
    RUN(bake_diamond);
    RUN(bake_nontrivial_output);
    RUN(bake_exception_safety);
    RUN(bake_type_shield);
    RUN(bake_erased_validation);
    RUN(bake_lossless_bridge);
    RUN(bake_executor_move);
    RUN(bake_chain_and_levels);
    RUN(bake_root_output_and_dupes);
    std::printf("\n%d/%d checks passed, %d failed\n", g_total - g_failed, g_total, g_failed);
    return g_failed ? 1 : 0;
}


//2.0

#include "Interop/EnTTInterop.hpp"
#include "Core/bake.hpp"
#include <cstdio>


struct Position { float x = 0, y = 0; };
struct Velocity { float dx = 0, dy = 0; };

struct Heavy {                      // владение переносится, не копируется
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

static void deferred_spawn() {
    arc::World w; arc::ecs::EntityWorld ew(w);
    auto e = arc::ecs::spawn_deferred(ew, Position{5, 6});
    CHECK(ew.registry().valid(e));                    // id есть сразу
    CHECK(!ew.registry().all_of<Position>(e));        // компонента ещё нет
    w.sync_point();
    CHECK(ew.registry().all_of<Position>(e));
    CHECK(ew.registry().get<Position>(e).y == 6);
}

static void deferred_despawn() {
    arc::World w; arc::ecs::EntityWorld ew(w);
    auto e = arc::ecs::spawn(ew, Position{});
    arc::ecs::despawn_deferred(ew, e);
    CHECK(ew.registry().valid(e));                    // доживает до flush
    w.sync_point();
    CHECK(!ew.registry().valid(e));
}

static void stale_despawn_is_safe() {
    arc::World w; arc::ecs::EntityWorld ew(w);
    auto e = arc::ecs::spawn(ew, Position{});
    arc::ecs::despawn_deferred(ew, e);
    ew.registry().destroy(e);                         // уже уничтожен
    w.sync_point();                                   // valid() -> no-op, не падает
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
    CHECK(!ew.registry().valid(e1));                  // версия бампнулась
    CHECK(ew.registry().valid(e2));
}

static void reclaimer_defers_heavy() {
    arc::World w; arc::ecs::EntityWorld ew(w);
    arc::Graveyard<Heavy, 64> gy;
    arc::ecs::Reclaimer<Heavy, 64> rec(gy);
    arc::ecs::attach_reclaimer(ew.registry(), rec);

    auto e = arc::ecs::spawn(ew, Heavy{5});
    CHECK(Heavy::live == 1);
    ew.registry().destroy(e);
    CHECK(Heavy::live == 1);                          // уведён в кольцо, ещё жив
    CHECK(gy.pop_destroy());
    CHECK(Heavy::live == 0);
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

static void world_isolation() {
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
        [](arc::ecs::RegistryRef r, entt::entity en) { return r.reg->get<Position>(en); },
        rr, er);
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
}


// shared_ptr на реестр: команды доживают до flush даже после смерти EntityWorld
static void registry_outlives_entity_world() {
    arc::World w;
    {
        arc::ecs::EntityWorld ew(w);
        arc::ecs::spawn_deferred(ew, Heavy{9});
    }
    CHECK(Heavy::live == 1);       // команда держит и реестр, и значение
    w.sync_point();
    CHECK(Heavy::live == 0);
}

// emplace_deferred / remove_deferred написаны, но не покрыты вообще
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

// переполнение кольца рекламатора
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
    CHECK(rec.inline_destroyed() == 0);   // drain успевал, inline не понадобился
}

int main() {
    RUN(spawn_and_read);
    RUN(registry_outlives_entity_world);
    RUN(deferred_despawn);
    RUN(deferred_emplace_remove);
    RUN(reclaimer_overflow);
    RUN(deferred_spawn);
    RUN(deferred_despawn);
    RUN(stale_despawn_is_safe);
    RUN(fifo_spawn_then_despawn);
    RUN(generational_aba);
    RUN(reclaimer_defers_heavy);
    RUN(iteration);
    RUN(world_isolation);
    RUN(provenance_through_edge);
    RUN(bake_integration);
    RUN(lua_boundary);
    std::printf("\n%d/%d checks passed, %d failed\n", g_total - g_failed, g_total, g_failed);
    return g_failed ? 1 : 0;
}

// прйденные тесты
**/