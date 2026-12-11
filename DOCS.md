# arc_engine — полный справочник API

**Версия:** 0.1.1 · **Стандарт:** C++20 (собирается как C++23)
Обзор, сборка, контракты верхнего уровня — [README.md](README.md).

## Соглашения

- Сигнатуры приведены как в заголовках; `template<...>` опущен там, где он очевиден.
- `noexcept` указан явно — это часть контракта, а не оптимизация.
- «Потребляет» = перемещает из аргумента; после вызова аргумент в moved-from состоянии.
- Сложность: `O(1)*` = амортизированная (возможен рост буфера).
- Всё в namespace `arc`, кроме `bake::*` и `arc::ecs::*`.
- Заголовки самодостаточны: включай нужный, порядок не важен.

## Содержание

1. [Константы и макросы](#1-константы-и-макросы)
2. [Core/arc.hpp — хранилище](#2-corearchpp--хранилище)
3. [Core/arc_core.hpp — происхождение и композиция](#3-corearc_corehpp--происхождение-и-композиция)
4. [Core/bake.hpp — динамический граф](#4-corebakehpp--динамический-граф)
5. [Interop/EnTTInterop.hpp — модуль мира](#5-interopenttinterophpp--модуль-мира)
6. [Тестовая инфраструктура](#6-тестовая-инфраструктура)
7. [Сводка контрактов](#7-сводка-контрактов)
8. [Диагностика: что означает ошибка](#8-диагностика-что-означает-ошибка)
9. [Не реализовано](#9-не-реализовано)

---

## 1. Константы и макросы

| Имя | Заголовок | Тип / значение | Смысл |
|---|---|---|---|
| `arc::kInvalid` | `arc.hpp` | `inline constexpr uint32_t` = `UINT32_MAX` | маркер «нет значения»; также дефолтный бюджет `drain` |
| `ARC_ORIGIN_MAX` | `arc_core.hpp` | макрос, по умолчанию `24` | предел длины истории происхождения; переопределяется до включения заголовка |

`ARC_ORIGIN_MAX` должен быть ≥ 2 (`static_assert`). Увеличение удлиняет типы и
замедляет компиляцию; уменьшение теряет историю раньше.

---

## 2. `Core/arc.hpp` — хранилище

### 2.1 `Graveyard<T, Cap>`

SPSC-кольцо отложенной деструкции. Producer — владеющий поток (`push`),
consumer — он же (`pop_destroy`). Кольцо Vyukov-типа на счётчиках последовательности.

**Требования к параметрам** (`static_assert`):

| Условие | Сообщение |
|---|---|
| `Cap >= 2 && (Cap & (Cap-1)) == 0` | `Cap: степень двойки >= 2` |
| `std::is_nothrow_move_constructible_v<T>` | `T: nothrow-move` |
| `std::is_nothrow_destructible_v<T>` | `T: nothrow-dtor` |

Последнее обязательно: `pop_destroy()` объявлен `noexcept`, бросающий деструктор
привёл бы к `std::terminate`.

| Метод | Сигнатура | Семантика | Сложность |
|---|---|---|---|
| ctor | `Graveyard()` | **ленивый**: память не выделяется до первого `push` | O(1) |
| `push` | `bool push(T&& v) noexcept` | перемещает `v` в хвост. `false`, если кольцо полно **или** аллокация не удалась | O(1)* |
| `pop_destroy` | `bool pop_destroy() noexcept` | разрушает объект в голове. `false`, если пусто | O(1) |
| `size_approx` | `size_t size_approx() const noexcept` | оценка заполнения, защита от underflow | O(1) |
| dtor | `~Graveyard()` | дренирует всё | O(Cap) |

Некопируемый. Перемещение не предусмотрено.

**Контракт.** Деструктор `T` не должен трогать состояние движка. При фоновом
`drain` это гонка; при синхронном — реентерабельность в `HotArena`.

**Отказ `push` — не ошибка.** Вызывающий обязан разрушить объект сам
(`HotArena::retire` так и делает, инкрементируя `inline_destroyed_`).

```cpp
arc::Graveyard<Heavy, 64> gy;
if (!gy.push(std::move(heavy))) { /* разрушить inline */ }
while (gy.pop_destroy()) {}
```

### 2.2 `HotArena<T, GraveCap = 4096>`

Плотный пул одного типа с генерационными хендлами и подсчётом ссылок.

**Требование:** `nothrow_move_constructible && nothrow_destructible` для `T`.

#### `HotArena<T>::Handle`

```cpp
struct Handle {
    uint32_t slot = kInvalid;
    uint32_t gen  = 0;
    explicit operator bool() const noexcept;      // slot != kInvalid
    friend bool operator==(Handle, Handle) noexcept;
    friend bool operator!=(Handle, Handle) noexcept;
};
```

Тривиально копируемый, 8 байт. Защита от ABA: при освобождении слота `gen`
инкрементируется, старый хендл становится невалидным навсегда.

`operator bool` проверяет только «слот назначен», **не** валидность. Для
валидности — `arena.live(h)`.

#### Методы

| Метод | Сигнатура | Семантика |
|---|---|---|
| `reserve_slot` | `Handle reserve_slot()` | резервирует слот: `refs=1`, `dense=kInvalid`. Объект ещё не построен |
| `try_commit` | `template<class...A> bool try_commit(Handle, A&&...)` | строит объект в резерве. `false`, если резерв отменён или уже построен. Может вызвать `grow()` |
| `commit` | `template<class...A> void commit(Handle, A&&...)` | `try_commit` + `assert` на успех |
| `create` | `template<class...A> Handle create(A&&...)` | `reserve_slot` + `commit` |
| `ref` | `bool ref(Handle) noexcept` | +1 ссылка; `false` для невалидного |
| `unref` | `bool unref(Handle) noexcept` | −1 ссылка; при нуле — `retire` + swap-remove + `++gen` |
| `drain` | `uint32_t drain(uint32_t budget = kInvalid) noexcept` | разрушает до `budget` объектов из грэйвьярда, возвращает число разрушенных |
| `get` | `T* get(Handle) noexcept` / `const T*` | указатель или `nullptr` |
| `at_unchecked` | `T& at_unchecked(Handle) noexcept` | без проверки, `assert(live)` |
| `live` | `bool live(Handle) const noexcept` | валиден **и** построен |
| `dense_data` | `T* dense_data() noexcept` / `const T*` | начало плотного массива |
| `size` | `uint32_t size() const noexcept` | число живых объектов |
| `capacity` | `uint32_t capacity() const noexcept` | ёмкость массива |
| `inline_destroyed` | `uint64_t inline_destroyed() const noexcept` | сколько разрушеноinline (кольцо было полно) |
| `has_pending` | `bool has_pending() const noexcept` | `size_ > 0 \|\| graveyard не пуст` |
| `clear` | `void clear() noexcept` | разрушает живые, дренирует, освобождает массив. **Генерации сохраняет** |

Некопируемый, неперемещаемый (команды и `Pooled` держат `HotArena*`).

#### Двухфазное создание

```cpp
auto h = ar.reserve_slot();          // refs=1, объект не построен
// ... h можно дропнуть — try_commit безопасно откажет
ar.commit(h, 42);                    // только в sync_point
```

Если все владельцы хендла умерли до `commit`, `gen` уже бампнулся, и
`try_commit` вернёт `false`. Это делает отложенный спавн отменяемым без
дополнительной логики.

#### Инвалидация указателей

`grow()` (при `size_ == cap_`) и swap-remove в `unref` перемещают объекты.
Указатели из `get()`/`dense_data()` инвалидируются. **Хендлы — нет.**
Отсюда правило: структурная мутация только в `sync_point`, внутри фазы
указатели стабильны.

#### `clear()` и генерации

`clear()` намеренно **не** сбрасывает `slots_`: для каждого слота делается
`dense=kInvalid; refs=0; ++gen`, слоты возвращаются в free-list. Иначе хендл,
выданный до `clear()`, снова стал бы валидным (ABA через очистку).

#### Поведение `retire`

Кольцо полно → объект разрушается сразу, `++inline_destroyed_`.
**Дренирования внутри `unref` нет**: чужой деструктор не должен вызываться
посреди swap-remove. Дренирование — только `drain()` / `sync_point`.

### 2.3 `CmdBuffer`

Очередь отложенных структурных мутаций на монотонной арене. Без `std::function`,
без аллокации на команду.

| Метод | Сигнатура | Семантика |
|---|---|---|
| ctor | `explicit CmdBuffer(size_t initial_capacity = 64*1024) noexcept` | запоминает ёмкость; **буферы не выделяются** до первого `push` |
| `push` | `template<class F> void push(F&& f)` | сохраняет замыкание. Во время `flush()` — в overflow-буфер |
| `flush` | `void flush()` | исполняет и разрушает команды текущего буфера, затем меняет буферы |
| `pending` | `size_t pending() const noexcept` | число неразрушенных команд в обоих буферах |
| dtor | `~CmdBuffer()` | разрушает необработанные замыкания |

Некопируемый, неперемещаемый.

**Требование к замыканию:** `std::is_nothrow_destructible_v<F>` (`static_assert`:
`команда: nothrow-dtor`). Бросать из `operator()` можно — `flush` это переживает.

**Бросает:** `std::length_error`, если размер команды не влезает в `uint32_t`;
`std::bad_alloc` при росте буфера.

#### Семантика каскадов

Команды, добавленные **во время** `flush()`, исполняются на **следующем**
`flush()`. Это убирает UB от реаллокации и делает каскады предсказуемыми.

```cpp
cb.push([&]{ ++outer; cb.push([&]{ ++inner; }); });
cb.flush();   // outer == 1, inner == 0, pending() == 1
cb.flush();   // inner == 1
```

Для полного слива — `while (cb.pending() != 0) cb.flush();`.

#### Вложенный `flush()`

No-op. Вызов `flush()` из команды (например, через `World::sync_point`)
немедленно возвращается, не меняя буферы посреди итерации.

#### Исключения

`flush()` не `noexcept`, но exception-safe:

- `flushing_` сбрасывается RAII-guard'ом;
- префикс уже разрушенных команд отслеживается (`done_`), деструктор их
  повторно не разрушает;
- очередь остаётся целой начиная с упавшей команды — можно повторить `flush()`
  или отдать деструктору.

Упавшая команда **не** считается исполненной; её замыкание разрушится при
следующем `flush()` (после повторного вызова) или в деструкторе.

#### Выравнивание

Заголовок хранит смещение payload:

```cpp
struct Header {
    void (*invoke)(void*);
    void (*destroy)(void*);
    uint32_t total_size;
    uint32_t obj_off;      // смещение замыкания от начала записи
};
```

`sizeof(Header) == 24` на x86-64 — не кратно 16/64. Без `obj_off` замыкания с
`alignof(F) > 8` (SIMD-захваты, `alignas(64)`) размещались бы по невыровненному
адресу. Смещение считается отдельно под `alignof(F)`.

### 2.4 `PhaseToken`

```cpp
class PhaseToken {
    uint64_t epoch() const noexcept;
    void advance() noexcept;
};
```

Счётчик окон стабильности указателей. `advance()` вызывается в `sync_point`.
**Пока нигде не проверяется** — заготовка под debug-валидацию времени жизни view.

### 2.5 `World`

Инстанс-владелец арен и буфера команд. Тест = свежий `World`.

| Поле | Тип |
|---|---|
| `cmd` | `CmdBuffer` |
| `phase` | `PhaseToken` |

| Метод | Сигнатура | Семантика |
|---|---|---|
| `arena<T>` | `HotArena<T>& arena()` | lookup/создание арены по `typeid`. Ссылка стабильна навсегда |
| `drain_all` | `void drain_all(uint32_t budget = kInvalid)` | `drain(budget)` по каждой арене, в порядке создания |
| `sync_point` | `void sync_point(uint32_t budget = kInvalid)` | `cmd.flush()` → `drain_all` → `phase.advance()` |
| dtor | `~World()` | дофлушивает команды, затем фикспойнт-очистка арен |

Некопируемый, неперемещаемый.

**Бюджет `drain_all` — на арену**, не суммарный.

**Порядок детерминирован.** Арены хранятся в `vector` (порядок первого
обращения к типу) + индексная карта. Обход в `drain_all` и в деструкторе
стабилен между запусками — это важно для реплеев и отладки.

**Фикспойнт-деструктор.** Пока любая арена `has_pending()`, вызывается
`clear_all()`. Деструкторы объектов могут снимать ссылки в других аренах;
цикл повторяется, пока все не опустеют. Все арены ещё живы на протяжении
всего цикла — кросс-арендные ссылки безопасны.

**Потоки.** `World` однопоточный. В Debug (`NDEBUG` не определён) первое
обращение запоминает владеющий поток, последующие проверяются `assert`
(`World: доступ не с владеющего потока`). В Release проверка отсутствует.

```cpp
arc::World w;
auto& ar = w.arena<Position>();     // кэшируй ссылку вне горячего цикла
auto h = ar.create(Position{1, 2});
w.sync_point();
```

---

## 3. `Core/arc_core.hpp` — происхождение и композиция

### 3.1 Происхождение: ноль байт

| Сущность | Определение | Назначение |
|---|---|---|
| `Derived<P, O...>` | `struct Derived : P` | наследование для обычных классов; ноль байт сверху |
| `Boxed<P, O...>` | `struct Boxed { P value; ... }` | обёртка для `final` / не-классов / абстрактных |
| `derived_t<P, O...>` | alias | выбирает `Derived` или `Boxed` |

Условие выбора `Derived`: `is_class_v<P> && !is_final_v<P> && !is_abstract_v<P>`.

Оба несут `using payload = P;` и `using origins = std::tuple<O...>;`.

`Boxed` даёт **explicit** конверсии в `P&` / `const P&` — происхождение не
теряется молча. `Derived` конвертируется в `P&` неявно (наследование); это
осознанная асимметрия: срезка до `P` теряет тип истории, но `step_t` всё равно
фиксирует происхождение входов на каждом шаге.

#### Traits

| Trait | Результат |
|---|---|
| `payload_of<T>` / `payload_t<T>` | тип нагрузки (снимает `Derived`/`Boxed`/`In`/`Pooled`/`Persisted`, decay) |
| `origins_of<T>` | `std::tuple<...>` истории; `tuple<>` для «голых» типов |
| `is_derived<T>` / `is_derived_v<T>` | `Derived` или `Boxed` |
| `is_in<T>`, `is_pooled<T>`, `is_persisted<T>` | категории обёрток |
| `is_edge<T>` / `is_edge_v<T>` | `Edge<F, pol, Tag>` |
| `is_lazy<T>` | `Lazy<F>` |

### 3.2 Доступ к нагрузке

```cpp
template <class T> decltype(auto) payload(T& v) noexcept;
template <class T> decltype(auto) payload(const T& v) noexcept;

template <class T> [[nodiscard]] payload_t<T> take(T&& v);
```

`payload` — единая точка кастомизации (`payload_access<T>`), возвращает ссылку.
Специализации: `Derived`, `Boxed`, `In`, `Pooled`, `Persisted`.

`take` **потребляет**: перемещает нагрузку, в том числе из lvalue. Это осознанно
— иначе move-only не проходил бы через пайп (`r | arc::at<Tag>` на lvalue).

`static_assert`: `take() нельзя применять к view или к объекту мира` — запрещён
для `In`, `Pooled`, `Persisted`.

**Не вызывай `take` на значении, которое ещё нужно.**

### 3.3 `step_t` и ограничение истории

```cpp
template <class NewP, class Producer, class... Ins>
using step_t = /* Derived/Boxed<NewP, cap_origins<...>> */;
```

Шаг приписывает: истории всех входов + `payload`'ы входов + **производителя**.
`Producer` — тип функтора (у каждой лямбды уникален) или явный тег. Поэтому два
разных ребра с одинаковым `payload` дают **разные типы**.

#### `cap_origins`

```cpp
template <size_t N> struct OriginOverflow { static constexpr size_t total = N; };
template <class Tup> using cap_origins = ...;
```

При длине > `ARC_ORIGIN_MAX` история обрезается: сохраняется маркер
`OriginOverflow<D>` + последние `Keep` записей, суммарно ≤ `Max + 1`.

**Маркер липкий.** Если он уже есть в начале, он сохраняется, а `total`
накапливается: `total` = сколько записей истории отброшено всего. Без этого
маркер вытеснялся бы через `Max` шагов, и факт обрезки терялся.

| Ситуация | `Keep` | `total` |
|---|---|---|
| первая обрезка | `Max` | `N - Max` |
| повторная | `Max - 1` | `prev_total + (N - Max)` |

Проверка наличия маркера: `arc::detail::is_overflow<std::tuple_element_t<0, H>>`.

### 3.4 `checkpoint`

```cpp
template <class Tag> struct Checkpoint { using tag = Tag; };
template <class Tag, class T> auto checkpoint(T&& v);
template <class Tag> inline constexpr Checkpoint<Tag> at{};
template <class T, class Tag> auto operator|(T&& v, Checkpoint<Tag>);
```

**Режет** историю: результат — `derived_t<payload_t<T>, Checkpoint<Tag>>`,
происхождения входов отброшены. Барьер типов на глубоких цепочках.

```cpp
auto cp = v | arc::at<Barrier>;   // origins == tuple<Checkpoint<Barrier>>
```

Потребляет `v` (через `take`).

### 3.5 Пространство / фаза / домен

```cpp
enum class Space  : uint8_t { Host, Device, Upload };
enum class Phase  : uint8_t { Sync, Split, Periodic };
enum class Domain : uint8_t { Any, CPU, Physics, Audio, Render, IO };

struct Policy {
    Space    space  = Space::Host;
    Phase    phase  = Phase::Sync;
    Domain   domain = Domain::Any;
    uint32_t tile   = 0;
};
```

`Policy` — литеральный структурный тип, годится как NTTP. Метаданные исполнения
живут в типе ребра.

**Сейчас проверяется только `space`.** `phase`, `domain`, `tile` — метаданные,
которые никто не читает; см. [§9](#9-не-реализовано).

### 3.6 Пространство и шов

```cpp
template <class P, Space S> struct In {
    P view;
    using payload = P;
    using origins = typename origins_of<std::decay_t<P>>::type;
    static constexpr Space space = S;
};

template <class T> struct DeviceBuffer { void* ptr; size_t count; };

template <class T> struct space_of : std::integral_constant<Space, Space::Host> {};
```

Специализации `space_of`:

| Тип | Пространство |
|---|---|
| `In<P, S>` | `S` |
| `DeviceBuffer<T>` | `Device` |
| `Derived<P, O...>` | `space_of<P>` |
| `Boxed<P, O...>` | `space_of<P>` |
| `Pooled<N>` | `space_of<N>` |
| `Persisted<P, O...>` | `space_of<P>` |
| всё остальное | `Host` |

Проброс через обёртки **обязателен**: иначе device-буфер, прошедший через любое
ребро, становился бы `Host` и обходил проверку.

```cpp
template <Space run, class... Ins> constexpr void seam_check();
```

| `run` | Запрет |
|---|---|
| `Host` | ни один вход не `Device` |
| `Device` | ни один вход не `Host` |
| `Upload` | без ограничений — легальная граница |

Вызывается из `Edge::operator()` до вычисления результата. Ошибка — **компиляции**.

### 3.7 Асинхронный шов

```cpp
template <class F> struct Lazy {
    F f;
    using value_type = std::invoke_result_t<F&>;
    value_type operator()();
};
template <class F> Lazy(F) -> Lazy<F>;

template <class T> struct is_sender : is_lazy<std::decay_t<T>> {};
template <class T> concept sender_like = is_sender<std::decay_t<T>>::value;
template <class T> struct sender_value { using type = std::decay_t<T>; };
template <class T> using drained_t = typename sender_value<std::decay_t<T>>::type;

template <class T> auto drain_lazy(T&& v);
template <class F> auto lazy(F f);
template <class L> auto sync_wait(L&& l);
```

Референсный бэкенд синхронный. Точка подключения `stdexec` — специализации в
своём адаптере:

```cpp
template <stdexec::sender S> struct arc::is_sender<S> : std::true_type {};
template <stdexec::sender S> struct arc::sender_value<S> { using type = ...; };
```

`drain_lazy` возвращает **по значению** намеренно: `decltype(auto)` вернул бы
ссылку на временный результат `v()` и повесил её.

`Pooled` внутри захвата `Lazy` — оценивать на владеющем потоке: счётчик ссылок
не атомарный.

### 3.8 `Pooled<N>`

RAII-хендл в арену конкретного `World`. Хранит `HotArena<N>*` + `Handle`.

| Метод | Сигнатура | Семантика |
|---|---|---|
| ctor | `Pooled() = default` | пустой |
| ctor | `Pooled(HotArena<N>&, Handle) noexcept` | без `ref` (владелец передаёт свою ссылку) |
| copy | `Pooled(const Pooled&) noexcept` | `ref` |
| move | `Pooled(Pooled&&) noexcept` | источник обнуляется |
| `operator=` | copy / move `noexcept` | **`ref` нового до `unref` старого** |
| dtor | `~Pooled()` | `unref` |
| `get` | `N* get() const noexcept` | указатель или `nullptr` |
| `operator*` | `N& operator*() const noexcept` | `assert(get())`; handle-семантика |
| `operator->` | `N* operator->() const noexcept` | |
| `operator bool` | `explicit ... const noexcept` | `get() != nullptr` |
| `raw` | `Handle raw() const noexcept` | |
| `arena` | `HotArena<N>* arena() const noexcept` | |

`const Pooled` даёт **неконстантный** `N&` — как указатель, а не как значение.
Это осознанно: хендл не владеет константностью объекта.

В Release `assert` снят `NDEBUG` → разыменование невалидного хендла = `nullptr`.

### 3.9 `Persisted` и жизненный цикл

```cpp
template <class P, class... O> struct Persisted {
    using payload = P; using origins = std::tuple<O...>;
    Pooled<P> handle;
    P& operator*()  const noexcept;
    P* operator->() const noexcept;
    explicit operator bool() const noexcept;
};
```

Единственная граница существования объекта в мире.

```cpp
template <class T> concept has_origins = requires { typename std::decay_t<T>::origins; };

template <has_origins T> auto persist(World& w, T&& v);
template <class L> requires is_lazy<std::decay_t<L>>::value
auto persist(World& w, L&& l);
```

`persist` **потребляет** значение и требует **rvalue**:

```
static_assert: persist() потребляет значение: передай std::move(...)
```

Создаёт объект в арене немедленно, возвращает `Persisted<P, Os...>` с сохранённой
историей. Lazy-перегрузка возвращает `Lazy`, оценивающий `persist` при
`sync_wait`.

#### Спавн / деспаун

| Функция | Сигнатура | Семантика |
|---|---|---|
| `WorldRoot::spawn<P>` | `static auto spawn(World&, A&&...)` | немедленно: `arena<P>().create(...)` → `Persisted<P, RootOrigin>` |
| `spawn_deferred<P>` | `auto spawn_deferred(World&, A&&...)` | `reserve_slot` сейчас, `try_commit` в `flush`. Дроп хендла до `flush` безопасно отменяет |
| `despawn_deferred` | `void despawn_deferred(World&, Persisted<P, O...>)` | принимает по значению, захватывает `keep` **перемещением**; `unref` в `flush` |

```cpp
auto h = arc::spawn_deferred<Tracked>(w, 42);
// h.handle.get() == nullptr — ещё не построен
w.cmd.flush();
// h->v == 42
arc::despawn_deferred(w, std::move(h));
w.sync_point();                       // объект разрушен
```

`despawn_deferred` гарантирует, что объект доживает до `flush`: `keep` держит
ссылку. Порядок ссылок: `unref` вызывающего, затем `keep` умирает вместе с
замыканием.

### 3.10 `Edge` и композиция

```cpp
template <class F, Policy pol = Policy{}, class Tag = void>
struct Edge {
    F f;
    using fn_type  = F;
    using tag_type = Tag;
    using Producer = std::conditional_t<std::is_void_v<Tag>, F, Tag>;
    static constexpr Policy policy = pol;

    template <class... Ins> auto operator()(Ins&&... ins) const;
};

template <class F> Edge(F) -> Edge<F>;
template <class F> auto edge(F f);
```

#### Модификаторы

Все возвращают **новый** `Edge` с изменённой политикой, исходный не меняется.

| Модификатор | Эффект |
|---|---|
| `.device()` / `.host()` | `policy.space` |
| `.split()` / `.periodic()` | `policy.phase` |
| `.on<Domain>()` | `policy.domain` (параметр шаблона, не аргумент) |
| `.tiles<N>()` | `policy.tile` |
| `.tagged<T>()` | явный `Producer = T` вместо типа функтора |

#### `operator()`

1. `seam_check<pol.space, std::decay_t<Ins>...>()` — статический запрет.
2. `Raw = std::invoke_result_t<const F&, const payload_t<Ins>&...>`.
3. `Out = drained_t<Raw>`, `R = step_t<Out, Producer, Ins...>`.
4. Если `Raw` — sender: возвращает `Lazy`, захватывающий функтор и входы
   pack-capture'ом. Иначе — `R{ f(payload(ins)...) }` синхронно.

Функтор вызывается через `const F&`. Побочных эффектов нет: только конструирует
результат.

#### Операторы

```cpp
template <class T, class F, Policy pol, class Tag>
requires (!is_lazy<std::decay_t<T>>::value)
auto operator|(T&& v, const Edge<F,pol,Tag>& e);

template <class L, class F, Policy pol, class Tag>
requires is_lazy<std::decay_t<L>>::value
auto operator|(L&& l, const Edge<F,pol,Tag>& e);

template <class F, Policy pol, class Tag, class... Ins>
auto join(const Edge<F,pol,Tag>& e, Ins&&... ins);
```

`|` — унарная композиция слева направо. `join` — многовходовое ребро.

```cpp
auto r = A{1} | e1 | e2 | arc::at<Barrier> | e3;
auto s = arc::join(sum2, B{2}, B{3});
auto t = arc::lazy([]{ return A{9}; }) | e1;   // Lazy
arc::sync_wait(t);
```

### 3.11 Документация из типов и мост в runtime

```cpp
template <class T> constexpr std::string_view type_name();
template <class T> void dump_origins();
template <class F> struct fn_traits;
```

`type_name` — из `__PRETTY_FUNCTION__` (GCC/Clang), `<?>` на прочих компиляторах
и при неудачном разборе. Возвращает `string_view` на статический литерал.

`dump_origins<T>()` печатает `payload <- O1 <- O2 ...`.

`fn_traits<F>` извлекает `ret` и `args`. Покрытые формы:

- `operator()` со всеми квалификаторами (`const`, `&`, `&&`, `noexcept` и комбинации);
- `R(*)(A...)`, `R(*)(A...) noexcept`;
- `R(&)(A...)`, `R(&)(A...) noexcept`.

**Generic-лямбды не выводятся** — для них `bake::GraphBuilder::add_edge_as<To>`.

---

## 4. `Core/bake.hpp` — динамический граф

### 4.1 Псевдонимы и `NodeId`

```cpp
using DestroyFn = void (*)(void*) noexcept;
using KernelFn  = bool (*)(void* out, void* const* ins, void* ctx,
                           DestroyFn destroy_prev) noexcept;
using CopyOutFn = bool (*)(void* dst, const void* src) noexcept;

template <class T> struct NodeId {
    uint32_t id = arc::kInvalid;
    using type = T;
    explicit operator bool() const noexcept;
};
```

`KernelFn` возвращает `false` при ошибке; **`out` при этом не тронут**.
`destroy_prev` разрушает предыдущего обитателя слота (может быть `nullptr`).

`NodeId<T>` типизирован: перепутать тип входа/выхода на уровне `bind` невозможно.

### 4.2 `CompiledNode`

Стёртое описание узла — вход для Lua / data-driven.

| Поле | Тип | Смысл |
|---|---|---|
| `type` | `std::type_index` | тип выхода |
| `input_types` | `vector<type_index>` | runtime-щит типов родителей |
| `size`, `align` | `uint32_t` | размер/выравнивание выхода; `align` — степень двойки |
| `kernel` | `KernelFn` | тело узла; обязателен для не-`external` |
| `destroy` | `DestroyFn` | деструктор выхода (`nullptr` для тривиальных) |
| `copy_out` | `CopyOutFn` | копирование выхода; заполняется в `mark_output` |
| `parents` | `vector<uint32_t>` | id родителей (только уже зарегистрированные) |
| `ctx` | `shared_ptr<void>` | контекст (функтор), удерживается планом |
| `label` | `std::string` | метка для отладки |
| `policy` | `arc::Policy` | домен/фаза/пространство |
| `external` | `bool` | `true` для корней (данные снаружи) |

### 4.3 `GraphBuilder`

| Метод | Сигнатура |
|---|---|
| `add_erased` | `uint32_t add_erased(CompiledNode n)` |
| `add_root<T>` | `NodeId<T> add_root(std::string_view label = {})` |
| `add<To>` | `NodeId<To> add(std::string_view label, F f, NodeId<Froms>... ps)` |
| `add_chain<Root>` | `NodeId<Last> add_chain(std::string_view label, NodeId<Root>, Fs... fs)` |
| `add_edge_as<To>` | `NodeId<To> add_edge_as(std::string_view label, const E&, NodeId<Froms>...)` |
| `add_edge` | `auto add_edge(std::string_view label, const E&, NodeId<Froms>...)` |
| `mark_output<T>` | `void mark_output(NodeId<T> n)` |
| `nodes` / `outputs` | `const vector<CompiledNode>&` / `const vector<uint32_t>&` |

#### `add_erased` — валидация

Бросает `std::invalid_argument`, если:

| Условие | Сообщение |
|---|---|
| родитель не зарегистрирован | `bake: родитель не зарегистрирован (DAG)` |
| `input_types.size() != parents.size()` | `bake: input_types.size != parents.size` |
| тип родителя не совпал | `bake: тип родителя не совпадает: <label>` |
| `size == 0` | `bake: size == 0: <label>` |
| `align` не степень двойки | `bake: align не степень двойки: <label>` |
| `kernel == nullptr` и `!external` | `bake: kernel == nullptr: <label>` |

Требование «родители только раньше» делает граф ациклическим по построению.

#### `add_root<T>`

Внешний вход: `external = true`, `kernel = nullptr`, данные приходят через
`bind_root`. Ограничений на `T` нет — копирование потребуется только если корень
помечен выходом.

#### `add<To>`

`static_assert`: `To` — `nothrow_move_constructible` и `nothrow_destructible`.

Кернел работает в безопасном порядке:

```
To tmp = f(inputs...);      // единственная точка, где может бросить
if (destroy_prev) destroy_prev(out);
new (out) To(std::move(tmp));
```

Функтор вызывается через `const F&` — узел обязан быть чистым, план разделяется
между `Executor`'ами и прогонами.

**`copy_out` здесь не создаётся.** Move-only тип можно ставить промежуточным
узлом; ограничение возникает только в `mark_output`.

#### `add_chain<Root>`

Compile-time fusion: цепочка функторов сворачивается в **один узел** — один
косвенный вызов, всё внутри инлайнится. `static_assert(sizeof...(Fs) > 0)`.

#### `add_edge_as<To>` / `add_edge`

Lossless-мост: вызывает **само ребро** `e(ins...)`, а не `e.f`, поэтому
сохраняются `seam_check`, происхождение и `drain_lazy`. `policy` копируется в узел.

`static_assert`: `arc::is_edge_v<E>` и `E::policy.space == Space::Host`
(reference executor host-only; device-рёбра идут в отдельный бэкенд).

`add_edge` выводит `To` через `fn_traits` — только для не-generic лямбд.
Для generic указывай `To` явно в `add_edge_as<To>`.

#### `mark_output<T>`

Помечает узел выходом **и создаёт `copy_out`**:

| Категория `T` | `copy_out` |
|---|---|
| `is_trivially_copyable` | `memcpy` |
| иначе | `static_assert(is_copy_assignable_v<T>)`, присваивание в `try/catch` |

Отсюда: **move-only нельзя положить выходом**, но можно промежуточным узлом.
Дубликаты разрешены — `bind_output` привяжет все вхождения.

`NodeId<void>` (используется в легаси-fusion) `copy_out` не создаёт.

### 4.4 `ExecutionPlan`

| Поле | Смысл |
|---|---|
| `nodes` | `vector<NodeExec>` — исполняемые узлы в порядке глубин |
| `inputs` | `vector<InputRef>` — слот или внешний корень |
| `outputs` | `vector<OutputRef>` — с `copy` и `type` |
| `slot_offsets`, `slot_sizes` | раскладка scratch |
| `slot_dtor` | деструктор последнего обитателя слота — **подсказка**, для cleanup не используется |
| `root_ids`, `root_types`, `root_index_of` | отображение корней |
| `levels` | `vector<Level>` — узлы по глубинам (для параллельного запуска) |
| `node_deps` | индексы предшественников в `nodes` (для async-бэкенда) |
| `scratch_size`, `scratch_alignment` | размер и выравнивание рабочего буфера |
| `contexts` | `shared_ptr` функторов, удерживаются живыми |

`NodeExec`: `kernel`, `ctx`, `first_input`, `num_inputs`, `out_slot`, `depth`,
`destroy_prev`, **`destroy`** (свой тип узла), **`original_id`** (id в билдере),
`policy`, `label`.

### 4.5 `bake()` — алгоритм

```cpp
inline ExecutionPlan bake(const GraphBuilder& gb);
```

Две фазы:

**`detail::prepare`** — достижимость от выходов, топосортировка (Кан), глубина
как longest-path, `consumer_count`, `root_index_of`. Бросает `std::invalid_argument`
при пустом графе, отсутствии выходов, выходе вне диапазона, выходе без `copy_out`,
цикле.

**`detail::compile`** — level-aware аллокация слотов:

- слот, освобождённый на глубине `d`, попадает в `free_pending` и становится
  доступен только на глубине `> d`;
- следствие: **выход узла не может алиасить его вход**, а узлы одного уровня
  не переиспользуют слоты друг друга → параллельный запуск уровня безопасен;
- выходы держат `consumer_count` на единицу больше — их слоты не освобождаются;
- офсеты раскладываются по убыванию выравнивания, арифметика в `size_t` с
  проверкой на переполнение `uint32_t`.

Сложность: `O(N + E)` плюс аллокации. Разовая операция на загрузке сцены.

### 4.6 `Executor`

Референсный бэкенд: синхронный, детерминированный, `run()` без аллокаций.

```cpp
struct Status {
    bool        ok   = false;
    size_t      node = size_t(-1);      // индекс в plan_.nodes
    const char* what = nullptr;         // label узла или причина
    uint32_t    id   = arc::kInvalid;   // исходный id в GraphBuilder
    explicit operator bool() const noexcept;
};
```

| Метод | Сигнатура | Бросает |
|---|---|---|
| ctor | `explicit Executor(ExecutionPlan)` | `bad_alloc` (scratch) |
| move | ctor / `operator=` `noexcept` | — |
| `plan` | `const ExecutionPlan& plan() const noexcept` | — |
| `bind_root<T>` | `void bind_root(NodeId<T>, T*)` | `invalid_argument`: не root, `nullptr`, тип не совпал |
| `bind_output<T>` | `void bind_output(NodeId<T>, T*)` | `invalid_argument`: `nullptr`, тип не совпал, не `mark_output` |
| `bind_root_erased` | `bool bind_root_erased(uint32_t, void*, std::type_index)` | — (возвращает `false`) |
| `ready` | `bool ready() const noexcept` | — |
| `run` | `Status run() noexcept` | — |
| dtor | `~Executor()` | — |

Некопируемый. Перемещение корректно rebasing'ом указателей; moved-from
объект не разрушает чужие слоты.

`bind_output` привязывает **все** вхождения узла (дубликаты поддержаны).

`bind_root_erased` — runtime-щит для Lua: проверка по `typeid` один раз при
биндинге, не в `run()`. Отвергает `nullptr`.

#### `run()`

1. `ready()` — иначе `Status{false, -1, "не все входы/выходы привязаны"}`.
2. Плоский цикл по `plan_.nodes`: вызов `kernel`. При `false` — `cleanup()` и
   `Status{false, k, label, original_id}`.
3. После успеха: `slot_live_[out_slot] = 1`, `slot_cur_[out_slot] = n.destroy`.
4. Копирование выходов через `copy_out`; при `false` — `cleanup()` и `Status`.
5. `cleanup()`, `Status{true, 0, nullptr}`.

#### Время жизни слотов

`scratch` живёт только внутри `run()`. После возврата содержимое разрушено.
**Асинхронная работа не должна ссылаться на scratch** — для `stdexec` нужен
отдельный бэкенд с владением в operation state.

Выходы копируются в буферы пользователя **до** `cleanup()`.

#### `cleanup()` и корректность при ошибке

Разрушает ровно те слоты, что построены в этом прогоне, деструктором
**текущего** обитателя (`slot_cur_`), а не последнего по плану.

Это существенно: кернел может упасть только **до** `destroy_prev(out)`, значит
в переиспользованном слоте ещё жив **предыдущий** объект. Деструктор последнего
обитателя был бы чужим — UB или утечка.

Если все типы узлов тривиально разрушаемы, `cleanup()` пропускается целиком
и записи `slot_live_`/`slot_cur_` не делаются.

### 4.7 Легаси: `bake_fusion.hpp`

`bake_fused(gb) -> FusedPlan{plan, chains}` — runtime-fusion цепочек через
ping-pong буферы в контексте. **Не собирается, не тестируется, не используется.**
Оставлен для справки; compile-time `add_chain` его заменяет.

---

## 5. `Interop/EnTTInterop.hpp` — модуль мира

Namespace `arc::ecs`. `static_assert(sizeof(entt::entity) <= sizeof(uint32_t))`.

### 5.1 `RegistryRef` и `EntityWorld`

```cpp
struct RegistryRef {
    entt::registry* reg = nullptr;
    explicit operator bool() const noexcept;
};
```

Тривиально копируемая capability — годится как `bake` root. Сам `registry`
некопируемый и корнем быть не может.

```cpp
class EntityWorld {
public:
    explicit EntityWorld(arc::World& w);
    arc::World&     world()    noexcept;
    entt::registry& registry() noexcept;
    RegistryRef     ref()      noexcept;
    void sync_point(uint32_t budget = arc::kInvalid);
    ~EntityWorld();
};
```

Реестр — **член** `EntityWorld`, эксклюзивное владение. Никаких `shared_ptr`.
Некопируемый и неперемещаемый: команды держат `&reg_` сырым указателем.

**Деструктор — точка синхронизации.** Сливает **всю** очередь `arc::World`
(`while (cmd.pending()) cmd.flush()`), пока реестр ещё жив. Это глобальный
барьер: команды других модулей и других `EntityWorld` на том же `World`
исполнятся тоже. Осознанный размен — простота против локальности.

### 5.2 Операции

**Немедленные — только в `sync_point`:**

```cpp
template <class... Cs> entt::entity spawn(EntityWorld&, Cs&&... cs);
```

**Отложенные (по умолчанию):**

| Функция | Семантика | Проверка при исполнении |
|---|---|---|
| `spawn_deferred<Cs...>` | `create()` **сразу**, компоненты после `flush` | `valid(e)` |
| `spawn_deferred_batch<Cs...>` | принимает `vector<tuple<Cs...>>` по значению, создаёт N id сразу | `valid(e)` на каждый |
| `despawn_deferred` | `destroy` после `flush` | `valid(e)` — ABA-безопасно |
| `emplace_deferred<C>` | `emplace_or_replace<C>` после `flush` | `valid(e)` |
| `remove_deferred<C>` | `remove<C>` после `flush` | `valid(e) && all_of<C>(e)` |

`spawn_deferred` **полу-отложенный**: id нужен немедленно, поэтому `create()`
выполняется сразу. Это структурная мутация вне `sync_point` — осознанное
исключение, документированное здесь.

Повторный `despawn` и `despawn` уже мёртвой сущности безопасны: `valid()`
проверяет версию.

### 5.3 Итерация

```cpp
template <class... Cs, class F> void each(EntityWorld&, F f);
```

`for (auto t : registry.view<Cs...>().each()) std::apply(f, t)`.

**View не переживает структурную мутацию.** `f` не имеет права создавать/
уничтожать сущности и добавлять/удалять компоненты — для этого `*_deferred`.

### 5.4 `Reclaimer<T, Cap>`

Уводит тяжёлый ресурс в `Graveyard` вместо немедленного разрушения.

```cpp
template <class T, size_t Cap> class Reclaimer {
public:
    explicit Reclaimer(arc::Graveyard<T, Cap>& gy) noexcept;
    ~Reclaimer();                                  // detach()
    void attach(entt::registry& r);
    void detach() noexcept;
    void on_destroy(entt::registry& r, entt::entity e);
    uint64_t inline_destroyed() const noexcept;
};

template <class T, size_t Cap>
void attach_reclaimer(entt::registry& r, Reclaimer<T, Cap>& rec);
```

Некопируемый. `attach` сначала отключает предыдущий реестр.

**Деструктор отключается от сигнала.** Иначе реестр, переживающий рекламатор,
стрелял бы `on_destroy` по висячему указателю.

**Порядок объявления:** `EntityWorld`, затем `Graveyard` и `Reclaimer` —
чтобы рекламатор умирал раньше реестра и успевал отключиться.

**Требование к `T`:** после `move` источник обязан быть «пустым»
(деструктор — no-op). EnTT разрушает moved-from объект сразу после сигнала.

`on_destroy`: `push` в кольцо; при заполнении — до 64 попыток `pop_destroy` +
повторный `push`; крайний случай — `++inline_destroyed_`, EnTT разрушит сам.

### 5.5 Lua-граница

```cpp
inline uint32_t     to_u32(entt::entity e) noexcept;
inline entt::entity from_u32(uint32_t v)   noexcept;
inline bool         alive(EntityWorld& w, uint32_t v) noexcept;
```

Сущность наружу — число; валидность проверяется отдельно. `alive` отвергает
`entt::null` до обращения к `registry::valid()`.

**Исключение не должно пересекать границу Lua.** Обёртка `lua_CFunction`
ловит всё и возвращает код ошибки: раскрутка через фреймы Lua (C) — UB.

### 5.6 Происхождение

```cpp
template <class... O> using Entity = arc::derived_t<entt::entity, O...>;
template <class... Cs> auto spawn_tagged(EntityWorld&, Cs&&... cs);
```

`entt::entity` — enum, поэтому `Entity<O...>` = `Boxed<entt::entity, O...>`,
ноль накладных. `spawn_tagged` возвращает `Entity<RootOrigin>`.

Специализации `space_of`: `entt::entity` и `RegistryRef` → `Host`.

---

## 6. Тестовая инфраструктура

### `tests/check.hpp

```cpp
inline int g_total = 0, g_failed = 0;
#define CHECK(...)      // variadic: запятые внутри <> не режут аргументы
#define RUN(fn)
#define TEST_SUMMARY()  // печатает итог, возвращает 0/1 для main()
```

`CHECK` **обязан быть variadic**: препроцессор не знает про `<>`, и
`CHECK(all_of<A, B>(e))` без `__VA_ARGS__` развалился бы на два аргумента.
Типовые проверки — через `static_assert` (keyword, не макрос).

### Compile-fail тесты

Таргеты `cf_*` объявлены `EXCLUDE_FROM_ALL` — в обычную сборку не входят.
Тест запускает сборку таргета через `tests/compile_fail/expect.cmake`, который:

1. требует **ненулевого** кода возврата (сборка обязана упасть);
2. **отбраковывает** падение на ненайденном `#include` — это сломанный путь,
   а не проверка гарантии;
3. требует совпадения лога с ожидаемым маркером.

| Тест | Маркер |
|---|---|
| `cf_seam_host_reads_device` | `seam_check` |
| `cf_seam_device_reads_host` | `seam_check` |
| `cf_seam_derived_device` | `seam_check` |
| `cf_bind_root_wrong_type` | `bind_root` |
| `cf_moveonly_bake_output` | `copy-assignable` |

Без п.2–3 тесты зеленели бы при любой опечатке в пути. Дополнительный контроль —
время: тест, реально компилирующий заголовки, стоит ~1 s; упавший на
препроцессоре — ~0.1 s.

### Guard в CMake

`compile_fail` файл, попавший в обычный таргет (CLion любит дописывать новые
`.cpp` во все таргеты), ловится на этапе конфигурации с внятным сообщением.

---

## 7. Сводка контрактов

| # | Контракт | Последствие нарушения |
|---|---|---|
| 1 | `commit`/`unref` только в `sync_point` | гонка, инвалидированные указатели |
| 2 | Внутри фазы указатели стабильны; `grow`/swap-remove их ломают | висячие указатели |
| 3 | `HotArena<T>`: nothrow move + nothrow dtor | `std::terminate` |
| 4 | `Graveyard`: `Cap` — степень 2 ≥ 2; dtor `T` не трогает движок | UB / реентерабельность |
| 5 | Команды во время `flush` → следующий `flush` | — (гарантия библиотеки) |
| 6 | Замыкание команды: nothrow dtor | `std::terminate` |
| 7 | `bake`: `To` nothrow move + dtor | слот остаётся разрушенным |
| 8 | `copy_assignable` — только для выходов | ошибка компиляции в `mark_output` |
| 9 | Функтор узла вызывается через `const F&` | mutable-состояние разделяется между прогонами |
| 10 | `scratch` живёт только внутри `run()` | висячие ссылки в async |
| 11 | Host ↔ Device запрещён; `Upload` — граница | ошибка компиляции |
| 12 | `take`/`persist` потребляют; `persist` требует rvalue | опустошённый lvalue |
| 13 | `~EntityWorld` сливает всю очередь `World` | раннее исполнение чужих команд |
| 14 | `Graveyard`/`Reclaimer` объявлять после `EntityWorld` | вызов по висячему указателю |
| 15 | `World` однопоточный | гонка (в Debug — `assert`) |
| 16 | Исключение не пересекает границу Lua/C | UB при раскрутке |
| 17 | `f` в `each` не трогает структуру | инвалидированный view |
| 18 | `Pooled::operator*` в Release без проверки | разыменование `nullptr` |

---

## 8. Диагностика: что означает ошибка

### `static_assert`

| Сообщение | Причина | Что делать |
|---|---|---|
| `хостовый шаг читает device-ресурс: нужен явный readback` | host-ребро получило `Device` вход | добавь ребро readback (`Space::Upload`) |
| `device-шаг читает host-ресурс: нужен явный upload` | device-ребро получило `Host` вход | добавь upload |
| `T: nothrow move+dtor` | тип не годится для `HotArena` | сделай move/dtor `noexcept` или храни вне арены |
| `T: nothrow-dtor` | `Graveyard`/команда с бросающим деструктором | сделай dtor `noexcept` |
| `Cap: степень двойки >= 2` | ёмкость кольца | исправь `Cap` |
| `To: nothrow-move (exception-safety слота)` | `bake` не может безопасно перестроить слот | сделай move `noexcept` |
| `нетривиальный output: copy-assignable` | move-only помечен выходом | выводи копируемый тип или сними `mark_output` |
| `take() нельзя применять к view или к объекту мира` | `take` на `In`/`Pooled`/`Persisted` | читай через `payload`, не владей через `take` |
| `persist() потребляет значение: передай std::move(...)` | передан lvalue | добавь `std::move` |
| `reference executor host-only; device-рёбра идут в stdexec/GPU backend` | device-ребро в `add_edge_as` | нужен отдельный бэкенд |
| `ожидается arc::Edge` | в `add_edge_as` передан не `Edge` | оберни в `arc::edge(...)` |
| `команда: nothrow-dtor` | замыкание с бросающим деструктором | сделай dtor `noexcept` |
| `ARC_ORIGIN_MAX должен быть >= 2` | слишком маленький лимит истории | подними значение |

### Runtime-исключения

| Исключение | Откуда |
|---|---|
| `invalid_argument("bake: ...")` | `add_erased`, `mark_output`, `prepare`, `bind_root`, `bind_output` |
| `length_error("CmdBuffer: команда слишком большая")` | размер замыкания не влезает в `uint32_t` |
| `bad_alloc` | рост буферов, `make_shared`, `scratch` |

### `assert` (Debug)

| Сообщение | Причина |
|---|---|
| `commit: невалидный или уже построенный слот` | двойной `commit` или отменённый резерв |
| `World: доступ не с владеющего потока` | обращение к `World` из другого потока |

### `Status` от `run()`

| `what` | Смысл |
|---|---|
| `не все входы/выходы привязаны` | `ready() == false` |
| `<label узла>` | кернел вернул `false`; `node` — индекс в плане, `id` — исходный id |
| `copy_out` | копирование выхода бросило |

---

## 9. Не реализовано

| Механизм | Состояние |
|---|---|
| `PhaseToken::epoch()` | ведётся, но нигде не проверяется |
| `Policy.phase` / `domain` / `tile` | метаданные; `seam_check` читает только `space` |
| `owner_domain`-шов | не начато; специализации в `EnTTInterop.hpp` закомментированы |
| Асинхронный бэкенд (`stdexec`) | шов есть (`is_sender`, `sender_value`, `drain_lazy`), бэкенда нет |
| `noexcept`-кернелы | сейчас все кернелы в `try/catch`. План: выбирать плоский кернел без ловли по `is_nothrow_invocable_r_v`, строгий режим — `static_assert` |
| Параллельный запуск уровней | `levels` и `node_deps` готовы, исполнитель синхронный |
| `bake_fusion.hpp` | легаси, не собирается |
| Реальные адаптеры (PhysX/FMOD/рендер) | не начато |