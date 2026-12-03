#ifndef ARC_HPP
#define ARC_HPP
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

namespace arc {
inline constexpr uint32_t kInvalid = std::numeric_limits<uint32_t>::max();

// ═══ Graveyard: SPSC. ВНИМАНИЕ: деструктор T не должен трогать состояние
// движка (арены), иначе фоновый drain устроит гонку. Для таких T — drain на
// владеющем потоке (см. HotArena::drain).
template <class T, size_t Cap>
class Graveyard {
    static_assert((Cap & (Cap - 1)) == 0 && Cap >= 2, "Cap must be power of 2");
    static_assert(std::is_nothrow_move_constructible_v<T>, "T must be nothrow-move");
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
        size_t t = tail_.load(std::memory_order_acquire);
        size_t h = head_.load(std::memory_order_acquire);
        return t > h ? t - h : 0;      // было: relaxed -> возможный underflow
    }
private:
    std::unique_ptr<Cell[]> buf_;
    alignas(64) std::atomic<size_t> head_{0};
    alignas(64) std::atomic<size_t> tail_{0};
};

// ═══ HotArena: dense + generational refs.
// Контракт: структурная мутация (commit/unref) — ТОЛЬКО в sync point.
// Внутри фазы указатели стабильны.
template <class T, size_t GraveCap = 4096>
class HotArena {
    static_assert(std::is_nothrow_move_constructible_v<T> &&
                  std::is_nothrow_destructible_v<T>, "T: nothrow move+dtor");
public:
    struct Handle {
        uint32_t slot = kInvalid;
        uint64_t gen  = 0;
        explicit operator bool() const noexcept { return slot != kInvalid; }
        friend bool operator==(Handle a, Handle b) noexcept { return a.slot==b.slot && a.gen==b.gen; }
        friend bool operator!=(Handle a, Handle b) noexcept { return !(a==b); }
    };

    HotArena() = default;
    HotArena(const HotArena&) = delete;
    HotArena& operator=(const HotArena&) = delete;
    ~HotArena() { clear(); }

    void grow(uint32_t capacity) {
        if (capacity <= cap_) return;
        T* nd = alloc_.allocate(capacity);
        for (uint32_t i = 0; i < size_; ++i) {
            ::new (static_cast<void*>(nd + i)) T(std::move(data_[i]));
            data_[i].~T();
        }
        if (data_) alloc_.deallocate(data_, cap_);
        data_ = nd; cap_ = capacity;
        if (slot_of_dense_.size() < capacity) slot_of_dense_.resize(capacity, kInvalid);
    }

    // ── Двухфазное создание: слот сейчас, объект в sync point ──
    Handle reserve_slot() {
        uint32_t slot;
        if (!free_slots_.empty()) { slot = free_slots_.back(); free_slots_.pop_back(); }
        else { slot = static_cast<uint32_t>(slots_.size()); slots_.emplace_back(Slot{}); }
        slots_[slot].refs  = 1;
        slots_[slot].dense = kInvalid;         // ещё не построен
        return Handle{slot, slots_[slot].gen};
    }
    template <class... A>
    void commit(Handle h, A&&... a) {
        assert(valid(h) && slots_[h.slot].dense == kInvalid);
        if (size_ == cap_) grow(cap_ ? cap_ * 2 : 512);
        ::new (static_cast<void*>(data_ + size_)) T(std::forward<A>(a)...);
        slots_[h.slot].dense  = size_;
        slot_of_dense_[size_] = h.slot;
        ++size_;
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
            if constexpr (std::is_trivially_destructible_v<T>) data_[d].~T();
            else { graveyard_.push(std::move(data_[d])); data_[d].~T(); }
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
        free_slots_.push_back(h.slot);
        return true;
    }

    // Бюджетная деструкция на владеющем потоке. Потоков на тип больше нет.
    uint32_t drain(uint32_t budget = kInvalid) noexcept {
        uint32_t n = 0;
        while (n < budget && graveyard_.pop_destroy()) ++n;
        return n;
    }

    T*       get(Handle h)       noexcept { return live(h) ? data_ + slots_[h.slot].dense : nullptr; }
    const T* get(Handle h) const noexcept { return live(h) ? data_ + slots_[h.slot].dense : nullptr; }
    T& at_unchecked(Handle h) noexcept { assert(live(h)); return data_[slots_[h.slot].dense]; }
    T*       dense_data()       noexcept { return data_; }
    const T* dense_data() const noexcept { return data_; }
    [[nodiscard]] uint32_t size()     const noexcept { return size_; }
    [[nodiscard]] uint32_t capacity() const noexcept { return cap_; }
    [[nodiscard]] bool     empty()    const noexcept { return size_ == 0; }

    void clear() noexcept {
        for (uint32_t i = 0; i < size_; ++i) data_[i].~T();
        if (data_) alloc_.deallocate(data_, cap_);
        data_ = nullptr; cap_ = size_ = 0;
        slots_.clear(); slot_of_dense_.clear(); free_slots_.clear();
    }
private:
    struct Slot { uint32_t dense = kInvalid; uint32_t refs = 0; uint64_t gen = 0; uint32_t _pad = 0; };
    bool valid(Handle h) const noexcept {
        return h.slot < slots_.size() && slots_[h.slot].gen == h.gen && slots_[h.slot].refs > 0;
    }
    bool live(Handle h) const noexcept { return valid(h) && slots_[h.slot].dense != kInvalid; }

    std::allocator<T> alloc_;
    T* data_ = nullptr;
    uint32_t cap_ = 0, size_ = 0;
    std::vector<Slot>     slots_;
    std::vector<uint32_t> slot_of_dense_, free_slots_;
    Graveyard<T, GraveCap> graveyard_;
};

// ═══ CmdBuffer: единственная точка структурной мутации ═══
class CmdBuffer {
    std::vector<std::function<void()>> cmds_;
public:
    template <class F> void push(F f) { cmds_.emplace_back(std::move(f)); }
    void flush() { for (auto& c : cmds_) c(); cmds_.clear(); }
    [[nodiscard]] size_t pending() const noexcept { return cmds_.size(); }
};

// ═══ PhaseToken: окно стабильности указателей ═══
class PhaseToken {
    uint64_t epoch_ = 0;
public:
    uint64_t epoch() const noexcept { return epoch_; }
    void advance() noexcept { ++epoch_; }        // вызывается на sync point
};
} // namespace arc
#endif