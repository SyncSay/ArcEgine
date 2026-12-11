#ifndef ARC_CORE_HPP
#define ARC_CORE_HPP

#include "arc.hpp"
#include <cstddef>
#include <cstdio>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#ifndef ARC_ORIGIN_MAX
#define ARC_ORIGIN_MAX 24
#endif

namespace arc {

// ═══════════ 1. Происхождение: плоское, ноль байт ═══════════
template <class P, class... O>
struct Derived : P { using payload = P; using origins = std::tuple<O...>; };

template <class P, class... O>
struct Boxed {
    P value;
    using payload = P; using origins = std::tuple<O...>;
    explicit operator const P&() const noexcept { return value; }
    explicit operator P&()       noexcept { return value; }
};

template <class P, bool Ok, class... O> struct Pick { using type = Boxed<P, O...>; };
template <class P, class... O> struct Pick<P, true, O...> { using type = Derived<P, O...>; };

template <class P, class... O>
using derived_t = typename Pick<P,
    std::is_class_v<P> && !std::is_final_v<P> && !std::is_abstract_v<P>, O...>::type;

template <class T> struct is_derived : std::false_type {};
template <class P, class... O> struct is_derived<Derived<P,O...>> : std::true_type {};
template <class P, class... O> struct is_derived<Boxed<P,O...>>   : std::true_type {};
template <class T> inline constexpr bool is_derived_v = is_derived<std::decay_t<T>>::value;

template <class T> struct payload_of { using type = std::decay_t<T>; };
template <class P, class... O> struct payload_of<Derived<P,O...>> { using type = P; };
template <class P, class... O> struct payload_of<Boxed<P,O...>>   { using type = P; };
template <class T> using payload_t = typename payload_of<std::decay_t<T>>::type;

template <class T> struct origins_of { using type = std::tuple<>; };
template <class P, class... O> struct origins_of<Derived<P,O...>> { using type = std::tuple<O...>; };
template <class P, class... O> struct origins_of<Boxed<P,O...>>   { using type = std::tuple<O...>; };

template <class T> struct payload_access {
    static T&       get(T& v)       noexcept { return v; }
    static const T& get(const T& v) noexcept { return v; }
};
template <class P, class... O> struct payload_access<Derived<P,O...>> {
    static P&       get(Derived<P,O...>& v)       noexcept { return static_cast<P&>(v); }
    static const P& get(const Derived<P,O...>& v) noexcept { return static_cast<const P&>(v); }
};
template <class P, class... O> struct payload_access<Boxed<P,O...>> {
    static P&       get(Boxed<P,O...>& v)       noexcept { return v.value; }
    static const P& get(const Boxed<P,O...>& v) noexcept { return v.value; }
};

template <class T> decltype(auto) payload(T& v)       noexcept { return payload_access<std::decay_t<T>>::get(v); }
template <class T> decltype(auto) payload(const T& v) noexcept { return payload_access<std::decay_t<T>>::get(v); }

template <class T> struct is_in        : std::false_type {};
template <class T> struct is_pooled    : std::false_type {};
template <class T> struct is_persisted : std::false_type {};

// take — ПОТРЕБЛЯЮЩАЯ операция: двигает payload даже из lvalue (осознанно,
// чтобы move-only проходил через pipe). Не вызывай на значении, которое ещё нужно.
template <class T>
[[nodiscard]] payload_t<T> take(T&& v) {
    using D = std::decay_t<T>;
    static_assert(!is_in<D>::value && !is_pooled<D>::value && !is_persisted<D>::value,
                  "take() нельзя применять к view или к объекту мира");
    return std::move(payload_access<D>::get(v));
}

template <class... Ts> struct Concat;
template <> struct Concat<> { using type = std::tuple<>; };
template <class... A> struct Concat<std::tuple<A...>> { using type = std::tuple<A...>; };
template <class... A, class... B, class... R>
struct Concat<std::tuple<A...>, std::tuple<B...>, R...> {
    using type = typename Concat<std::tuple<A..., B...>, R...>::type;
};

// ── ограничение роста истории ──
// [FIX] маркер липкий: раньше он лежал в начале и вытеснялся через Max шагов,
// и факт «история обрезана» терялся. total = сколько записей отброшено накопительно.
template <size_t N> struct OriginOverflow { static constexpr size_t total = N; };

namespace detail {
template <class T> struct is_overflow : std::false_type {};
template <size_t N> struct is_overflow<OriginOverflow<N>> : std::true_type {};
template <class T> struct overflow_total : std::integral_constant<size_t, 0> {};
template <size_t N> struct overflow_total<OriginOverflow<N>> : std::integral_constant<size_t, N> {};
}

template <class Tup, bool Over> struct CapImpl { using type = Tup; };
template <class... Os> struct CapImpl<std::tuple<Os...>, true> {
    static constexpr size_t N = sizeof...(Os), Max = ARC_ORIGIN_MAX;
    static_assert(Max >= 2, "ARC_ORIGIN_MAX должен быть >= 2");
    using Self  = std::tuple<Os...>;
    using First = std::tuple_element_t<0, Self>;
    static constexpr bool   Had     = detail::is_overflow<First>::value;
    static constexpr size_t Keep    = Had ? Max - 1 : Max;
    static constexpr size_t Real    = Had ? N - 1 : N;
    static constexpr size_t Dropped = detail::overflow_total<First>::value + (Real - Keep);

    template <class Seq> struct Tail;
    template <size_t... Is> struct Tail<std::index_sequence<Is...>> {
        using type = std::tuple<OriginOverflow<Dropped>,
                                std::tuple_element_t<N - Keep + Is, Self>...>;
    };
    using type = typename Tail<std::make_index_sequence<Keep>>::type;
};

template <class Tup>
using cap_origins = typename CapImpl<Tup, (std::tuple_size_v<Tup> > size_t(ARC_ORIGIN_MAX))>::type;

template <class NewP, class All> struct MakeDerived;
template <class NewP, class... O> struct MakeDerived<NewP, std::tuple<O...>> {
    using type = derived_t<NewP, O...>;
};

template <class NewP, class Producer, class... Ins>
using step_t = typename MakeDerived<NewP, cap_origins<typename Concat<
    typename origins_of<std::decay_t<Ins>>::type...,
    std::tuple<payload_t<Ins>..., Producer>>::type>>::type;

// ═══════════ 2. checkpoint ═══════════
template <class Tag> struct Checkpoint { using tag = Tag; };

template <class Tag, class T>
auto checkpoint(T&& v) {
    using R = derived_t<payload_t<T>, Checkpoint<Tag>>;
    return R{ take(v) };
}

// ═══════════ 3. Пространство / фаза / домен ═══════════
enum class Space  : uint8_t { Host, Device, Upload };
enum class Phase  : uint8_t { Sync, Split, Periodic };
enum class Domain : uint8_t { Any, CPU, Physics, Audio, Render, IO };

template <class P, Space S>
struct In {
    P view;
    using payload = P;
    using origins = typename origins_of<std::decay_t<P>>::type;   // [FIX] не теряем родословную
    static constexpr Space space = S;
};
template <class P, Space S> struct is_in<In<P,S>> : std::true_type {};
template <class P, Space S> struct payload_of<In<P,S>> { using type = std::decay_t<P>; };
template <class P, Space S> struct payload_access<In<P,S>> {
    static const std::decay_t<P>& get(const In<P,S>& v) noexcept { return v.view; }
    static const std::decay_t<P>& get(In<P,S>& v)       noexcept { return v.view; }
};

template <class T> struct DeviceBuffer { void* ptr; size_t count; };

template <class T> struct space_of : std::integral_constant<Space, Space::Host> {};
template <class P, Space S> struct space_of<In<P,S>>         : std::integral_constant<Space, S> {};
template <class T>          struct space_of<DeviceBuffer<T>> : std::integral_constant<Space, Space::Device> {};

// [FIX] ГЛАВНАЯ ДЫРА: обёртки происхождения сбрасывали пространство в Host,
// и любой device-буфер, прошедший через ребро, обходил seam_check.
template <class P, class... O> struct space_of<Derived<P,O...>> : space_of<P> {};
template <class P, class... O> struct space_of<Boxed<P,O...>>   : space_of<P> {};

// Upload — намеренно без ограничений: это единственная легальная граница host->device.
template <Space run, class... Ins>
constexpr void seam_check() {
    if constexpr (run == Space::Host)
        static_assert(((space_of<Ins>::value != Space::Device) && ...),
                      "хостовый шаг читает device-ресурс: нужен явный readback");
    else if constexpr (run == Space::Device)
        static_assert(((space_of<Ins>::value != Space::Host) && ...),
                      "device-шаг читает host-ресурс: нужен явный upload");
}

// ═══════════ 4. Async: шов для stdexec ═══════════
template <class F> struct Lazy {
    F f;
    using value_type = std::invoke_result_t<F&>;
    value_type operator()() { return f(); }
};
template <class F> Lazy(F) -> Lazy<F>;

template <class T> struct is_lazy : std::false_type {};
template <class F> struct is_lazy<Lazy<F>> : std::true_type {};

template <class T> struct is_sender : is_lazy<std::decay_t<T>> {};
template <class T> concept sender_like = is_sender<std::decay_t<T>>::value;
template <class T> struct sender_value { using type = std::decay_t<T>; };
template <class F> struct sender_value<Lazy<F>> {
    using type = typename sender_value<typename Lazy<F>::value_type>::type;
};
template <class T> using drained_t = typename sender_value<std::decay_t<T>>::type;

// Возврат ПО ЗНАЧЕНИЮ намеренно: decltype(auto) aqui вернул бы ссылку на
// временный результат v() и повесил бы её.
template <class T> auto drain_lazy(T&& v) {
    if constexpr (is_lazy<std::decay_t<T>>::value) return drain_lazy(v());
    else return std::forward<T>(v);
}
template <class F> auto lazy(F f) { return Lazy<F>{std::move(f)}; }
template <class L> auto sync_wait(L&& l) { return drain_lazy(std::forward<L>(l)); }

// ═══════════ 5. Pooled ═══════════
template <class N>
class Pooled {
public:
    using handle_type = typename HotArena<N>::Handle;
    Pooled() = default;
    Pooled(HotArena<N>& a, handle_type h) noexcept : a_(&a), h_(h) {}
    Pooled(const Pooled& o) noexcept : a_(o.a_), h_(o.h_) { if (a_ && h_) a_->ref(h_); }
    Pooled(Pooled&& o) noexcept : a_(o.a_), h_(o.h_) { o.a_ = nullptr; o.h_ = handle_type{}; }
    Pooled& operator=(const Pooled& o) noexcept {
        if (this != &o) {
            if (o.a_ && o.h_) o.a_->ref(o.h_);
            if (a_ && h_) a_->unref(h_);
            a_ = o.a_; h_ = o.h_;
        }
        return *this;
    }
    Pooled& operator=(Pooled&& o) noexcept {
        if (this != &o) {
            if (a_ && h_) a_->unref(h_);
            a_ = o.a_; h_ = o.h_;
            o.a_ = nullptr; o.h_ = handle_type{};
        }
        return *this;
    }
    ~Pooled() { if (a_ && h_) a_->unref(h_); }

