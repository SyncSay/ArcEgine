# `arc_engine` — Техническая документация

> **Версия:** 0.1.0  
> **Стандарт:** C++20 (собирается в режиме `-std=c++23`)  
> **Тип:** header-only, слой оркестрации игрового движка  
> **Дата последнего обновления:** 2026

---

## Содержание

1. [Общее назначение](#1-общее-назначение)
2. [Карта проекта](#2-карта-проекта)
3. [Поток выполнения](#3-поток-выполнения)
4. [Подробный разбор модулей и API](#4-подробный-разбор-модулей-и-api)
5. [Схемы данных и форматы](#5-схемы-данных-и-форматы)
6. [Обработка ошибок и узкие места](#6-обработка-ошибок-и-узкие-места)
7. [Производительность](#7-производительность)
8. [Дорожная карта](#8-дорожная-карта)

---

## 1. Общее назначение

### Главная цель

`arc_engine` — слой **декларации и оркестрации** игрового движка. Он не вычисляет физику, не рендерит и не микширует звук. Его задача — описать, **как подсистемы зависят друг от друга**, и исполнить это описание. Тяжёлая работа делегирована внешним библиотекам (PhysX, FMOD, рендер), асинхронность — `stdexec` (планируется). Сверху сидит Lua с геймплейной логикой и конфигурирует граф.

Цепочка на верхнем уровне:

```
вход:  декларация рёбер (Edge + |) или динамический граф (bake)
   ↓   компиляция в план исполнения
   ↓   привязка внешних данных (корни) и приёмников (выходы)
выход: синхронный детерминированный прогон, заполнение выходных буферов
```

Главный тезис: **происхождение данных и границы исполнения известны на этапе компиляции**. Никаких «структур, которые непонятно откуда взялись».

### Контекст использования

| Кто вызывает | Как |
|---|---|
| Игровой цикл | Один `Executor::run()` за кадр или фиксированный шаг |
| Загрузчик сцены | `bake()` — один раз на сцену, `bind_root`/`bind_output` — один раз на план |
| Геймплей / логика | `Edge + \|` — чистая композиция без состояния |
| Мир / сущности | `arc::ecs::EntityWorld` поверх `entt::registry` |
| Lua | `add_erased` + `bind_root_erased` (runtime-щит по `typeid`) |
| Тесты | Свежий `arc::World` на каждый кейс, `CHECK` вместо `assert` |

### Ключевые ограничения и допущения

- **Компилятор — C++20+** (pack-capture в лямбдах, class-type NTTP `Policy`, concepts, designated initializers).
- **Header-only.** Статических `.cpp` нет; всё инстанцируется в единице трансляции.
- **`Executor` — синхронный, однопоточный, референсный.** Асинхронная работа **не должна** ссылаться на `scratch`: время жизни слотов ограничено вызовом `run()`. Для `stdexec` — отдельный бэкенд.
- **`HotArena`** требует от `T` `nothrow_move_constructible && nothrow_destructible`.
- **`CmdBuffer`:** команды, добавленные во время `flush()`, исполняются на **следующем** `flush()`.
- **Структурная мутация арен** (`commit`/`unref`) — только в `sync_point`. Внутри фазы указатели стабильны.
- **`bake`** для нетривиальных выходов требует от `To` `copy_assignable` (нужен `copy_out`). Move-only выход в граф не положить.
- **`add_edge_as`** принимает только `Space::Host` рёбра; device-рёбра требуют отдельного бэкенда.

---

## 2. Карта проекта

```
/
├── CMakeLists.txt              # таргеты, санитайзеры, Release-флаги
├── main.cpp                    # точка входа (тесты / бенчмарки)
│
├── Core/                       # ЯДРО (зависимости только вниз)
│   ├── arc.hpp                 # хранилище: арены, грэйвьярд, команды, мир
│   ├── arc_core.hpp            # происхождение, политики, Edge, мир-обёртки
│   └── bake.hpp                # runtime-граф: билдер, план, исполнитель
│
├── Interop/
│   └── EnTTInterop.hpp         # интеграция с EnTT (модуль мира)
│
├── bench/
│   ├── bench.hpp               # микро-каркас бенчмарков
│   ├── bench.cpp               # бенчмарки arc + bake
│   └── bench_entt.cpp          # бенчмарки EnTT
│
├── tests/
│   ├── check.hpp               # макросы CHECK / RUN / TEST_SUMMARY
│   ├── ArchGraphTest.cpp       # доп. тесты
│   └── compile_fail/           # тесты, обязанные НЕ скомпилироваться
│       ├── seam_device_reads_host.cpp
│       ├── seam_host_reads_device.cpp
│       ├── bind_root_wrong_type.cpp
│       └── moveonly_bake_output.cpp
│
└── [легаси, не используется]
    ├── GrahpCore.hpp           # старая модель «наследование = происхождение»
    └── bake_fusion.hpp         # fusion под старый bake (Producer)
```

### Направление зависимостей

```
arc  ←  arc_core  ←  bake  ←  arc_entt (Interop)
 │        │           │            │
 │        │           │            └─ entt::registry (внешняя)
 │        │           └─ ExecutionPlan / Executor
 │        └─ Edge / Policy / seam_check / persist
 └─ HotArena / Graveyard / CmdBuffer / World
```

Ядро **не знает** про рендер, физику, звук или EnTT. Интероп-слой зависит от ядра, но не наоборот.

---

## 3. Поток выполнения

### 3.1 Инициализация (старт)

1. `main()` → создаётся `arc::World` — владелец арен и буфера команд.
2. Поверх него — `arc::ecs::EntityWorld` (модуль мира на `entt::registry`). Реестр обёрнут в `shared_ptr`, чтобы отложенные команды переживали `EntityWorld`.
3. Спавн сущностей: `arc::ecs::spawn(ew, Position{}, Velocity{})` → `registry.create()` + `emplace`. Немедленные операции допустимы **только в `sync_point`**.

### 3.2 Основной сценарий (кадр)

Два пути описания вычислений:

#### Путь A — статический (`Edge + |`)

```cpp
auto r = A{1} | e1 | e2 | arc::at<Barrier> | e3;   // Derived<C, origins...>
```

Каждый `|` вызывает `Edge::operator()`:
1. `seam_check<pol.space, Ins...>()` — статический запрет хост↔девайс.
2. Вывод `Raw = invoke_result_t` и `Out = drained_t<Raw>`.
3. `step_t<Out, Producer, Ins...>` приписывает происхождение и производителя.
4. Конструирует результат: синхронно `R{f(payload(ins)...)}` или `lazy(...)` для sender.

Всё инлайнится; цена композиции ~0.5 нс.

#### Путь B — динамический (`bake`)

```cpp
1. GraphBuilder::add_root<T>()            → NodeId<T>
2. GraphBuilder::add<To>(label, f, ids...) → NodeId<To>   (типизированно)
   или add_erased(CompiledNode)           → uint32_t       (Lua, runtime-щит)
3. GraphBuilder::mark_output(id)
4. bake(gb)                               → ExecutionPlan
5. Executor(plan)
6. bind_root(id, T*) / bind_output(id, T*)
7. run() → Status{ok, node, what}
```

Внутри `bake()`:
- `detail::prepare()` — достижимость от выходов, топосортировка (Кан), глубина, счётчики консьюмеров, уровни.
- `detail::compile()` — **level-aware** аллокация слотов (слот, освобождённый на уровне `d`, переиспользуется только на `>d` → алиасинг невозможен, параллельный запуск уровня безопасен), раскладка офсетов по выравниванию, сборка `node_deps`.

`Executor::run()` — плоский цикл **без аллокаций**: вызывает `kernel` каждого узла, ставит `slot_live_[out_slot]=1`, копирует выходы через `copy_out`, затем `cleanup()` разрушает только построенные в этом `run` слоты.

#### Условия ветвления

| Условие | Путь |
|---|---|
| Топология известна на этапе компиляции | `Edge + \|` (путь A) |
| Динамическая топология / общие подвыражения / data-driven | `bake` (путь B) |
| Ребро хостовое | `Executor` (reference) |
| Ребро `Space::Device` | `static_assert` в `add_edge_as`; нужен GPU/stdexec-бэкенд |
| Кернел вернул `false` | `run()` делает `cleanup()` и возвращает `{false, k, label}` |
| `add_erased` с неверным типом родителя | бросает `std::invalid_argument` |

### 3.3 Асинхронность / фоновые процессы

Пока **отсутствует**. Шов для `stdexec` заложен: `arc::is_sender`, `sender_value`, `drained_t`, `drain_lazy`. Асинхронное ребро возвращает `lazy([f, ...in]{ return R{ drain_lazy(f(payload(in)...)) }; })`. Реальный асинхронный бэкенд — отдельная задача; он не должен ссылаться на `scratch`.

### 3.4 Завершение работы

`arc::World::~World()`:
1. Дофлушивает `cmd` (`while (cmd.pending()) cmd.flush()`).
2. **Фикспойнт-цикл:** пока любая арена `has_pending()` (живые объекты или непустой грэйвьярд), вызывает `clear_all()`. Гасит кросс-арендные ссылки, пока все арены ещё живы.
3. Разрушается `arenas_` (`unordered_map` владельцев арен).

---

## 4. Подробный разбор модулей и API

### 4.1 `Core/arc.hpp`

**Роль:** фундамент хранения — генерационные арены, отложенная деструкция, буфер команд, мир.

#### Константы

| Имя | Тип | Значение |
|---|---|---|
| `arc::kInvalid` | `uint32_t` | `max<uint32_t>` — маркер «нет значения» |

#### `Graveyard<T, Cap>`

SPSC-кольцо отложенной деструкции. `unref` не разрушает объект сразу, а сдвигает его сюда; `drain` разрушает на владеющем потоке.

| Поле | Тип | Смысл |
|---|---|---|
| `buf_` | `unique_ptr<Cell[]>` | ячейки: `atomic<size_t> seq` + `alignas(T) byte storage[sizeof(T)]` |
| `head_`, `tail_` | `atomic<size_t>` | курсоры, `alignas(64)` против ложного шаринга |

**Методы:**

| Метод | Сигнатура | Что делает | Побочный эффект |
|---|---|---|---|
| `push` | `bool push(T&&) noexcept` | ставит в хвост; `false`, если кольцо полно | перемещает `v`, инкрементирует `tail_` |
| `pop_destroy` | `bool pop_destroy() noexcept` | разрушает значение в голове | декрементирует живой объект |
| `size_approx` | `size_t() const noexcept` | оценка размера, защита от underflow | нет |

**Контракт:** деструктор `T` при фоновом `drain` не должен трогать состояние движка. `Cap` — степень двойки ≥ 2.

#### `HotArena<T, GraveCap>`

Плотный пул одного типа с генерационными хендлами. Указатели стабильны внутри фазы; `grow()` и `swap-remove` в `unref` их инвалидируют — это и есть `sync point`.

**`Handle`:** `slot (uint32)` + `gen (uint32)`. Защита от ABA: при переиспользовании слота `gen` растёт.

**Методы:**

| Метод | Сигнатура | Что делает | Побочный эффект |
|---|---|---|---|
| `reserve_slot` | `Handle()` | резервирует слот, `refs=1`, `dense=kInvalid` | может зарезервировать `free_slots_` |
| `try_commit` | `bool(Handle, A&&...)` | двухфазное создание; `false`, если резерв отменён | может вызвать `grow()` |
| `commit` | `void(Handle, A&&...)` | то же + `assert` | как выше |
| `create` | `Handle(A&&...)` | `reserve_slot` + `commit` | как выше |
| `ref` / `unref` | `bool(Handle) noexcept` | подсчёт ссылок | `unref` при обнулении: `retire` + swap-remove |
| `drain` | `uint32_t(budget) noexcept` | разрушает из грэйвьярда | декрементирует объекты |
| `get` / `live` | `T*(Handle) / bool(Handle)` | доступ / проверка | нет |
| `has_pending` | `bool() const noexcept` | `size_>0 \|\| graveyard не пуст` | нет |
| `clear` | `void() noexcept` | разрушает живые, дренирует, освобождает память | полное обнуление |

**Внутренние помощники:**
- `grow(capacity)` — переезд в новый буфер с перемещением всех живых.
- `retire(d)` — если кольцо полно: `drain(64)` → повтор → крайний случай `inline` (`inline_destroyed_++`).

#### `CmdBuffer`

Единственная точка структурной мутации. Команды копятся и применяются в `flush`. Реализация в КБ — `std::vector<std::function<void()>>` с swap-на-батч. В обсуждении дана альтернатива на монотонной арене (без `std::function`), но в Release `std::function` с SSO показывает те же ~3.8 нс, поэтому выбор за пользователем.

| Метод | Сигнатура | Что делает | Побочный эффект |
|---|---|---|---|
| `push` | `template<F> void push(F)` | добавляет команду | пишет в `cmds_` |
| `flush` | `void()` | swap на батч, исполнение | вызывает команды; добавленные во время `flush` уходят в следующий батч |
| `pending` | `size_t() const noexcept` | количество в очереди | нет |

#### `PhaseToken`

`epoch_ (uint64)` — счётчик окон стабильности указателей. `advance()` вызывается в `sync_point`.

#### `World`

Инстанс-владелец арен. Тест = свежий `World`.

| Поле | Тип | Смысл |
|---|---|---|
| `cmd` | `CmdBuffer` | буфер команд |
| `phase` | `PhaseToken` | счётчик эпох |
| `arenas_` | `unordered_map<type_index, unique_ptr<Base>>` | арены по типу |

**Методы:**

| Метод | Сигнатура | Что делает | Побочный эффект |
|---|---|---|---|
| `arena<T>` | `HotArena<T>&()` | lookup/создание арены по `typeid` | мутирует реестр → только в `sync_point` или после прогрева типов |
| `sync_point` | `void(uint32_t budget)` | `cmd.flush()` → `drain_all` → `phase.advance()` | применяет отложенные мутации |
| `drain_all` | `void(uint32_t)` | `drain` по всем аренам | разрушает отложенные объекты |
| `~World` | — | фикспойнт-деструктор (см. 3.4) | гасит кросс-арендные ссылки |

---

### 4.2 `Core/arc_core.hpp`

**Роль:** происхождение данных, политики исполнения, композиция `Edge`, обёртки мира.

#### Происхождение (ноль байт)

| Сущность | Что делает |
|---|---|
| `Derived<P, O...> : P` | наследование для обычных классов; ноль байт сверху |
| `Boxed<P, O...>` | обёртка для `final` / не-классов / абстрактных; конверсии в `P&` — `explicit` |
| `derived_t` | выбирает `Derived` или `Boxed` по `is_class && !final && !abstract` |
| `payload_t<T>` | вытаскивает `payload` |
| `origins_of<T>` | вытаскивает `tuple` происхождений |
| `payload_access<T>` | единая точка доступа к нагрузке |
| `take(T&&)` | извлекает нагрузку **перемещением** (для move-only); `static_assert` против `In`/`Pooled`/`Persisted` |

#### `step_t<NewP, Producer, Ins...>`

Ключевой механизм. Новый шаг приписывает: истории входов + `payload`'ы входов + **производителя** (`Producer` — тип функтора или явный тег). Каждая лямбда имеет уникальный тип → два разных ребра дают разные типы даже при одинаковом `payload`.

`cap_origins` обрезает историю до `ARC_ORIGIN_MAX` (24) + маркер `OriginOverflow`, чтобы типы не росли квадратично.

#### `checkpoint<Tag>(v)`

**Режет** историю: возвращает `derived_t<P, Checkpoint<Tag>>`; прошлые `origins` отбрасываются. Барьер типов на глубоких цепочках. Пайп-форма: `v | arc::at<Tag>`.

#### Пространство / фаза / домен

| Перечисление | Значения |
|---|---|
| `Space` | `Host`, `Device`, `Upload` |
| `Phase` | `Sync`, `Split`, `Periodic` |
| `Domain` | `Any`, `CPU`, `Physics`, `Audio`, `Render`, `IO` |

`Policy { space, phase, domain, tile }` — метаданные исполнения **в типе ребра**.

| Сущность | Назначение |
|---|---|
| `In<P, S>` | view с пространством |
| `DeviceBuffer<T>` | device-буфер (`{ptr, count}`) |
| `space_of<T>` | дефолт `Host`; специализации для `In`, `DeviceBuffer` |
| `seam_check<run, Ins...>()` | статический запрет: хост не читает device и наоборот |

#### Периименование / модификаторы `Edge`

`Edge<F, Policy, Tag>`. Модификаторы возвращают новый `Edge` с изменённой политикой:

| Модификатор | Возвращает |
|---|---|
| `.device()` / `.host()` | с изменённым `space` |
| `.split()` / `.periodic()` | с изменённым `phase` |
| `.on<Domain>()` | с изменённым `domain` (шаблонный параметр, не рантайм-аргумент) |
| `.tiles<N>()` | с изменённым `tile` |
| `.tagged<T>()` | с явным тегом производителя |

**`Edge::operator()(ins...)`:**
1. `seam_check<pol.space, Ins...>()`.
2. `Raw = invoke_result_t<const F&, const payload_t<Ins>&...>`.
3. `Out = drained_t<Raw>`, `R = step_t<Out, Producer, Ins...>`.
4. Если `Raw` — sender: `lazy([f, ...in]{ return R{ drain_lazy(f(payload(in)...)) }; })`.
5. Иначе: `R{ f(payload(ins)...) }` — синхронно, ноль накладных.

Побочные эффекты: только конструирует результат; состояния не меняет. Зависимости: `seam_check`, `step_t`, `payload`, `drain_lazy`.

#### `Pooled<N>`

RAII-хендл в арену конкретного `World`. Хранит `HotArena<N>*` + `Handle`. В операторе присваивания `ref` нового **до** `unref` старого. Деструктор делает `unref`.

#### `Persisted<P, O...>`

Единственная граница существования. `payload = P`, `origins`, содержит `Pooled<P> handle`.

#### `persist(World&, T&&)`

Потребляет значение (`take`), создаёт в арене, возвращает `Persisted<P, O...>`. Работает с `Lazy`.

#### Отложенные мутации

| Функция | Что делает | Гарантия |
|---|---|---|
| `spawn_deferred<P>(World&, A&&...)` | `reserve_slot` сейчас, `try_commit` в `flush` | если хендл дропнули до `flush`, `try_commit` безопасно откажет |
| `despawn_deferred(World&, Persisted)` | захватывает `keep`-копию хендла (+1 ref) | объект гарантированно доживает до `flush` |

#### `WorldRoot::spawn(World&, A&&...)`

Немедленный спавн: `arena<P>().create(...)` → `Persisted<P, RootOrigin>`.

#### Документация из типов

- `type_name<T>() -> string_view` — имя типа из `__PRETTY_FUNCTION__`.
- `dump_origins<T>()` — печатает родословную.

#### `fn_traits<F>`

Мост в runtime-граф. Извлекает `ret` и `args` из `operator()` или указателя на функцию. **Не работает с generic-лямбдами** — для них `add_edge_as<To>`.

---

### 4.3 `Core/bake.hpp`

**Роль:** динамический граф, референсный синхронный исполнитель.

#### Псевдонимы

| Имя | Сигнатура | Смысл |
|---|---|---|
| `DestroyFn` | `void(*)(void*) noexcept` | деструктор слота |
| `KernelFn` | `bool(*)(void* out, void* const* ins, void* ctx, DestroyFn destroy_prev) noexcept` | возвращает `false` при ошибке; `out` при этом **не тронут** |
| `CopyOutFn` | `bool(*)(void* dst, const void* src) noexcept` | копирование выхода |

#### `NodeId<T>`

Типизированный идентификатор узла. `id`, `using type = T`. Перепутать тип входа/выхода на уровне `bind` невозможно.

#### `CompiledNode`

Стёртое описание узла:

| Поле | Тип | Смысл |
|---|---|---|
| `type` | `type_index` | тип выхода |
| `input_types` | `vector<type_index>` | runtime-щит для динамического пути |
| `size` / `align` | `uint32_t` | размер/выравнивание выхода |
| `kernel` | `KernelFn` | тело узла |
| `destroy` / `copy_out` | `DestroyFn` / `CopyOutFn` | деструктор и копир выхода |
| `parents` | `vector<uint32_t>` | id родителей |
| `ctx` | `shared_ptr<void>` | контекст (функтор) |
| `label` | `string` | метка для отладки/профилирования |
| `policy` | `arc::Policy` | домен/фаза/пространство |
| `external` | `bool` | true для корней |

#### `GraphBuilder`

| Метод | Сигнатура | Что делает | Бросает |
|---|---|---|---|
| `add_erased` | `uint32_t(CompiledNode)` | динамический вход для Lua; проверка типов | `invalid_argument`, если родитель не зарегистрирован, `input_types.size != parents.size`, или тип родителя не совпадает |
| `add_root<T>` | `NodeId<T>(string_view)` | внешний вход | `static_assert(copy_constructible)` |
| `add<To>` | `NodeId<To>(label, F, NodeId<Froms>...)` | типизированное добавление | `static_assert` на `nothrow-move` и `nothrow-dtor` для `To` |
| `add_chain<Root>` | `NodeId<Last>(label, root, Fs...)` | compile-time fusion: цепочка = один узел = один косвенный вызов | `static_assert(sizeof...(Fs) > 0)` |
| `add_edge_as<To>` | `NodeId<To>(label, E, NodeId<Froms>...)` | lossless-мост: вызывает `e(...)`, сохраняет `seam_check`/origins/drain | `static_assert(space == Host)` |
| `add_edge` | `auto(label, E, NodeId<Froms>...)` | вывод сигнатуры через `fn_traits` | для не-generic-лямбд |
| `mark_output` | `void(NodeId<T>)` | помечает выход | `invalid_argument` вне диапазона |

Кернел в `add<To>` всегда в безопасном порядке: `temp → destroy_prev → move`. Исключение в `f` не оставляет слот разрушенным.

#### `ExecutionPlan`

| Поле | Тип | Смысл |
|---|---|---|
| `nodes` | `vector<NodeExec>` | исполняемые узлы |
| `inputs` | `vector<InputRef>` | входы (слот или внешний корень) |
| `outputs` | `vector<OutputRef>` | выходы (с `copy` и `type`) |
| `slot_offsets` / `slot_sizes` | `vector<uint32_t>` | раскладка scratch |
| `slot_dtor` | `vector<DestroyFn>` | деструктор последнего обитателя слота |
| `root_ids` / `root_types` / `root_index_of` | — | отображение корней |
| `levels` | `vector<Level>` | узлы по глубинам (для будущего параллельного запуска) |
| `node_deps` | `vector<vector<uint32_t>>` | индексы предшественников (для асинхронного бэкенда) |
| `scratch_size` / `scratch_alignment` | `uint32_t` | размер рабочего буфера |
| `contexts` | `vector<shared_ptr<void>>` | удержание функторов живыми |

#### `detail::prepare(gb) -> Graph`

Достижимость от выходов, топосортировка, глубина, `consumer_count`, `root_index_of`. Бросает при пустом графе, отсутствии выходов, цикле, выходе вне диапазона.

#### `detail::compile(g) -> ExecutionPlan`

Level-aware аллокация. Раскладка офсетов по убыванию выравнивания. Сборка `node_deps` и `levels`.

#### `Executor`

Референсный бэкенд. Синхронный, детерминированный, `run()` без аллокаций.

| Метод | Сигнатура | Что делает | Бросает |
|---|---|---|---|
| `Executor` | `(ExecutionPlan)` | выделяет `scratch`, предрасчитывает указатели | — |
| `bind_root<T>` | `void(NodeId<T>, T*)` | типизированная привязка корня | `invalid_argument`, если не root или тип не совпал |
| `bind_output<T>` | `void(NodeId<T>, T*)` | типизированная привязка выхода | `invalid_argument`, если тип не совпал или узел не `mark_output` |
| `bind_root_erased` | `bool(uint32_t, void*, type_index)` | runtime-щит для Lua | — |
| `ready` | `bool() const noexcept` | все корни и выходы привязаны | — |
| `run` | `Status() noexcept` | плоский цикл исполнения | — |
| `~Executor` | `{ cleanup(); }` | страховка от незавершённого `run` | — |

**`Status { bool ok; size_t node; const char* what; }`** — результат `run()`. `ok=true` — успех; иначе `node` — индекс упавшего узла, `what` — его метка.

**`cleanup()`** разрушает ровно те слоты, что были построены в этом `run` (по `slot_live_`). Корректно и при ошибке.

---

### 4.4 `Interop/EnTTInterop.hpp`

**Роль:** модуль мира на базе EnTT. Реестр не в `HotArena` (он тяжёлый и move-only), а рядом с `arc::World`. Namespace `arc::ecs`.

#### `RegistryRef`

Тривиально-копируемый хендл-возможность (`entt::registry*`). Годится как `bake` root.

#### `EntityWorld`

Владеет `shared_ptr<entt::registry>` и ссылкой на `arc::World`.

| Метод | Возвращает |
|---|---|
| `world()` | `arc::World&` |
| `registry()` | `entt::registry&` |
| `ref()` | `RegistryRef` |
| `shared()` | `shared_ptr<entt::registry>` |
| `sync_point()` | делегирует в `arc::World` |

#### Немедленные операции (только в `sync_point`)

| Функция | Что делает |
|---|---|
| `spawn(EntityWorld&, Cs&&...)` | `create` + `emplace` каждого `C` |

#### Отложенные операции (по умолчанию)

| Функция | Что делает | Проверка |
|---|---|---|
| `spawn_deferred(EntityWorld&, Cs&&...)` | `create` сейчас, `emplace` после `flush` | `valid()` перед `emplace` |
| `despawn_deferred(EntityWorld&, entity)` | `destroy` после `flush` | `valid()` (ABA-безопасно) |
| `emplace_deferred<C>` / `remove_deferred<C>` | компонентная мутация | `valid()` + `all_of<C>` |

#### Итерация

`each<...Cs>(EntityWorld&, F)` — `for (auto t : view.each()) std::apply(f, t)`. **View не переживает структурную мутацию.**

#### Рекламация тяжёлых ресурсов

| Сущность | Назначение |
|---|---|
| `Reclaimer<T, Cap>` | подключается к `on_destroy<T>`; уводит ресурс в `Graveyard` вместо немедленного разрушения |
| `attach_reclaimer(registry&, Reclaimer&)` | `connect<&Reclaimer::on_destroy>` |

Требование к `T`: после `move` источник обязан быть «пустым» (деструктор — no-op).

#### Lua-граница

`to_u32(entity)`, `from_u32(uint32)`, `alive(EntityWorld&, uint32)`.

#### Происхождение

`Entity<O...> = derived_t<entt::entity, O...>`, `spawn_tagged(EntityWorld&, Cs&&...)`.

Специализации `space_of`: `entt::entity` и `RegistryRef` → `Host`. `owner_domain` — для будущего шва доменов.

---

## 5. Схемы данных и форматы

### Входные данные

- **Статический путь:** значения-`payload` (`int`, POD-структуры, дескрипторы), пропускаемые через `Edge`.
- **Динамический путь:** `GraphBuilder` + внешние данные через `bind_root` (`T*`).
- **Мир:** компоненты `Position`, `Velocity`, произвольные `struct` через `spawn`.

### Внутренние форматы

| Слой | Формат |
|---|---|
| Происхождение | `Derived<P, tuple<O...>>` / `Boxed`; тип несёт родословную, байтов — ноль |
| Граф | `ExecutionPlan` с `scratch`-буфером; промежуточные значения живут в `scratch` |
| Мир | `entt::registry` (SoA, плотные пулы компонентов) |
| Команды | `std::function<void()>` в `CmdBuffer` (или монотонная арена) |

### Выходные данные

- Заполненные `out`-буферы (`bind_output`).
- `Status{ok, node, what}` от `run()`.
- Бенчмарки: таблица `имя / нс на оп / итерации` через `bench::PrintAll()`.

### Пример потока данных

```
Вход:  A{1}                                   // payload
   ↓ e1: A → B  (edge, producer = тип лямбды)
   ↓ e2: B → C
   ↓ at<Barrier>: режет историю
   ↓ e3: C → D
Выход: Derived<D, tuple<Checkpoint<Barrier>>> // происхождение в типе, 0 байт
```

Для `bake`:

```
Вход:  NodeId<A> root, привязан к A{5}
   ↓ узел "to_b": A → B
   ↓ узел "to_c": B → C
Выход: C, скопированный в bind_output
```

---

## 6. Обработка ошибок и узкие места

### Как обрабатываются ошибки

| Механизм | Где | Что делает |
|---|---|---|
| Кернелы `bake` возвращают `bool` | `KernelFn` | `run()` на `false` делает `cleanup()` и возвращает `Status` с индексом узла и меткой |
| `copy_out` обёрнут в `try/catch` | `make_copy_out` | для нетривиальных типов; возвращает `false` |
| `add_erased`, `bind_root`, `bind_output` | `GraphBuilder` / `Executor` | бросают `std::invalid_argument` при несовпадении типов |
| `seam_check` | `arc_core.hpp` | ошибки **компиляции**, не рантайма |
| `try_commit` | `HotArena` | возвращает `false` для отменённых резервов |
| Генерации в `Handle` | `HotArena` | защита от ABA |

### Где может упасть

| Место | Риск |
|---|---|
| `Pooled::operator*` / `Persisted::operator*` | `assert(get())`; в Release с `NDEBUG` — обращение к `nullptr` |
| `arena<T>()` вне `sync_point` | гонка при конкурентном доступе |
| Деструктор `T` в грэйвьярде, трогающий арены | гонка при фоновом `drain` |
| Move-only выход в `bake` | ошибка компиляции (`copy_out` требует `copy_assignable`) — есть тест `moveonly_bake_output` |

### Неочевидные особенности (Quirks / Gotchas)

| Особенность | Деталь |
|---|---|
| `bake()` дорогой | ~30 мкс для 256 узлов: аллокации, `make_shared`. Собирать один раз на загрузке |
| `arena<T>()` | hash + `typeid` (~10 нс); не вызывать в цикле по объектам |
| `CmdBuffer` в Release | `std::function` использует SSO и не аллоцирует для маленьких замыканий (~3.8 нс/команда) |
| Бенчмарки | только в **Release**. Debug-цифры завышены в 10–100× |
| `executor run` | ~3 нс/узел; оркестрация — не узкое место (0.002% кадра при 100 узлах) |
| `add_chain` vs `bake_fusion` | `add_chain` — compile-time, ноль накладных; `bake_fusion.hpp` — легаси под старый `bake` |

---

## 7. Производительность

| Метрика | Цена | Комментарий |
|---|---|---|
| `edge pipe` | ~0.5 нс | композиция бесплатна, всё инлайнится |
| `executor run` | ~3 нс/узел | косвенный вызов доминирует |
| `hotarena create+unref` | ~5.35 нс | быстрый RAII |
| `cmd push+flush` | ~3.8 нс | SSO, аллокаций нет |
| `world arena lookup` | ~10.8 нс | не зови в цикле по объектам |
| `bake build` | ~30 мкс (N=256) | разовая операция на загрузке |
| `entt spawn+destroy` | ~33.7 нс | быстро |
| `entt view each` | ~2.27 нс/сущность | плотная итерация |

**Итог:** оркестрация — не узкое место. При 100 узлах кадра это ~0.3 мкс = **0.002%** бюджета 60 fps. Реальный выигрыш будет в перекрытии подсистем, когда появится асинхронный бэкенд.

---

## 8. Дорожная карта

| Приоритет | Задача | Статус |
|---|---|---|
| 1 | Зафиксировать базис: убрать мёртвые проверки, добавить compile-fail тесты, прогнать **Debug + ASan/UBSan** | частично сделано |
| 2 | `owner_domain`-шов: `seam_check` читает домен, `RegistryRef` против рендера | не начато |
| 3 | **Реальные адаптеры**: заглушка физики → FMOD → PhysX → рендер | не начато |
| 4 | **Асинхронный бэкенд** (`stdexec`): compile `ExecutionPlan` в граф сендеров, `transfer` по доменам, владение данными в operation state | не начато |
| 5 | Паттерн состояния/обратной связи для симуляции | не начато |
| 6 | `EnTT` — только если Lua понадобится настоящий мир сущностей | подключён как модуль мира |

---


# Update ArcEgine 0.1.1

### 11.12.2026

**Версия:** 0.1.1 · **Стандарт:** C++20 (собирается как C++23) · **Тип:** header-only
**Проверено:** GCC 16.2.1, Debug + ASan/UBSan/LSan и Release, 7/7 тестов
**Полный API:** [DOCS.md](DOCS.md)

---

## 1. Что это

Слой **декларации и оркестрации** игрового движка. Не считает физику, не рендерит,
не микширует звук. Описывает, как подсистемы зависят друг от друга, и исполняет
это описание. Тяжёлая работа — во внешних библиотеках (PhysX, FMOD, рендер),
асинхронность — в `stdexec` (планируется). Сверху — Lua, конфигурирующая граф.

```
декларация рёбер (Edge + |)  или  динамический граф (bake)
        ↓  компиляция в план исполнения
        ↓  привязка корней и выходов
синхронный детерминированный прогон → заполнение выходных буферов
```

**Главный тезис:** происхождение данных и границы исполнения известны на этапе
компиляции. Никаких «структур, которые непонятно откуда взялись».

---

## 2. Быстрый старт

```bash
# Debug + санитайзеры (разработка)
cmake -S . -B build-dbg -DCMAKE_BUILD_TYPE=Debug \
      -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DARC_SANITIZE=ON
cmake --build build-dbg -j
ctest --test-dir build-dbg --output-on-failure

# Release (замеры, NDEBUG)
cmake -S . -B build-rel -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build build-rel -j
ctest --test-dir build-rel --output-on-failure

# бенчмарки EnTT
./build-rel/arc_bench
```

Для clangd в корне нужен симлинк на compile DB:

```bash
ln -sf build-dbg/compile_commands.json .
```

В CLion: **Settings → Build → CMake → Build directory = `build-dbg`**, иначе
редактор использует свой профиль и не видит флаги.

### Минимальный пример

```cpp
#include "Core/arc_core.hpp"

struct A { int v; }; struct B { int v; }; struct C { int v; };

auto e1 = arc::edge([](const A& a) { return B{a.v + 1}; });
auto e2 = arc::edge([](const B& b) { return C{b.v * 2}; });

auto r = A{1} | e1 | e2;          // Derived<C, origins...>, ноль байт сверху
static_assert(arc::payload_t<decltype(r)>{} == ...);  // тип несёт родословную
// r.v == 4
```

```cpp
#include "Core/bake.hpp"

bake::GraphBuilder gb;
auto r = gb.add_root<A>("in");
auto b = gb.add<B>("to_b", [](const A& a){ return B{a.v + 1}; }, r);
auto c = gb.add<C>("to_c", [](const B& x){ return C{x.v * 2}; }, b);
gb.mark_output(c);

bake::Executor ex(bake::bake(gb));
A in{1}; C out{};
ex.bind_root(r, &in);
ex.bind_output(c, &out);
if (auto s = ex.run()) { /* out.v == 4 */ }
```

---

## 3. Что проверено

| Таргет | Содержание |
|---|---|
| `test_core` | 153 проверки: арены, грэйвьярд, команды, происхождение, Edge, bake |
| `test_entt` | EnTT-интеграция, отложенные мутации, рекламация, Lua-граница |
| `cf_seam_host_reads_device` | host-ребро не читает device |
| `cf_seam_device_reads_host` | device-ребро не читает host |
| `cf_seam_derived_device` | пространство не теряется сквозь `Derived` |
| `cf_bind_root_wrong_type` | `bind_root` не принимает чужой тип |
| `cf_moveonly_bake_output` | move-only нельзя положить **выходом** |

`cf_*` — тесты, обязанные **не скомпилироваться**. Проверяется не факт падения
сборки, а **причина**: `tests/compile_fail/expect.cmake` требует совпадения
диагностики с ожидаемым маркером и отдельно отбраковывает падение на
ненайденном `#include`. Без этого compile-fail тесты зеленели бы молча,
ничего не проверяя.

Оба конфига — Debug+ASan/UBSan/LSan и Release (`NDEBUG`, `-O3`) — 7/7.

---

## 4. Карта проекта

```
/
├── CMakeLists.txt
├── main.cpp                     # бенчмарки EnTT (arc_bench)
├── README.md / DOCS.md
│
├── Core/                        # ЯДРО (зависимости только вниз)
│   ├── arc.hpp                  # арены, грэйвьярд, команды, мир
│   ├── arc_core.hpp             # происхождение, политики, Edge, обёртки мира
│   └── bake.hpp                 # runtime-граф: билдер, план, исполнитель
│
├── Interop/
│   └── EnTTInterop.hpp          # модуль мира поверх entt::registry
│
├── bench/
│   ├── bench.hpp                # микро-каркас
│   ├── bench.cpp                # бенчмарки arc + bake (не подключён к сборке)
│   └── bench_entt.cpp           # дублирует main.cpp
│
├── tests/
│   ├── check.hpp                # CHECK / RUN / TEST_SUMMARY (variadic)
│   ├── test_core.cpp
│   ├── test_entt.cpp
│   └── compile_fail/
│       ├── expect.cmake         # проверка ПРИЧИНЫ падения
│       ├── seam_host_reads_device.cpp
│       ├── seam_device_reads_host.cpp
│       ├── seam_derived_device.cpp
│       ├── bind_root_wrong_type.cpp
│       └── moveonly_bake_output.cpp
│
└── [легаси, не собирается и не тестируется]
    ├── GrahpCore.hpp            # старая модель происхождения
    ├── bake_fusion.hpp          # fusion под старый bake
    └── tests/ArchGraphTest.cpp  # архив, целиком закомментирован
```

Направление зависимостей:

```
arc  ←  arc_core  ←  bake  ←  EnTTInterop
 │        │           │          └─ entt::registry (внешняя)
 │        │           └─ ExecutionPlan / Executor
 │        └─ Edge / Policy / seam_check / persist
 └─ HotArena / Graveyard / CmdBuffer / World
```

Ядро не знает про рендер, физику, звук и EnTT.

---

## 5. Два пути описания вычислений

| | Путь A: `Edge + \|` | Путь B: `bake` |
|---|---|---|
| Топология | известна при компиляции | динамическая, data-driven |
| Происхождение | в типе результата | в типе узла + `policy` |
| Общие подвыражения | нет (дерево) | да (DAG) |
| Цена | всё инлайнится | один косвенный вызов на узел |
| Когда | геймплейная композиция | загрузчик сцены, Lua |

Мост между ними — `add_edge` / `add_edge_as`: вызывает **само ребро**, а не его
функтор, поэтому `seam_check`, происхождение и `drain_lazy` сохраняются.

---

## 6. Ключевые контракты

Нарушение любого из них — UB или сломанная гарантия. Полная сводка — в
[DOCS.md §7](DOCS.md).

1. **Структурная мутация арен** (`commit` / `unref`) — только в `sync_point`.
2. **Указатели стабильны внутри фазы.** `grow()` и swap-remove в `unref` их
   инвалидируют; это и есть граница фазы.
3. `HotArena<T>` требует `nothrow_move_constructible && nothrow_destructible`.
4. `Graveyard<T, Cap>`: `Cap` — степень двойки ≥ 2; деструктор `T` не трогает
   состояние движка.
5. `CmdBuffer`: команды, добавленные **во время** `flush()`, исполняются на
   **следующем** `flush()`. Вложенный `flush()` — no-op.
6. `bake`: `To` требует nothrow-move и nothrow-dtor. `copy_assignable` требуется
   **только у выходов** — move-only промежуточные узлы легальны.
7. `Executor::scratch` живёт только внутри `run()`. Асинхронная работа не должна
   на него ссылаться.
8. `seam_check`: Host ↔ Device запрещён статически. `Upload` — легальная граница.
9. `take()` и `persist()` **потребляют** значение. `persist()` требует rvalue.
10. `~EntityWorld` сливает **всю** очередь `arc::World`, включая чужие команды.
11. `Graveyard` и `Reclaimer` объявлять **после** `EntityWorld` (умирают раньше).
12. `World` однопоточный. В Debug проверяется владеющий поток.
13. Порядок разрушения арен детерминирован — порядок создания типов.

---

## 7. Обработка ошибок

Три зоны с разной политикой:

| Зона | Механизм | Частота |
|---|---|---|
| Конфигурация: `bake`, `add_erased`, `bind_*` | `std::invalid_argument` | раз на загрузку |
| Исполнение: кернелы, `copy_out` | `bool` → `Status{ok, node, what, id}` | каждый кадр |
| Границы: `seam_check`, типы узлов | `static_assert` | компиляция |

**Исключение обязано быть поймано на границе Lua / C-библиотек.** Раскрутка
стека через фреймы Lua (собрана как C) — UB. Обёртка `lua_CFunction` ловит всё
и возвращает код ошибки.

Исключение в команде `CmdBuffer` не приводит к двойному разрушению: очередь
остаётся целой начиная с упавшей команды, `flushing_` сбрасывается.

---

## 8. Производительность

> ⚠️ **Таблица ниже измерена на 0.1.0, до фиксов.** Две строки заведомо
> невалидны: `CmdBuffer` больше не использует `std::function`, а `World` сменил
> контейнер арен. Перемер обязателен.

| Метрика | 0.1.0 (устарело) | 0.1.1 | Комментарий |
|---|---|---|---|
| edge pipe | ~0.5 нс | не измерено | композиция инлайнится |
| executor run | ~3 нс/узел | не измерено | +1 store на узел (`slot_cur_`); cleanup пропускается целиком для тривиальных графов |
| hotarena create+unref | ~5.35 нс | не измерено | `retire` больше не дренирует кольцо |
| cmd push+flush | ~3.8 нс (SSO) | **невалидно** | `std::function` убран; монотонная арена + `obj_off` |
| world arena lookup | ~10.8 нс | **невалидно** | `vector` + индексная карта вместо `unordered_map` значений |
| bake build (N=256) | ~30 мкс | не измерено | добавилась валидация erased-узлов |
| entt spawn+destroy | ~33.7 нс | не измерено | путь не менялся |
| entt view each | ~2.27 нс/сущность | не измерено | путь не менялся |

Перемер:

```bash
# арены/команды/bake — таргет нужно добавить
echo 'add_executable(arc_bench_core bench/bench.cpp)
target_link_libraries(arc_bench_core PRIVATE arc)' >> CMakeLists.txt
cmake --build build-rel -j --target arc_bench_core && ./build-rel/arc_bench_core
```

**Методология.** Внутри измеряемого региона должно быть ровно то, что написано
в подписи. Если цикл включает зачистку или перезаполнение батча — либо выноси
их наружу, либо называй честно (`spawn+sync+destroy`). Уничтожение сущностей
внутри `view.each()` — рискованно; собирай id и удаляй отдельным проходом.

Вывод, который от фиксов не зависит: оркестрация — не узкое место. При 100 узлах
это доли микросекунды на кадр. Реальный выигрыш — в перекрытии подсистем, когда
появится асинхронный бэкенд.

---

## 9. Известные ограничения

| Ограничение | Деталь |
|---|---|
| `Pooled::operator*` в Release | `assert` снят `NDEBUG` → разыменование `nullptr` при невалидном хендле |
| `arena<T>()` в горячем цикле | хеш + `typeid`; кэшируй ссылку на арену |
| Generic-лямбды и `add_edge` | `fn_traits` не выводит сигнатуру; используй `add_edge_as<To>` |
| `PhaseToken` | эпоха ведётся, но нигде не проверяется — пока декоративна |
| `Policy.phase/domain/tile` | метаданные; `seam_check` читает только `space` |
| `bake_fusion.hpp` | легаси, не собирается, не тестируется |
| `main.cpp` ↔ `bench/bench_entt.cpp` | дублируют друг друга, оба с `main()` |

---

## 10. Дорожная карта

| # | Задача | Статус |
|---|---|---|
| 1 | Зафиксировать базис: регресс-тесты, честные compile-fail тесты, Debug+ASan и Release | **сделано** (`baseline-v0.1.1`) |
| 2 | Перемер производительности, обновить §8 | не начато |
| 3 | Решение по `noexcept`-кернелам (плоский кернел без `try/catch` для nothrow-функторов) | не начато |
| 4 | `owner_domain`-шов: `seam_check` читает домен | не начато |
| 5 | Реальные адаптеры: физика → FMOD → PhysX → рендер | не начато |
| 6 | Асинхронный бэкенд (`stdexec`): план → граф сендеров, владение в operation state | не начато |
| 7 | Паттерн состояния/обратной связи для симуляции | не начато |
| 8 | Карантин легаси (`GrahpCore.hpp`, `bake_fusion.hpp`, `ArchGraphTest.cpp`) | не начато |

---

## 11. Changelog 0.1.1

Исправлены нарушения UB и заявленных гарантий. Каждый пункт закрыт регресс-тестом.

| Исправление | Тест |
|---|---|
| `Executor::cleanup()` вызывал деструктор **последнего** обитателя слота → при падении кернела в слоте ещё жив предыдущий объект. Введён `slot_cur_` — деструктор того, что реально лежит | `bake_mixed_type_failure` |
| `CmdBuffer::destroy_range` использовал член `buf_` вместо параметра → разрушение чужих объектов | `cmdbuf_exception_safety` |
| Payload команды не выравнивался под `alignof(F)` (`sizeof(Header)=24` не кратно 16/64). Добавлен `Header::obj_off` | `cmdbuf_overaligned` |
| `flush()` не был exception/reentrancy-safe: залипал `flushing_`, двойное разрушение. RAII-guard + префикс `done_`, вложенный flush — no-op | `cmdbuf_exception_safety`, `cmdbuf_nested_flush` |
| `make_copy_out<To>` инстанцировался в `add<To>` → move-only нельзя было ставить даже промежуточным узлом. Перенесён в `mark_output` | `bake_moveonly_intermediate`, `cf_moveonly_bake_output` |
| `space_of` сбрасывал пространство в `Host` для `Derived`/`Boxed`/`Pooled`/`Persisted` → `seam_check` обходился через любое ребро | `cf_seam_derived_device` |
| `HotArena::unref` → `retire` → `drain(64)` вызывал чужой деструктор посреди swap-remove. Дренирование убрано из `retire` | `arena_tiny_graveyard` |
| `HotArena::clear()` обнулял генерации → ABA: старые хендлы снова становились валидными | `arena_clear_keeps_generations` |
| Маркер `OriginOverflow` вытеснялся через `Max` шагов → факт обрезки истории терялся. Сделан липким | `origins_marker_sticky` |
| `Reclaimer` не отключался от сигнала EnTT → реестр переживал рекламатор и стрелял по висячему указателю | `reclaimer_detaches_on_death` |
| `bind_root`/`bind_output` принимали `nullptr`, `ready()` возвращал `true` | `bake_type_shield` |
| `add_erased` не валидировал `kernel`/`size`/`align` → Lua могла уронить `run()` | `bake_erased_validation` |
| Порядок обхода арен был недетерминирован (`unordered_map`) → `vector` + индексная карта | — |
| Ленивые аллокации: грэйвьярд (было 64 КБ на арену) и буферы команд (было 128 КБ на `World`) | — |
| Раскладка scratch считалась в `uint32_t` → тихое переполнение. Переведена в `size_t` с проверкой | — |
| `Status` получил `id` — исходный id узла, а не индекс в плане | `bake_exception_safety` |
| Тесты разморожены, разнесены на два таргета, подключены к CTest; compile-fail проверяют причину падения | вся сюита |

*Конец документа.*