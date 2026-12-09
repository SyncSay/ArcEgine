#ifndef ARC_HPP
#define ARC_HPP
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <type_traits>
#include <typeindex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace arc {
    inline constexpr uint32_t kInvalid = std::numeric_limits<uint32_t>::max();

    // ═══ Graveyard: SPSC-очередь отложенной деструкции ═══
    // Контракт: drain() вызывается на ВЛАДЕЮЩЕМ потоке. Фоновый drain допустим
    // только для T, чей деструктор не трогает состояние движка.
    template <class T, size_t Cap>
    class Graveyard {
        static_assert((Cap & (Cap - 1)) == 0 && Cap >= 2, "Cap: степень двойки");
        static_assert(std::is_nothrow_move_constructible_v<T>, "T: nothrow-move");
        struct Cell { std::atomic<size_t> seq; alignas(T) std::byte storage[sizeof(T)]; };
    public:
        Graveyard() : buf_(new Cell[Cap]) {
            for (size_t i = 0; i < Cap; ++i) buf_[i].seq.store(i, std::memory_order_relaxed);
        }
        Graveyard(const Graveyard&) = delete;
        Graveyard& operator=(const Graveyard&) = delete;
        ~Graveyard() { while (pop_destroy()) {} }

        bool push(T&& v) noexcept {
            const size_t t = tail_.load(std::memory_order_relaxed);
            Cell* c = &buf_[t & (Cap - 1)];
            if (c->seq.load(std::memory_order_acquire) != t) return false;
            ::new (static_cast<void*>(c->storage)) T(std::move(v));
            c->seq.store(t + 1, std::memory_order_release);
            tail_.store(t + 1, std::memory_order_relaxed);
            return true;
        }
        bool pop_destroy() noexcept {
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
        std::unique_ptr<Cell[]> buf_;
        alignas(64) std::atomic<size_t> head_{0};
        alignas(64) std::atomic<size_t> tail_{0};
    };

    // ═══ HotArena: dense + generational refs ═══
    // Контракт: commit/unref — ТОЛЬКО в sync point. Внутри фазы указатели стабильны.
    // grow() и swap-remove в unref() инвалидируют указатели — это и есть sync point.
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
                slot = static_cast<uint32_t>(slots_.size());
                slots_.emplace_back(Slot{});
                // гарантируем, что push_back в unref() не аллоцирует
                if (free_slots_.capacity() < slots_.size())
                    free_slots_.reserve(slots_.size() * 2 + 8);
            }
            slots_[slot].refs  = 1;
            slots_[slot].dense = kInvalid;
            return Handle{slot, slots_[slot].gen};
        }

        // Двухфазное создание. try_commit возвращает false, если резерв отменён
        // (владельцы дропнули хендл до flush) — слот уже мог уйти в переиспользование.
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

        bool unref(Handle h) noexcept {
            if (!valid(h)) return false;
            Slot& s = slots_[h.slot];
            if (--s.refs != 0) return true;
            if (s.dense != kInvalid) {
                const uint32_t d = s.dense, last = size_ - 1;
                retire(d);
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
            s.dense = kInvalid; s.refs = 0; ++s.gen;
            free_slots_.push_back(h.slot);   // capacity зарезервирована в reserve_slot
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
        [[nodiscard]] bool has_pending() const noexcept {
            return size_ > 0 || graveyard_.size_approx() > 0;
        }
        [[nodiscard]] uint32_t capacity() const noexcept { return cap_; }
        [[nodiscard]] uint64_t inline_destroyed() const noexcept { return inline_destroyed_; }

        void clear() noexcept {
            for (uint32_t i = 0; i < size_; ++i) data_[i].~T();
            while (graveyard_.pop_destroy()) {}
            if (data_) alloc_.deallocate(data_, cap_);
            data_ = nullptr; cap_ = size_ = 0;
            slots_.clear(); slot_of_dense_.clear(); free_slots_.clear();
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
        // Кольцо полно -> бюджетный drain -> повтор -> крайний случай inline.
        // Inline безопасен, потому что drain по контракту на владеющем потоке.
        void retire(uint32_t d) noexcept {
            if constexpr (std::is_trivially_destructible_v<T>) { data_[d].~T(); return; }
            else {
                if (graveyard_.push(std::move(data_[d]))) { data_[d].~T(); return; }
                drain(64);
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

    // ═══ CmdBuffer: единственная точка структурной мутации ═══
    // Команды, добавленные ВО ВРЕМЯ flush, исполняются на СЛЕДУЮЩЕМ flush.
    // Это убирает UB от реаллокации и делает каскады предсказуемыми.
    // ═══ CmdBuffer: безаллокационная очередь команд на монотонной арене ═══
// Быстрый путь: команды размещаются в арене без кучевых аллокаций.
// Каскады: команды, добавленные во время flush(), исполняются на следующем.
// Это сохраняет семантику старого буфера, но убирает аллокацию на команду.
//
// Убрано: <functional>, std::function, MoveCmd. Арена хранит замыкания
// напрямую и сама поддерживает move-only типы.
// ═══ CmdBuffer: безаллокационная очередь команд на монотонной арене ═══
class CmdBuffer {
public:
    explicit CmdBuffer(size_t initial_capacity = 64 * 1024) {
        buf_.resize(initial_capacity);
        overflow_buf_.resize(initial_capacity);
    }
    ~CmdBuffer() {
        destroy_range(buf_, cursor_);
        destroy_range(overflow_buf_, overflow_cursor_);
    }
    CmdBuffer(const CmdBuffer&)            = delete;
    CmdBuffer& operator=(const CmdBuffer&) = delete;
    CmdBuffer(CmdBuffer&&)                 = delete;
    CmdBuffer& operator=(CmdBuffer&&)      = delete;

    template <class F>
    void push(F f) {
        if (flushing_) push_into(overflow_buf_, overflow_cursor_, std::move(f));
        else           push_into(buf_,        cursor_,           std::move(f));
    }

    void flush() {
        flushing_ = true;
        size_t pos = 0;
        while (pos < cursor_) {
            const auto* h    = reinterpret_cast<Header*>(buf_.data() + pos);
            void* data = buf_.data() + pos + sizeof(Header);
            h->invoke(data);
            h->destroy(data);
            pos += h->total_size;
            --pending_;
        }
        cursor_ = 0;
        buf_.swap(overflow_buf_);
        std::swap(cursor_, overflow_cursor_);
        flushing_ = false;
    }

    [[nodiscard]] size_t pending() const noexcept { return pending_; }

private:
    struct Header {
        void (*invoke)(void*);
        void (*destroy)(void*);
        uint32_t total_size;
    };

    template <class F>
    struct Trampoline {
        static void invoke (void* p) { (*static_cast<F*>(p))(); }
        static void destroy(void* p) { static_cast<F*>(p)->~F(); }
    };

    template <class F>
    void push_into(std::vector<std::byte>& buf, size_t& cursor, F f) {
        constexpr size_t kAlign = std::max(alignof(Header), alignof(F));
        const size_t aligned = (cursor + kAlign - 1) & ~(kAlign - 1);
        size_t total = sizeof(Header) + sizeof(F);
        total = (total + kAlign - 1) & ~(kAlign - 1);

        if (aligned + total > buf.size())
            buf.resize(std::max(buf.size() * 2, aligned + total));

        auto* h = reinterpret_cast<Header*>(buf.data() + aligned);
        h->invoke     = &Trampoline<F>::invoke;
        h->destroy    = &Trampoline<F>::destroy;
        h->total_size = static_cast<uint32_t>(total);
        ::new (buf.data() + aligned + sizeof(Header)) F(std::move(f));

        cursor = aligned + total;
        ++pending_;
    }

    void destroy_range(std::vector<std::byte>& buf, size_t cursor) noexcept {
        size_t pos = 0;
        while (pos < cursor) {
            auto* h    = reinterpret_cast<Header*>(buf.data() + pos);
            void* data = buf_.data() + pos + sizeof(Header);
            h->destroy(data);
            pos += h->total_size;
        }
    }

    std::vector<std::byte> buf_, overflow_buf_;
    size_t cursor_ = 0, overflow_cursor_ = 0;
    size_t pending_ = 0;
    bool   flushing_ = false;
};

class PhaseToken {
    uint64_t epoch_ = 0;
public:
    [[nodiscard]] uint64_t epoch() const noexcept { return epoch_; }
    void advance() noexcept { ++epoch_; }
};

class World {
public:
    CmdBuffer  cmd;
    PhaseToken phase;

    template <class T> HotArena<T>& arena() {
        const auto key = std::type_index(typeid(T));
        auto it = arenas_.find(key);
        if (it == arenas_.end()) {
            auto h = std::make_unique<Holder<T>>();
            auto* raw = h.get();
            arenas_.emplace(key, std::move(h));
            return raw->a;
        }
        return static_cast<Holder<T>*>(it->second.get())->a;
    }

    void drain_all(uint32_t budget = kInvalid) {
        for (auto& kv : arenas_) kv.second->drain(budget);
    }

    void sync_point(const uint32_t budget = kInvalid) {
        cmd.flush();
        drain_all(budget);
        phase.advance();
    }

    ~World() {
        while (cmd.pending() != 0) cmd.flush();
        bool dirty = true;
        while (dirty) {
            dirty = false;
            for (auto& kv : arenas_) {
                if (kv.second->has_pending()) {
                    kv.second->clear_all();
                    dirty = true;
                }
            }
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

    std::unordered_map<std::type_index, std::unique_ptr<Base>> arenas_;
    };
} // namespace arc
#endif

/*

class World {
public:
    CmdBuffer  cmd;
    PhaseToken phase;

    template <class T> HotArena<T>& arena() {
        const auto key = std::type_index(typeid(T));
        auto it = arenas_.find(key);
        if (it == arenas_.end()) {
            auto h = std::make_unique<Holder<T>>();
            auto* raw = h.get();
            arenas_.emplace(key, std::move(h));
            return raw->a;
        }
        return static_cast<Holder<T>*>(it->second.get())->a;
    }
    ~World() {
        while (cmd.pending() != 0) cmd.flush();
        drain_all();
    }
    void drain_all(uint32_t budget = kInvalid) {
        for (auto& kv : arenas_) kv.second->drain(budget);
    }
    void sync_point(uint32_t budget = kInvalid) {
        cmd.flush();
        drain_all(budget);
        phase.advance();
    }
private:
    struct Base { virtual ~Base() = default; virtual void drain(uint32_t) = 0; };
    template <class T> struct Holder : Base {
        HotArena<T> a;
        void drain(uint32_t b) override { a.drain(b); }
    };
    std::unordered_map<std::type_index, std::unique_ptr<Base>> arenas_;
};

 */