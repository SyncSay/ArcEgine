#ifndef ARC_HPP
#define ARC_HPP

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <typeindex>
#include <unordered_map>
#include <utility>
#include <vector>
#ifndef NDEBUG
#include <thread>
#endif

namespace arc {

inline constexpr uint32_t kInvalid = std::numeric_limits<uint32_t>::max();

namespace detail {
inline constexpr size_t align_up(size_t v, size_t a) noexcept { return (v + a - 1) & ~(a - 1); }
}

// ═══ Graveyard: SPSC-кольцо отложенной деструкции ═══
// drain() — на ВЛАДЕЮЩЕМ потоке. Деструктор T не должен трогать состояние движка.
template <class T, size_t Cap>
class Graveyard {
    static_assert(Cap >= 2 && (Cap & (Cap - 1)) == 0, "Cap: степень двойки >= 2");
    static_assert(std::is_nothrow_move_constructible_v<T>, "T: nothrow-move");
    // [FIX] pop_destroy объявлен noexcept -> деструктор обязан быть noexcept
    static_assert(std::is_nothrow_destructible_v<T>, "T: nothrow-dtor");

    struct Cell { std::atomic<size_t> seq; alignas(T) std::byte storage[sizeof(T)]; };

public:
    Graveyard() = default;                       // [FIX] ленивая аллокация (было 64 КБ сразу)
    Graveyard(const Graveyard&) = delete;
    Graveyard& operator=(const Graveyard&) = delete;
    ~Graveyard() { while (pop_destroy()) {} }

    bool push(T&& v) noexcept {
        if (!buf_ && !alloc()) return false;     // нет памяти -> вызывающий разрушит inline
        const size_t t = tail_.load(std::memory_order_relaxed);
        Cell* c = &buf_[t & (Cap - 1)];
        if (c->seq.load(std::memory_order_acquire) != t) return false;
        ::new (static_cast<void*>(c->storage)) T(std::move(v));
        c->seq.store(t + 1, std::memory_order_release);
        tail_.store(t + 1, std::memory_order_relaxed);
        return true;
    }

    bool pop_destroy() noexcept {
        if (!buf_) return false;
        const size_t h = head_.load(std::memory_order_relaxed);
        Cell* c = &buf_[h & (Cap - 1)];
        if (c->seq.load(std::memory_order_acquire) != h + 1) return false;
        std::launder(reinterpret_cast<T*>(c->storage))->~T();
        c->seq.store(h + Cap, std::memory_order_release);
        head_.store(h + 1, std::memory_order_relaxed);
        return true;
    }

    [[nodiscard]] size_t size_approx() const noexcept {
        const size_t t = tail_.load(std::memory_order_acquire);
        const size_t h = head_.load(std::memory_order_acquire);
        return t > h ? t - h : 0;
    }

private:
    bool alloc() noexcept {
        try {
            auto p = std::make_unique<Cell[]>(Cap);
            for (size_t i = 0; i < Cap; ++i) p[i].seq.store(i, std::memory_order_relaxed);
            buf_ = std::move(p);
            return true;
        } catch (...) { return false; }
    }

    std::unique_ptr<Cell[]> buf_;
    alignas(64) std::atomic<size_t> head_{0};
    alignas(64) std::atomic<size_t> tail_{0};
};

// ═══ HotArena: dense + generational refs ═══
// commit/unref — ТОЛЬКО в sync point. grow()/swap-remove инвалидируют указатели.
template <class T, size_t GraveCap = 4096>
class HotArena {
    static_assert(std::is_nothrow_move_constructible_v<T> &&
                  std::is_nothrow_destructible_v<T>, "T: nothrow move+dtor");
public:
    struct Handle {
        uint32_t slot = kInvalid;
        uint32_t gen  = 0;
        explicit operator bool() const noexcept { return slot != kInvalid; }
        friend bool operator==(Handle a, Handle b) noexcept { return a.slot==b.slot && a.gen==b.gen; }
        friend bool operator!=(Handle a, Handle b) noexcept { return !(a==b); }
    };

    HotArena() = default;
    HotArena(const HotArena&) = delete;
    HotArena& operator=(const HotArena&) = delete;
    ~HotArena() { clear(); }

