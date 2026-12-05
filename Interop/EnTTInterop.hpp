#ifndef ARC_ENTT_HPP
#define ARC_ENTT_HPP
#include "../lib/entt.hpp"
#include "../Core/arc_core.hpp"
#include <tuple>
#include <utility>

namespace arc::ecs {

// Capability-хендл: тривиально копируемый -> годится как bake root.
// Сам registry не может быть root: он некопируемый, а add_root требует copy.
struct RegistryRef {
    entt::registry* reg = nullptr;
    explicit operator bool() const noexcept { return reg != nullptr; }
};

// Реестр принадлежит EntityWorld напрямую — эксклюзивное владение, как у арен.
// Никаких shared_ptr: переживаемость реестра относительно команд гарантирует
// деструктор, который гасит очередь ДО разрушения реестра.
//
// ВАЖНО: некопируемый и неперемещаемый — команды держат &reg_ сырым указателем.
class EntityWorld {
public:
    explicit EntityWorld(arc::World& w) : w_(&w) {}

    EntityWorld(const EntityWorld&)            = delete;
    EntityWorld& operator=(const EntityWorld&) = delete;
    EntityWorld(EntityWorld&&)                 = delete;
    EntityWorld& operator=(EntityWorld&&)      = delete;

    // Уничтожение мира сущностей — точка синхронизации.
    // Фикспойнт: гасим ВСЕ команды, пока реестр ещё жив, включая каскадные.
    ~EntityWorld() {
        while (w_->cmd.pending() != 0) w_->cmd.flush();
    }

    arc::World&     world()    noexcept { return *w_; }
    entt::registry& registry() noexcept { return reg_; }
    RegistryRef     ref()      noexcept { return RegistryRef{&reg_}; }

    void sync_point(uint32_t budget = kInvalid) { w_->sync_point(budget); }

private:
    arc::World*    w_;
    entt::registry reg_;   // разрушается ПОСЛЕ тела деструктора
};

// ── Немедленные операции: ТОЛЬКО в sync point ──
template <class... Cs>
entt::entity spawn(EntityWorld& w, Cs&&... cs) {
    auto& r = w.registry();
    const entt::entity e = r.create();
    ((void)r.emplace<std::decay_t<Cs>>(e, std::forward<Cs>(cs)), ...);
    return e;
}

    template <class... Cs>
    std::vector<entt::entity> spawn_deferred_batch(
        EntityWorld& w,
        std::vector<std::tuple<Cs...>> batch)
{
    auto* reg = &w.registry();
    std::vector<entt::entity> entities;
    entities.reserve(batch.size());
    for (size_t i = 0; i < batch.size(); ++i) {
        entities.push_back(reg->create());
    }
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

// ── Отложенные: id сейчас, компоненты после flush ──
// Захватываем реестр СЫРЫМ указателем: его переживаемость обеспечивает
// ~EntityWorld (фикспойнт-слив очереди до разрушения реестра).
template <class... Cs>
entt::entity spawn_deferred(EntityWorld& w, Cs&&... cs) {
    auto* reg = &w.registry();
    const entt::entity e = reg->create();
    w.world().cmd.push([reg, e, tup = std::make_tuple(std::forward<Cs>(cs)...)]() mutable {
        if (!reg->valid(e)) return;                       // отменён до flush
        std::apply([&](auto&&... x) {
            ((void)reg->emplace_or_replace<std::decay_t<Cs>>(e, std::move(x)), ...);
        }, tup);
    });
    return e;
}

// valid() проверяет версию -> ABA-безопасно, повторный despawn не упадёт.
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

// ── Итерация. view НЕ переживает структурную мутацию ──
// f не имеет права трогать структуру; для этого есть *_deferred.
template <class... Cs, class F>
void each(EntityWorld& w, F f) {
    for (auto t : w.registry().view<Cs...>().each()) std::apply(f, t);
}

// ── Тяжёлые ресурсы: EnTT разрушает сразу, мы уводим в Graveyard ──
// Требование к T: после move источник обязан быть «пустым» (dtor — no-op).
template <class T, size_t Cap>
class Reclaimer {
public:
    explicit Reclaimer(arc::Graveyard<T, Cap>& gy) noexcept : gy_(&gy) {}
    void on_destroy(entt::registry& r, entt::entity e) {
        auto* p = r.try_get<T>(e);
        if (!p) return;
        if (gy_->push(std::move(*p))) return;
        for (int i = 0; i < 64; ++i) {
            if (!gy_->pop_destroy()) break;
            if (gy_->push(std::move(*p))) return;
        }
        ++inline_destroyed_;      // крайний случай: EnTT разрушит сам
    }
    [[nodiscard]] uint64_t inline_destroyed() const noexcept { return inline_destroyed_; }
private:
    arc::Graveyard<T, Cap>* gy_;
    uint64_t inline_destroyed_ = 0;
};

template <class T, size_t Cap>
void attach_reclaimer(entt::registry& r, Reclaimer<T, Cap>& rec) {
    r.on_destroy<T>().template connect<&Reclaimer<T, Cap>::on_destroy>(&rec);
}

// ── Граница Lua: сущность — это число, валидность проверяется отдельно ──
inline uint32_t     to_u32(entt::entity e) noexcept { return static_cast<uint32_t>(e); }
inline entt::entity from_u32(uint32_t v)   noexcept { return static_cast<entt::entity>(v); }
inline bool alive(EntityWorld& w, uint32_t v) noexcept { return w.registry().valid(from_u32(v)); }

// Сущность с происхождением: Boxed<entt::entity, O...>, ноль накладных.
template <class... O> using Entity = arc::derived_t<entt::entity, O...>;

template <class... Cs>
auto spawn_tagged(EntityWorld& w, Cs&&... cs) {
    return Entity<arc::RootOrigin>{ spawn(w, std::forward<Cs>(cs)...) };
}

} // namespace arc::ecs

namespace arc {
template <> struct space_of<entt::entity>     : std::integral_constant<Space, Space::Host> {};
template <> struct space_of<ecs::RegistryRef> : std::integral_constant<Space, Space::Host> {};

// После патча owner_domain раскомментируй:
// template <> struct owner_domain<entt::entity>     : std::integral_constant<Domain, Domain::Any> {};
// template <> struct owner_domain<ecs::RegistryRef> : std::integral_constant<Domain, Domain::CPU> {};
}
#endif