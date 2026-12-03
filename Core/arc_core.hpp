#ifndef ARC_CORE_HPP
#define ARC_CORE_HPP
#include "arc.hpp"
#include <tuple>
#include <type_traits>
#include <utility>

namespace arc {

// ═══════════ 1. Происхождение: плоское, ноль байт ═══════════
template <class P, class... O>
struct Derived : P { using payload = P; using origins = std::tuple<O...>; };

template <class P, class... O>
struct Boxed {                                  // для final / не-классов
    P value;
    using payload = P; using origins = std::tuple<O...>;
    operator const P&() const noexcept { return value; }
    operator P&()       noexcept { return value; }
};

template <class P, bool Ok, class... O> struct Pick { using type = Boxed<P, O...>; };
template <class P, class... O> struct Pick<P, true, O...> { using type = Derived<P, O...>; };
template <class P, class... O>
using derived_t = typename Pick<P, std::is_class_v<P> && !std::is_final_v<P>, O...>::type;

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

template <class... Ts> struct Concat;
template <> struct Concat<> { using type = std::tuple<>; };
template <class... A> struct Concat<std::tuple<A...>> { using type = std::tuple<A...>; };
template <class... A, class... B, class... R>
struct Concat<std::tuple<A...>, std::tuple<B...>, R...> {
    using type = typename Concat<std::tuple<A..., B...>, R...>::type;
};
template <class NewP, class All> struct MakeDerived;
template <class NewP, class... O> struct MakeDerived<NewP, std::tuple<O...>> {
    using type = derived_t<NewP, O...>;
};
// плоский шаг: [все предыдущие origins..., payload'ы всех входов]
template <class NewP, class... Ins>
using step_t = typename MakeDerived<NewP, typename Concat<
    typename origins_of<std::decay_t<Ins>>::type...,
    std::tuple<payload_t<Ins>...>>::type>::type;

template <class T>
const payload_t<T>& payload(const T& v) noexcept { return static_cast<const payload_t<T>&>(v); }

// ═══════════ 2. checkpoint — барьер ошибок на глубоких цепочках ═══════════
template <class Tag> struct Checkpoint { using tag = Tag; };
template <class Tag, class T>
auto checkpoint(T&& v) {
    using P = payload_t<T>;
    using H = typename origins_of<std::decay_t<T>>::type;
    using R = typename MakeDerived<P, typename Concat<H, std::tuple<Checkpoint<Tag>>>::type>::type;
    return R{ payload(v) };
}

// ═══════════ 3. Пространство: «только там» — в типе ═══════════
enum class Space : uint8_t { Host, Device, Upload };
enum class Phase : uint8_t { Sync, Split, Periodic };

template <class P, Space S>
struct In {
    P view;
    using payload = P; using origins = std::tuple<>;
    static constexpr Space space = S;
    operator const P&() const noexcept { return view; }
};
template <class T> struct DeviceBuffer {          // на хосте НЕ разыменовывается
    void* ptr; size_t count;
};
template <class T> struct space_of : std::integral_constant<Space, Space::Host> {};
template <class P, Space S> struct space_of<In<P,S>> : std::integral_constant<Space, S> {};

template <Space run, class... Ins>
constexpr void seam_check() {
    if constexpr (run == Space::Host)
        static_assert(((space_of<Ins>::value != Space::Device) && ...),
            "хостовый шаг читает device-ресурс: вставь явный readback");
    else if constexpr (run == Space::Device)
        static_assert(((space_of<Ins>::value != Space::Host) && ...),
            "device-шаг читает host-ресурс: вставь явный upload");
}

// ═══════════ 4. Async: референсный backend + точка подключения stdexec ═══════════
template <class F> struct Lazy {
    F f;
    using value_type = std::invoke_result_t<F&>;
    value_type operator()() { return f(); }
};
template <class F> Lazy(F) -> Lazy<F>;
template <class T> struct is_lazy : std::false_type {};
template <class F> struct is_lazy<Lazy<F>> : std::true_type {};

// ── ТОЧКА ПОДКЛЮЧЕНИЯ: специализируй для stdexec/nvexec-сендеров ──
template <class T> struct is_sender : is_lazy<std::decay_t<T>> {};
template <class T> concept sender_like = is_sender<std::decay_t<T>>::value;

template <class T> struct drained { using type = std::decay_t<T>; };
template <class F> struct drained<Lazy<F>> { using type = typename drained<typename Lazy<F>::value_type>::type; };
template <class T> using drained_t = typename drained<std::decay_t<T>>::type;

template <class T> auto drain_lazy(T&& v) {
    if constexpr (is_lazy<std::decay_t<T>>::value) return drain_lazy(v());
    else return std::forward<T>(v);
}
template <class F> auto lazy(F f) {
    return Lazy<F>{std::move(f)};
}
template <class L> auto sync_wait(L&& l) { return drain_lazy(std::forward<L>(l)); }

// ═══════════ 5. Арены и Pooled ═══════════
template <class T> HotArena<T>& node_arena() { static HotArena<T> a; return a; }

template <class N>
class Pooled {
    using H = typename HotArena<N>::Handle;
    H h_{};
public:
    Pooled() = default;
    explicit Pooled(H h) noexcept : h_(h) {}
    Pooled(const Pooled& o) noexcept : h_(o.h_) { if (h_) node_arena<N>().ref(h_); }
    Pooled(Pooled&& o) noexcept : h_(o.h_) { o.h_ = H{}; }
    Pooled& operator=(const Pooled& o) noexcept {          // без лишнего ref/unref
        if (this != &o) {
            if (o.h_) node_arena<N>().ref(o.h_);
            if (h_)   node_arena<N>().unref(h_);
            h_ = o.h_;
        }
        return *this;
    }
    Pooled& operator=(Pooled&& o) noexcept {
        if (this != &o) { if (h_) node_arena<N>().unref(h_); h_ = o.h_; o.h_ = H{}; }
        return *this;
    }
    ~Pooled() { if (h_) node_arena<N>().unref(h_); }
    N* get() const noexcept { return node_arena<N>().get(h_); }
    N& operator*()  const noexcept { return *get(); }
    N* operator->() const noexcept { return  get(); }
    explicit operator bool() const noexcept { return bool(h_); }
    H handle() const noexcept { return h_; }
    operator const N&() const noexcept { return *get(); }
};
template <class N> const N& payload(const Pooled<N>& p) noexcept { return *p; }

// ═══════════ 6. persist — единственная граница существования ═══════════
struct RootOrigin { };                          // явный корень мира

template <class P, class... O>
struct Persisted {
    using payload = P; using origins = std::tuple<O...>;
    Pooled<P> handle;
    P& operator*()  const noexcept { return *handle; }
    P* operator->() const noexcept { return handle.get(); }
    operator const P&() const noexcept { return *handle; }
    explicit operator bool() const noexcept { return bool(handle); }
};
template <class P, class... O> struct payload_of<Persisted<P,O...>> { using type = P; };
template <class P, class... O> struct origins_of<Persisted<P,O...>> { using type = std::tuple<O...>; };

template <class T> concept has_origins = requires { typename std::decay_t<T>::origins; };

template <has_origins T>
auto persist(T&& v) {
    using P = payload_t<T>;
    using O = typename origins_of<std::decay_t<T>>::type;
    return [&]<class... Os>(std::tuple<Os...>) {
        return Persisted<P, Os...>{ Pooled<P>{ node_arena<P>().create(payload(v)) } };
    }(O{});
}
template <class L> requires is_lazy<std::decay_t<L>>::value
auto persist(L&& l) { return lazy([l = std::forward<L>(l)]() mutable { return persist(sync_wait(l)); }); }

struct WorldRoot {
    template <class P, class... A>
    static auto spawn(A&&... a) {
        return Persisted<P, RootOrigin>{ Pooled<P>{ node_arena<P>().create(std::forward<A>(a)...) } };
    }
};

// Отложенные мутации: указатели стабильны до flush
template <class P, class... A>
auto spawn_deferred(CmdBuffer& cb, A&&... a) {
    auto h = node_arena<P>().reserve_slot();
    cb.push([&cb, h, tup = std::make_tuple(std::forward<A>(a)...)]() mutable {
        std::apply([&](auto&&... x){ node_arena<P>().commit(h, std::move(x)...); }, tup);
    });
    return Persisted<P, RootOrigin>{ Pooled<P>{h} };
}
template <class P> void despawn_deferred(CmdBuffer& cb, Persisted<P, RootOrigin> h) {
    auto raw = h.handle.handle();
    cb.push([raw]{ node_arena<P>().unref(raw); });
}

// ═══════════ 7. Edge + композиция ═══════════
struct Policy { Space space = Space::Host; Phase phase = Phase::Sync; uint32_t tile = 0; };

template <class F, Policy pol = Policy{}>
struct Edge {
    F f;
    using fn_type = F;
    static constexpr Policy policy = pol;