    Handle reserve_slot() {
        uint32_t slot;
        if (!free_slots_.empty()) { slot = free_slots_.back(); free_slots_.pop_back(); }
        else {
            slot = uint32_t(slots_.size());
            slots_.emplace_back(Slot{});
            // инвариант: capacity(free_slots_) >= slots_.size() -> push_back в unref не аллоцирует
            if (free_slots_.capacity() < slots_.size())
                free_slots_.reserve(slots_.size() * 2 + 8);
        }
        slots_[slot].refs  = 1;
        slots_[slot].dense = kInvalid;
        return Handle{slot, slots_[slot].gen};
    }

    template <class... A>
    bool try_commit(Handle h, A&&... a) {
        if (!valid(h) || slots_[h.slot].dense != kInvalid) return false;
        if (size_ == cap_) grow(cap_ ? cap_ * 2 : 512);
        ::new (static_cast<void*>(data_ + size_)) T(std::forward<A>(a)...);
        slots_[h.slot].dense  = size_;
        slot_of_dense_[size_] = h.slot;
        ++size_;
        return true;
    }

    template <class... A>
    void commit(Handle h, A&&... a) {
        const bool ok = try_commit(h, std::forward<A>(a)...);
        assert(ok && "commit: невалидный или уже построенный слот");
        (void)ok;
    }

    template <class... A>
    Handle create(A&&... a) { Handle h = reserve_slot(); commit(h, std::forward<A>(a)...); return h; }

    bool ref(Handle h) noexcept { if (!valid(h)) return false; ++slots_[h.slot].refs; return true; }

    // [FIX] без долгоживущих ссылок на Slot и без drain() внутри retire:
    // чужой деструктор больше не вызывается посреди swap-remove.
    bool unref(Handle h) noexcept {
        if (!valid(h)) return false;
        const uint32_t slot = h.slot;
        if (--slots_[slot].refs != 0) return true;

        if (slots_[slot].dense != kInvalid) {
            const uint32_t d = slots_[slot].dense;
            retire(d);
            const uint32_t last = size_ - 1;
            if (d != last) {
                const uint32_t moved = slot_of_dense_[last];
                ::new (static_cast<void*>(data_ + d)) T(std::move(data_[last]));
                data_[last].~T();
                slots_[moved].dense = d;
                slot_of_dense_[d]   = moved;
            }
            slot_of_dense_[last] = kInvalid;
            --size_;
        }
        slots_[slot].dense = kInvalid;
        slots_[slot].refs  = 0;
        ++slots_[slot].gen;
        free_slots_.push_back(slot);
        return true;
    }

    uint32_t drain(const uint32_t budget = kInvalid) noexcept {
        uint32_t n = 0;
        while (n < budget && graveyard_.pop_destroy()) ++n;
        return n;
    }

    T*       get(Handle h)       noexcept { return live(h) ? data_ + slots_[h.slot].dense : nullptr; }
    const T* get(Handle h) const noexcept { return live(h) ? data_ + slots_[h.slot].dense : nullptr; }
    T& at_unchecked(Handle h) noexcept { assert(live(h)); return data_[slots_[h.slot].dense]; }

    [[nodiscard]] bool live(Handle h) const noexcept { return valid(h) && slots_[h.slot].dense != kInvalid; }
    T*       dense_data()       noexcept { return data_; }
    const T* dense_data() const noexcept { return data_; }
    [[nodiscard]] uint32_t size()     const noexcept { return size_; }
    [[nodiscard]] uint32_t capacity() const noexcept { return cap_; }
    [[nodiscard]] uint64_t inline_destroyed() const noexcept { return inline_destroyed_; }
    [[nodiscard]] bool has_pending() const noexcept { return size_ > 0 || graveyard_.size_approx() > 0; }

    // [FIX] генерации НЕ сбрасываются: иначе хендлы, выданные до clear(), снова стали бы валидными.
    void clear() noexcept {
        for (uint32_t i = 0; i < size_; ++i) data_[i].~T();
        while (graveyard_.pop_destroy()) {}
        if (data_) alloc_.deallocate(data_, cap_);
        data_ = nullptr; cap_ = size_ = 0;
        slot_of_dense_.clear();

        for (auto& s : slots_) { s.dense = kInvalid; s.refs = 0; ++s.gen; }
        free_slots_.clear();
        try {
            free_slots_.reserve(slots_.size());
            for (uint32_t i = 0; i < uint32_t(slots_.size()); ++i) free_slots_.push_back(i);
        } catch (...) { free_slots_.clear(); }   // деградация: слоты не переиспользуются, но UB нет
    }

private:
    struct Slot { uint32_t dense = kInvalid; uint32_t refs = 0; uint32_t gen = 0; uint32_t _pad = 0; };

