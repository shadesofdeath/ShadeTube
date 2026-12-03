#pragma once
// gfx::ComPtr: the owning pointer of the graphics objects the gfx API hands out (gfx::Bitmap, gfx::TextLayout). On
// Windows these are Direct2D / DirectWrite COM objects and this is WRL's ComPtr; elsewhere they are gfx's own
// reference-counted objects (AddRef / Release) and this is a minimal ComPtr with the same members, so code that keeps
// them is written once.
#ifdef _WIN32
#include <wrl/client.h>

namespace st::gfx {
using Microsoft::WRL::ComPtr;
}
#else
#include <atomic>
#include <cstddef>
#include <memory>
#include <utility>

namespace st::gfx {

template <class T>
class ComPtr {
public:
    ComPtr() = default;
    ComPtr(std::nullptr_t) {}
    ComPtr(T* p) : p_(p) {
        if (p_) p_->AddRef();
    }
    ComPtr(const ComPtr& o) : ComPtr(o.p_) {}
    ComPtr(ComPtr&& o) noexcept : p_(std::exchange(o.p_, nullptr)) {}
    template <class U>
    ComPtr(const ComPtr<U>& o) : ComPtr(o.Get()) {}
    ~ComPtr() { Reset(); }
    ComPtr& operator=(const ComPtr& o) {
        if (o.p_ != p_) ComPtr(o).Swap(*this);
        return *this;
    }
    ComPtr& operator=(ComPtr&& o) noexcept {
        if (this != std::addressof(o)) {
            Reset();
            p_ = std::exchange(o.p_, nullptr);
        }
        return *this;
    }
    ComPtr& operator=(T* p) {
        if (p != p_) ComPtr(p).Swap(*this);
        return *this;
    }
    ComPtr& operator=(std::nullptr_t) {
        Reset();
        return *this;
    }

    T* Get() const { return p_; }
    T* operator->() const { return p_; }
    T& operator*() const { return *p_; }
    explicit operator bool() const { return p_ != nullptr; }
    T** GetAddressOf() { return &p_; }
    T** ReleaseAndGetAddressOf() {
        Reset();
        return &p_;
    }
    T** operator&() { return ReleaseAndGetAddressOf(); }
    void Reset() {
        if (T* p = std::exchange(p_, nullptr)) p->Release();
    }
    // Takes over a reference the caller owns (a freshly created object starts with one).
    void Attach(T* p) {
        Reset();
        p_ = p;
    }
    T* Detach() { return std::exchange(p_, nullptr); }
    void Swap(ComPtr& o) noexcept { std::swap(p_, o.p_); }
    bool operator==(const ComPtr& o) const { return p_ == o.p_; }
    bool operator==(std::nullptr_t) const { return p_ == nullptr; }

private:
    T* p_ = nullptr;
};

// A freshly created object (reference count 1) adopted without another AddRef.
template <class T>
ComPtr<T> adopt(T* p) {
    ComPtr<T> r;
    r.Attach(p);
    return r;
}

// Base of gfx's own reference-counted objects (an atomic count: a worker may hold a decoded bitmap for a moment).
class RefCounted {
public:
    RefCounted() = default;
    RefCounted(const RefCounted&) = delete;
    RefCounted& operator=(const RefCounted&) = delete;
    unsigned long AddRef() { return refs_.fetch_add(1, std::memory_order_relaxed) + 1; }
    unsigned long Release() {
        const unsigned long n = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (n == 0) delete this;
        return n;
    }
    // 1: only the caller's reference is left (Offscreen redraws such a picture in place).
    bool soleOwner() const { return refs_.load(std::memory_order_acquire) == 1; }

protected:
    virtual ~RefCounted() = default;

private:
    std::atomic<unsigned long> refs_{1};
};

} // namespace st::gfx
#endif