    constexpr auto device() const { return Edge<F, Policy{Space::Device, pol.phase, pol.tile}>{f}; }
    constexpr auto host()   const { return Edge<F, Policy{Space::Host,   pol.phase, pol.tile}>{f}; }
    constexpr auto split()  const { return Edge<F, Policy{pol.space, Phase::Split,    pol.tile}>{f}; }
    constexpr auto periodic() const { return Edge<F, Policy{pol.space, Phase::Periodic, pol.tile}>{f}; }
    template <uint32_t N> constexpr auto tiles() const { return Edge<F, Policy{pol.space, pol.phase, N}>{f}; }

    template <class... Ins>
    auto operator()(Ins&&... ins) const {
        seam_check<pol.space, std::decay_t<Ins>...>();
        using Raw = std::invoke_result_t<const F&, const payload_t<Ins>&...>;
        using Out = drained_t<Raw>;
        using R   = step_t<Out, Ins...>;
        if constexpr (sender_like<Raw>) {
            // let_value: ребро возвращает sender
            return lazy([f = f, ...in = std::forward<Ins>(ins)]() mutable {
                return R{ drain_lazy(f(payload(in)...)) };
            });
        } else {
            // then: обычный синхронный вызов, ноль накладных
            return R{ f(payload(ins)...) };
        }
    }
};
template <class F> Edge(F) -> Edge<F>;
template <class F> auto edge(F f) { return Edge<F>{std::move(f)}; }

template <class T, class F, Policy pol>
requires (!is_lazy<std::decay_t<T>>::value)
auto operator|(T&& v, const Edge<F,pol>& e) { return e(std::forward<T>(v)); }

template <class L, class F, Policy pol>
requires is_lazy<std::decay_t<L>>::value
auto operator|(L&& l, const Edge<F,pol>& e) {
    return lazy([l = std::forward<L>(l), e]() mutable { return drain_lazy(e(sync_wait(l))); });
}

// join: тот же Edge, несколько входов — отдельная сущность не нужна
template <class F, Policy pol, class... Ins>
auto join(const Edge<F,pol>& e, Ins&&... ins) { return e(std::forward<Ins>(ins)...); }

// ═══════════ 8. Документация из типов (compile-time) ═══════════
template <class T> constexpr std::string_view type_name() {
#if defined(__clang__) || defined(__GNUC__)
    const std::string_view p = __PRETTY_FUNCTION__;
    const auto b = p.find("T = ") + 4;
    return p.substr(b, p.find_first_of(";]", b) - b);
#else
    return "<?>";
#endif
}
template <class T> void dump_origins() {
    std::printf("%.*s", int(type_name<payload_t<T>>().size()), type_name<payload_t<T>>().data());
    [&]<class... Os>(std::tuple<Os...>) {
        ((std::printf(" <- %.*s", int(type_name<Os>().size()), type_name<Os>().data())), ...);
    }(typename origins_of<std::decay_t<T>>::type{});
    std::printf("\n");
}


