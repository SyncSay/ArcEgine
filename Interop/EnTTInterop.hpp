#ifndef ARC_ENTT_HPP
#define ARC_ENTT_HPP

#include "../lib/entt.hpp"
#include "../Core/arc_core.hpp"
#include <cstdint>
#include <tuple>
#include <utility>
#include <vector>

namespace arc::ecs {

static_assert(sizeof(entt::entity) <= sizeof(uint32_t),
              "Lua-граница to_u32/from_u32: entt::entity шире 32 бит");

struct RegistryRef {
    entt::registry* reg = nullptr;
    explicit operator bool() const noexcept { return reg != nullptr; }
};

// Реестр принадлежит EntityWorld напрямую. Переживаемость относительно команд
// гарантирует деструктор: гасит очередь ДО разрушения реестра.
class EntityWorld {
public:
    explicit EntityWorld(arc::World& w) : w_(&w) {}
    EntityWorld(const EntityWorld&)            = delete;
    EntityWorld& operator=(const EntityWorld&) = delete;
    EntityWorld(EntityWorld&&)                 = delete;
    EntityWorld& operator=(EntityWorld&&)      = delete;

    // ВНИМАНИЕ: сливается ВСЯ очередь arc::World, включая команды других модулей
    // и других EntityWorld на том же World. Это глобальный барьер, а не локальный.
    ~EntityWorld() {
        while (w_->cmd.pending() != 0) w_->cmd.flush();
    }

    arc::World&     world()    noexcept { return *w_; }
    entt::registry& registry() noexcept { return reg_; }
    RegistryRef     ref()      noexcept { return RegistryRef{&reg_}; }
    void sync_point(uint32_t budget = arc::kInvalid) { w_->sync_point(budget); }

private:
    arc::World*    w_;
    entt::registry reg_;
};

// ── Немедленные: только в sync point ──
template <class... Cs>
entt::entity spawn(EntityWorld& w, Cs&&... cs) {
    auto& r = w.registry();
    const entt::entity e = r.create();
    ((void)r.emplace<std::decay_t<Cs>>(e, std::forward<Cs>(cs)), ...);
    return e;
}

// ── Отложенные: id сейчас, компоненты после flush ──
// create() выполняется сразу — это осознанная полу-отложенность: id нужен немедленно.
template <class... Cs>
entt::entity spawn_deferred(EntityWorld& w, Cs&&... cs) {
    auto* reg = &w.registry();
    const entt::entity e = reg->create();
    w.world().cmd.push([reg, e, tup = std::make_tuple(std::forward<Cs>(cs)...)]() mutable {
        if (!reg->valid(e)) return;
        std::apply([&](auto&&... x) {
            ((void)reg->emplace_or_replace<std::decay_t<Cs>>(e, std::move(x)), ...);
        }, tup);
    });
    return e;
}

template <class... Cs>
std::vector<entt::entity> spawn_deferred_batch(EntityWorld& w, std::vector<std::tuple<Cs...>> batch) {
    auto* reg = &w.registry();
    std::vector<entt::entity> entities;
    entities.reserve(batch.size());
    for (size_t i = 0; i < batch.size(); ++i) entities.push_back(reg->create());

    w.world().cmd.push([reg, entities, batch = std::move(batch)]() mutable {
        for (size_t i = 0; i < entities.size(); ++i) {
            auto e = entities[i];
            if (!reg->valid(e)) continue;
            std::apply([&](auto&&... x) {
                ((void)reg->emplace_or_replace<std::decay_t<Cs>>(e, std::move(x)), ...);
            }, batch[i]);
        }
    });
    return entities;
}

inline void despawn_deferred(EntityWorld& w, entt::entity e) {
    auto* reg = &w.registry();
    w.world().cmd.push([reg, e] { if (reg->valid(e)) reg->destroy(e); });
}

template <class C, class... A>
void emplace_deferred(EntityWorld& w, entt::entity e, A&&... a) {
    auto* reg = &w.registry();
    w.world().cmd.push([reg, e, tup = std::make_tuple(std::forward<A>(a)...)]() mutable {
        if (!reg->valid(e)) return;
        std::apply([&](auto&&... x) { reg->emplace_or_replace<C>(e, std::move(x)...); }, tup);
    });
}

template <class C>
void remove_deferred(EntityWorld& w, entt::entity e) {
    auto* reg = &w.registry();
    w.world().cmd.push([reg, e] {
        if (reg->valid(e) && reg->all_of<C>(e)) (void)reg->remove<C>(e);
    });
}

// view НЕ переживает структурную мутацию: f не имеет права трогать структуру.
template <class... Cs, class F>
void each(EntityWorld& w, F f) {
    for (auto t : w.registry().view<Cs...>().each()) std::apply(f, t);
}

// ── Рекламация тяжёлых ресурсов ──
// Требование к T: после move источник «пустой» (деструктор — no-op).
// [FIX] Reclaimer отключается от сигнала в деструкторе: раньше реестр переживал
// рекламатор и стрелял on_destroy по висячему указателю.
// Порядок объявления: EntityWorld, ЗАТЕМ Graveyard и Reclaimer.
template <class T, size_t Cap>
class Reclaimer {
public:
    explicit Reclaimer(arc::Graveyard<T, Cap>& gy) noexcept : gy_(&gy) {}
    Reclaimer(const Reclaimer&)            = delete;
    Reclaimer& operator=(const Reclaimer&) = delete;
    ~Reclaimer() { detach(); }

    void attach(entt::registry& r) {
        detach();
        r_ = &r;
        r.on_destroy<T>().template connect<&Reclaimer::on_destroy>(this);
    }

    void detach() noexcept {
        if (!r_) return;
        // если в твоей версии EnTT нет шаблонной формы — используй disconnect(this)
        r_->on_destroy<T>().template disconnect<&Reclaimer::on_destroy>(this);
        r_ = nullptr;
    }

    void on_destroy(entt::registry& r, entt::entity e) {
        auto* p = r.try_get<T>(e);
        if (!p) return;
        if (gy_->push(std::move(*p))) return;
        for (int i = 0; i < 64; ++i) {
            if (!gy_->pop_destroy()) break;
            if (gy_->push(std::move(*p))) return;
        }
        ++inline_destroyed_;
    }

    [[nodiscard]] uint64_t inline_destroyed() const noexcept { return inline_destroyed_; }

private:
    arc::Graveyard<T, Cap>* gy_;
    entt::registry*         r_ = nullptr;
    uint64_t                inline_destroyed_ = 0;
};

template <class T, size_t Cap>
void attach_reclaimer(entt::registry& r, Reclaimer<T, Cap>& rec) { rec.attach(r); }

// ── Граница Lua ──
inline uint32_t     to_u32(entt::entity e) noexcept { return static_cast<uint32_t>(e); }
inline entt::entity from_u32(uint32_t v)   noexcept { return static_cast<entt::entity>(v); }

inline bool alive(EntityWorld& w, uint32_t v) noexcept {
    const auto e = from_u32(v);
    if (e == entt::null) return false;            // [FIX] null не goes в valid()
    return w.registry().valid(e);
}

template <class... O> using Entity = arc::derived_t<entt::entity, O...>;

template <class... Cs>
auto spawn_tagged(EntityWorld& w, Cs&&... cs) {
    return Entity<arc::RootOrigin>{ spawn(w, std::forward<Cs>(cs)...) };
}

} // namespace arc::ecs

namespace arc {
template <> struct space_of<entt::entity>     : std::integral_constant<Space, Space::Host> {};
template <> struct space_of<ecs::RegistryRef> : std::integral_constant<Space, Space::Host> {};
}
#endif