    N* get() const noexcept { return (a_ && h_) ? a_->get(h_) : nullptr; }
    // handle-семантика: const хендла не означает const объекта (как у указателя)
    N& operator*()  const noexcept { assert(get()); return *get(); }
    N* operator->() const noexcept { return get(); }
    explicit operator bool() const noexcept { return get() != nullptr; }
    handle_type  raw()   const noexcept { return h_; }
    HotArena<N>* arena() const noexcept { return a_; }
private:
    HotArena<N>* a_ = nullptr;
    handle_type  h_{};
};
template <class N> struct is_pooled<Pooled<N>> : std::true_type {};
template <class N> struct payload_of<Pooled<N>> { using type = N; };
template <class N> struct payload_access<Pooled<N>> {
    static const N& get(const Pooled<N>& p) noexcept { assert(p.get()); return *p.get(); }
    static N&       get(Pooled<N>& p)       noexcept { assert(p.get()); return *p.get(); }
};

// ═══════════ 6. persist ═══════════
struct RootOrigin {};

template <class P, class... O>
struct Persisted {
    using payload = P; using origins = std::tuple<O...>;
    Pooled<P> handle;
    P& operator*()  const noexcept { return *handle; }
    P* operator->() const noexcept { return handle.get(); }
    explicit operator bool() const noexcept { return bool(handle); }
};
template <class P, class... O> struct is_persisted<Persisted<P,O...>> : std::true_type {};
template <class P, class... O> struct payload_of<Persisted<P,O...>>   { using type = P; };
template <class P, class... O> struct origins_of<Persisted<P,O...>>   { using type = std::tuple<O...>; };
template <class P, class... O> struct payload_access<Persisted<P,O...>> {
    static const P& get(const Persisted<P,O...>& v) noexcept { return *v.handle; }
    static P&       get(Persisted<P,O...>& v)       noexcept { return *v.handle; }
};

// [FIX] пространство сквозь мировые обёртки
template <class N>             struct space_of<Pooled<N>>         : space_of<N> {};
template <class P, class... O> struct space_of<Persisted<P,O...>> : space_of<P> {};

template <class T> concept has_origins = requires { typename std::decay_t<T>::origins; };

// [FIX] persist ПОТРЕБЛЯЕТ значение — требуем rvalue, чтобы не потрошить lvalue молча.
template <has_origins T>
auto persist(World& w, T&& v) {
    static_assert(!std::is_lvalue_reference_v<T>,
                  "persist() потребляет значение: передай std::move(...)");
    using P = payload_t<T>;
    using O = typename origins_of<std::decay_t<T>>::type;
    return [&]<class... Os>(std::tuple<Os...>) {
        auto& ar = w.arena<P>();
        return Persisted<P, Os...>{ Pooled<P>{ ar, ar.create(take(v)) } };
    }(O{});
}

template <class L> requires is_lazy<std::decay_t<L>>::value
auto persist(World& w, L&& l) {
    static_assert(!std::is_lvalue_reference_v<L>,
                  "persist() потребляет значение: передай std::move(...)");
    return lazy([&w, l = std::forward<L>(l)]() mutable { return persist(w, sync_wait(l)); });
}

struct WorldRoot {
    template <class P, class... A>
    static auto spawn(World& w, A&&... a) {
        auto& ar = w.arena<P>();
        return Persisted<P, RootOrigin>{ Pooled<P>{ ar, ar.create(std::forward<A>(a)...) } };
    }
};

template <class P, class... A>
auto spawn_deferred(World& w, A&&... a) {
    auto& ar = w.arena<P>();
    auto h = ar.reserve_slot();
    w.cmd.push([&ar, h, tup = std::make_tuple(std::forward<A>(a)...)]() mutable {
        std::apply([&](auto&&... x) { (void)ar.try_commit(h, std::move(x)...); }, tup);
    });
    return Persisted<P, RootOrigin>{ Pooled<P>{ ar, h } };
}

// [FIX] keep перемещается, а не копируется: на один ref/unref меньше
template <class P, class... O>
void despawn_deferred(World& w, Persisted<P, O...> h) {
    auto& ar = w.arena<P>();
    auto raw = h.handle.raw();
    w.cmd.push([&ar, raw, keep = std::move(h.handle)]() mutable { (void)ar.unref(raw); });
}

// ═══════════ 7. Edge + композиция ═══════════
struct Policy {
    Space  space  = Space::Host;
    Phase  phase  = Phase::Sync;
    Domain domain = Domain::Any;
    uint32_t tile = 0;
};

template <class F, Policy pol = Policy{}, class Tag = void>
struct Edge {
    F f;
    using fn_type  = F;
    using tag_type = Tag;
    using Producer = std::conditional_t<std::is_void_v<Tag>, F, Tag>;
    static constexpr Policy policy = pol;