    // ── сигнатура callable: мост в runtime-граф ──
    namespace detail {
    template <class T> struct memfn;
    template <class C,class R,class...A> struct memfn<R (C::*)(A...) const>          { using ret=R; using args=std::tuple<std::decay_t<A>...>; };
    template <class C,class R,class...A> struct memfn<R (C::*)(A...)>               { using ret=R; using args=std::tuple<std::decay_t<A>...>; };
    template <class C,class R,class...A> struct memfn<R (C::*)(A...) const noexcept>{ using ret=R; using args=std::tuple<std::decay_t<A>...>; };
    template <class C,class R,class...A> struct memfn<R (C::*)(A...) noexcept>      { using ret=R; using args=std::tuple<std::decay_t<A>...>; };
}
    template <class F> struct fn_traits : detail::memfn<decltype(&std::decay_t<F>::operator())> {};
    template <class R,class...A> struct fn_traits<R(*)(A...)> { using ret=R; using args=std::tuple<std::decay_t<A>...>; };

    template <class T> struct is_edge : std::false_type {};
    template <class F, Policy pol> struct is_edge<Edge<F,pol>> : std::true_type {};
    template <class T> inline constexpr bool is_edge_v = is_edge<std::decay_t<T>>::value;

    // payload_of для In и Pooled (сейчас забыты — origins пишет обёртку вместо типа)
    template <class P, Space S> struct payload_of<In<P,S>>  { using type = P; };
    template <class N>          struct payload_of<Pooled<N>>{ using type = N; };
    template <class P, Space S> const P& payload(const In<P,S>& v) noexcept { return v.view; }

    // pipeable checkpoint: in | e1 | arc::at<Tag> | e2
    template <class T, class Tag>
    auto operator|(T&& v, Checkpoint<Tag>) { return checkpoint<Tag>(std::forward<T>(v)); }
    template <class Tag> inline constexpr Checkpoint<Tag> at{};
} // namespace arc
#endif