    bool valid(Handle h) const noexcept {
        return h.slot < slots_.size() && slots_[h.slot].gen == h.gen && slots_[h.slot].refs > 0;
    }

    void grow(uint32_t capacity) {
        if (capacity <= cap_) return;
        if (slot_of_dense_.size() < capacity) slot_of_dense_.resize(capacity, kInvalid);
        T* nd = alloc_.allocate(capacity);
        for (uint32_t i = 0; i < size_; ++i) {
            ::new (static_cast<void*>(nd + i)) T(std::move(data_[i]));
            data_[i].~T();
        }
        if (data_) alloc_.deallocate(data_, cap_);
        data_ = nd; cap_ = capacity;
    }

    // [FIX] никакого drain(64) внутри: кольцо полно -> сразу inline.
    void retire(uint32_t d) noexcept {
        if constexpr (std::is_trivially_destructible_v<T>) { data_[d].~T(); }
        else {
            if (graveyard_.push(std::move(data_[d]))) { data_[d].~T(); return; }
            ++inline_destroyed_;
            data_[d].~T();
        }
    }

    std::allocator<T> alloc_;
    T* data_ = nullptr;
    uint32_t cap_ = 0, size_ = 0;
    uint64_t inline_destroyed_ = 0;
    std::vector<Slot>     slots_;
    std::vector<uint32_t> slot_of_dense_, free_slots_;
    Graveyard<T, GraveCap> graveyard_;
};

// ═══ CmdBuffer: очередь команд на монотонной арене ═══
// Команды, добавленные ВО ВРЕМЯ flush, исполняются на СЛЕДУЮЩЕМ flush.
class CmdBuffer {
public:
    // [FIX] ленивая аллокация: было 2 x 64 КБ на каждый World сразу
    explicit CmdBuffer(size_t initial_capacity = 64 * 1024) noexcept
        : initial_(initial_capacity ? initial_capacity : 1024) {}

    ~CmdBuffer() {
        destroy_range(buf_, done_, cursor_);            // [FIX] только неразрушенный хвост
        destroy_range(overflow_buf_, 0, overflow_cursor_);
    }

    CmdBuffer(const CmdBuffer&)            = delete;
    CmdBuffer& operator=(const CmdBuffer&) = delete;
    CmdBuffer(CmdBuffer&&)                 = delete;
    CmdBuffer& operator=(CmdBuffer&&)      = delete;

    // [FIX] forwarding: было два лишних move замыкания на push
    template <class F>
    void push(F&& f) {
        if (flushing_) push_into(overflow_buf_, overflow_cursor_, std::forward<F>(f));
        else           push_into(buf_,        cursor_,           std::forward<F>(f));
    }

    void flush() {
        if (flushing_) return;                          // [FIX] вложенный flush — no-op, не swap посреди итерации
        flushing_ = true;
        struct Guard { bool& f; ~Guard() { f = false; } } guard{flushing_};   // [FIX] сброс при исключении

        while (done_ < cursor_) {
            auto* h    = header_at(buf_, done_);
            void* data = payload_at(buf_, done_, h);
            h->invoke(data);                            // может бросить
            h->destroy(data);
            done_ += h->total_size;                     // [FIX] префикс разрушенного
            --pending_;
        }
        cursor_ = 0; done_ = 0;
        buf_.swap(overflow_buf_);
        std::swap(cursor_, overflow_cursor_);
    }

    [[nodiscard]] size_t pending() const noexcept { return pending_; }

private:
    struct Header {
        void (*invoke)(void*);
        void (*destroy)(void*);
        uint32_t total_size;
        uint32_t obj_off;      // [FIX] смещение payload: sizeof(Header)=24 не кратно 16/64
    };

    template <class F>
    struct Trampoline {
        static void invoke (void* p) { (*static_cast<F*>(p))(); }
        static void destroy(void* p) { static_cast<F*>(p)->~F(); }
    };

    static Header* header_at(std::vector<std::byte>& b, size_t pos) noexcept {
        return reinterpret_cast<Header*>(b.data() + pos);
    }
    static void* payload_at(std::vector<std::byte>& b, size_t pos, const Header* h) noexcept {
        return b.data() + pos + h->obj_off;
    }