    constexpr auto device() const { return Edge<F, Policy{.space=Space::Device, .phase=pol.phase, .domain=pol.domain, .tile=pol.tile}, Tag>{f}; }
    constexpr auto host()   const { return Edge<F, Policy{.space=Space::Host,   .phase=pol.phase, .domain=pol.domain, .tile=pol.tile}, Tag>{f}; }
    constexpr auto split()  const { return Edge<F, Policy{.space=pol.space, .phase=Phase::Split,    .domain=pol.domain, .tile=pol.tile}, Tag>{f}; }
    constexpr auto periodic() const { return Edge<F, Policy{.space=pol.space, .phase=Phase::Periodic, .domain=pol.domain, .tile=pol.tile}, Tag>{f}; }
    template <Domain D2>   constexpr auto on()     const { return Edge<F, Policy{pol.space, pol.phase, D2, pol.tile}, Tag>{f}; }
    template <uint32_t N>  constexpr auto tiles()  const { return Edge<F, Policy{pol.space, pol.phase, pol.domain, N}, Tag>{f}; }
    template <class T>     constexpr auto tagged() const { return Edge<F, pol, T>{f}; }

    template <class... Ins>
    auto operator()(Ins&&... ins) const {
        seam_check<pol.space, std::decay_t<Ins>...>();
        using Raw = std::invoke_result_t<const F&, const payload_t<Ins>&...>;
        using Out = drained_t<Raw>;
        using R   = step_t<Out, Producer, Ins...>;
        if constexpr (sender_like<Raw>) {
            return lazy([f = f, ...in = std::forward<Ins>(ins)]() mutable -> R {
                return R{ drain_lazy(f(payload(in)...)) };
            });
        } else {
            return R{ f(payload(ins)...) };
        }
    }
};

template <class F> Edge(F) -> Edge<F>;
template <class F> auto edge(F f) { return Edge<F>{std::move(f)}; }

template <class T, class F, Policy pol, class Tag>
requires (!is_lazy<std::decay_t<T>>::value)
auto operator|(T&& v, const Edge<F,pol,Tag>& e) { return e(std::forward<T>(v)); }

template <class L, class F, Policy pol, class Tag>
requires is_lazy<std::decay_t<L>>::value
auto operator|(L&& l, const Edge<F,pol,Tag>& e) {
    return lazy([l = std::forward<L>(l), e]() mutable { return drain_lazy(e(sync_wait(l))); });
}

template <class F, Policy pol, class Tag, class... Ins>
auto join(const Edge<F,pol,Tag>& e, Ins&&... ins) { return e(std::forward<Ins>(ins)...); }

template <class T, class Tag>
auto operator|(T&& v, Checkpoint<Tag>) { return checkpoint<Tag>(std::forward<T>(v)); }
template <class Tag> inline constexpr Checkpoint<Tag> at{};

// ═══════════ 8. Документация из типов ═══════════
template <class T> constexpr std::string_view type_name() {
#if defined(__clang__) || defined(__GNUC__)
    const std::string_view p = __PRETTY_FUNCTION__;
    const auto k = p.find("T = ");
    if (k == std::string_view::npos) return "<?>";          // [FIX] было npos+4 -> мусор
    const auto b = k + 4;
    const auto e = p.find_first_of(";]", b);
    return p.substr(b, (e == std::string_view::npos ? p.size() : e) - b);
#else
    return "<?>";
#endif
}

template <class T> void dump_origins() {
    const auto n = type_name<payload_t<T>>();
    std::printf("%.*s", int(n.size()), n.data());
    [&]<class... Os>(std::tuple<Os...>) {
        ((std::printf(" <- %.*s", int(type_name<Os>().size()), type_name<Os>().data())), ...);
    }(typename origins_of<std::decay_t<T>>::type{});
    std::printf("\n");
}

namespace detail {
template <class T> struct memfn;
#define ARC_MEMFN(QUAL) \
    template <class C, class R, class... A> struct memfn<R (C::*)(A...) QUAL> { \
        using ret = R; using args = std::tuple<std::decay_t<A>...>; };
ARC_MEMFN()
ARC_MEMFN(const)
ARC_MEMFN(noexcept)
ARC_MEMFN(const noexcept)
ARC_MEMFN(&)
ARC_MEMFN(const&)
ARC_MEMFN(& noexcept)
ARC_MEMFN(const& noexcept)
ARC_MEMFN(&&)
ARC_MEMFN(const&&)
ARC_MEMFN(&& noexcept)
ARC_MEMFN(const&& noexcept)
#undef ARC_MEMFN
}

template <class F> struct fn_traits : detail::memfn<decltype(&std::decay_t<F>::operator())> {};
template <class R, class... A> struct fn_traits<R(*)(A...)> {
    using ret = R; using args = std::tuple<std::decay_t<A>...>;
};
// [FIX] непокрытые формы
template <class R, class... A> struct fn_traits<R(*)(A...) noexcept> {
    using ret = R; using args = std::tuple<std::decay_t<A>...>;
};
template <class R, class... A> struct fn_traits<R(&)(A...)> {
    using ret = R; using args = std::tuple<std::decay_t<A>...>;
};
template <class R, class... A> struct fn_traits<R(&)(A...) noexcept> {
    using ret = R; using args = std::tuple<std::decay_t<A>...>;
};

template <class T> struct is_edge : std::false_type {};
template <class F, Policy pol, class Tag> struct is_edge<Edge<F,pol,Tag>> : std::true_type {};
template <class T> inline constexpr bool is_edge_v = is_edge<std::decay_t<T>>::value;

} // namespace arc
#endif