    template <class F>
    void push_into(std::vector<std::byte>& buf, size_t& cursor, F&& f) {
        using C = std::decay_t<F>;
        static_assert(std::is_nothrow_destructible_v<C>, "команда: nothrow-dtor");

        constexpr size_t kAlign = std::max(alignof(Header), alignof(C));
        const size_t hdr = detail::align_up(cursor, alignof(Header));
        const size_t obj = detail::align_up(hdr + sizeof(Header), alignof(C));   // [FIX]
        const size_t end = detail::align_up(obj + sizeof(C), kAlign);
        const size_t total = end - hdr;
        if (total > UINT32_MAX || (obj - hdr) > UINT32_MAX)
            throw std::length_error("CmdBuffer: команда слишком большая");

        if (end > buf.size())
            buf.resize(std::max(buf.size() * 2, std::max(end, initial_)));

        auto* h = reinterpret_cast<Header*>(buf.data() + hdr);
        h->invoke     = &Trampoline<C>::invoke;
        h->destroy    = &Trampoline<C>::destroy;
        h->total_size = uint32_t(total);
        h->obj_off    = uint32_t(obj - hdr);
        ::new (static_cast<void*>(buf.data() + obj)) C(std::forward<F>(f));
        cursor = end;
        ++pending_;
    }

    // [FIX] было buf_ (член) вместо buf (параметр) -> разрушение чужих объектов
    static void destroy_range(std::vector<std::byte>& buf, size_t from, size_t to) noexcept {
        size_t pos = from;
        while (pos < to) {
            auto* h = header_at(buf, pos);
            h->destroy(payload_at(buf, pos, h));
            pos += h->total_size;
        }
    }

    std::vector<std::byte> buf_, overflow_buf_;
    size_t cursor_ = 0, overflow_cursor_ = 0;
    size_t done_ = 0;                 // разрушенный префикс buf_
    size_t pending_ = 0;
    size_t initial_;
    bool   flushing_ = false;
};

class PhaseToken {
    uint64_t epoch_ = 0;
public:
    [[nodiscard]] uint64_t epoch() const noexcept { return epoch_; }
    void advance() noexcept { ++epoch_; }
};

// ═══ World ═══
class World {
public:
    CmdBuffer  cmd;
    PhaseToken phase;

    World() = default;
    World(const World&) = delete;
    World& operator=(const World&) = delete;

    template <class T> HotArena<T>& arena() {
        check_thread();
        const auto key = std::type_index(typeid(T));
        auto it = index_.find(key);
        if (it == index_.end()) {
            auto  h   = std::make_unique<Holder<T>>();
            auto* raw = static_cast<Holder<T>*>(h.get());
            index_.emplace(key, uint32_t(order_.size()));
            order_.push_back(std::move(h));
            return raw->a;
        }
        return static_cast<Holder<T>*>(order_[it->second].get())->a;
    }

    void drain_all(uint32_t budget = kInvalid) {
        check_thread();
        for (auto& p : order_) p->drain(budget);
    }

    void sync_point(const uint32_t budget = kInvalid) {
        check_thread();
        cmd.flush();
        drain_all(budget);
        phase.advance();
    }

    ~World() {
        while (cmd.pending() != 0) cmd.flush();
        bool dirty = true;
        while (dirty) {
            dirty = false;
            for (auto& p : order_)
                if (p->has_pending()) { p->clear_all(); dirty = true; }
        }
    }

private:
    struct Base {
        virtual ~Base() = default;
        virtual void drain(uint32_t) = 0;
        virtual void clear_all() = 0;
        virtual bool has_pending() const = 0;
    };
    template <class T> struct Holder : Base {
        HotArena<T> a;
        void drain(uint32_t b) override { a.drain(b); }
        void clear_all() override { a.clear(); }
        bool has_pending() const override { return a.has_pending(); }
    };

    void check_thread() noexcept {
#ifndef NDEBUG
        const auto self = std::this_thread::get_id();
        if (owner_ == std::thread::id{}) owner_ = self;
        assert(owner_ == self && "World: доступ не с владеющего потока");
#endif
    }

    // [FIX] vector вместо unordered_map: детерминированный порядок drain/teardown
    std::vector<std::unique_ptr<Base>>            order_;
    std::unordered_map<std::type_index, uint32_t> index_;
#ifndef NDEBUG
    std::thread::id owner_{};
#endif
};

} // namespace arc
#endif