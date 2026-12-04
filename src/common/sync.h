// Small thread primitives that stand in for tokio's channels:
//
// - Wakeup: wakes one waiting loop (a session's send loop) when any of its inputs changes.
// - Channel<T>: a queue (bounded or not) that can be closed; can poke a Wakeup on push.
// - Watch<T>: the latest value, a version counter, and Wakeups to poke on change.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace ld {

using Clock = std::chrono::steady_clock;

class Wakeup {
public:
    void notify() {
        {
            std::lock_guard lock(m_);
            flag_ = true;
        }
        cv_.notify_all();
    }

    // Waits for a notify (true) or the deadline (false); clears the flag.
    bool wait_until(Clock::time_point deadline) {
        std::unique_lock lock(m_);
        bool woke = cv_.wait_until(lock, deadline, [&] { return flag_; });
        flag_ = false;
        return woke;
    }

    void wait() {
        std::unique_lock lock(m_);
        cv_.wait(lock, [&] { return flag_; });
        flag_ = false;
    }

private:
    std::mutex m_;
    std::condition_variable cv_;
    bool flag_ = false;
};

enum class PushResult { Ok, Timeout, Closed };

template <class T>
class Channel {
public:
    // capacity 0: unbounded.
    explicit Channel(size_t capacity = 0) : cap_(capacity) {}

    // Unbounded push (ignores the capacity). False if closed.
    bool push(T v) {
        std::shared_ptr<Wakeup> w;
        {
            std::lock_guard lock(m_);
            if (closed_) return false;
            q_.push_back(std::move(v));
            w = wake_;
        }
        not_empty_.notify_one();
        if (w) w->notify();
        return true;
    }

    // Waits up to `timeout` for room when bounded.
    PushResult push_for(T v, Clock::duration timeout) {
        std::shared_ptr<Wakeup> w;
        {
            std::unique_lock lock(m_);
            if (cap_ > 0 && !not_full_.wait_for(lock, timeout, [&] { return closed_ || q_.size() < cap_; })) {
                return PushResult::Timeout;
            }
            if (closed_) return PushResult::Closed;
            q_.push_back(std::move(v));
            w = wake_;
        }
        not_empty_.notify_one();
        if (w) w->notify();
        return PushResult::Ok;
    }

    // Blocks until an item or close (then nullopt once drained).
    std::optional<T> pop() {
        std::unique_lock lock(m_);
        not_empty_.wait(lock, [&] { return closed_ || !q_.empty(); });
        return take(lock);
    }

    // nullopt on timeout or close; `closed` tells which.
    std::optional<T> pop_until(Clock::time_point deadline, bool* closed = nullptr) {
        std::unique_lock lock(m_);
        not_empty_.wait_until(lock, deadline, [&] { return closed_ || !q_.empty(); });
        if (closed) *closed = closed_ && q_.empty();
        return take(lock);
    }

    std::optional<T> try_pop() {
        std::unique_lock lock(m_);
        return take(lock);
    }

    void close() {
        std::shared_ptr<Wakeup> w;
        {
            std::lock_guard lock(m_);
            closed_ = true;
            w = wake_;
        }
        not_empty_.notify_all();
        not_full_.notify_all();
        if (w) w->notify();
    }

    // Closed and drained.
    bool finished() {
        std::lock_guard lock(m_);
        return closed_ && q_.empty();
    }

    bool closed() {
        std::lock_guard lock(m_);
        return closed_;
    }

    size_t size() {
        std::lock_guard lock(m_);
        return q_.size();
    }

    void set_wakeup(std::shared_ptr<Wakeup> w) {
        std::lock_guard lock(m_);
        wake_ = std::move(w);
    }

private:
    std::optional<T> take(std::unique_lock<std::mutex>& lock) {
        if (q_.empty()) return std::nullopt;
        T v = std::move(q_.front());
        q_.pop_front();
        lock.unlock();
        not_full_.notify_one();
        return v;
    }

    std::mutex m_;
    std::condition_variable not_empty_, not_full_;
    std::deque<T> q_;
    size_t cap_;
    bool closed_ = false;
    std::shared_ptr<Wakeup> wake_;
};

template <class T>
class Watch {
public:
    explicit Watch(T initial = T{}) : value_(std::move(initial)) {}

    void set(T v) {
        modify([&](T& cur) { cur = std::move(v); });
    }

    // Changes the value and notifies everyone.
    template <class F>
    void modify(F f) {
        modify_if([&](T& cur) {
            f(cur);
            return true;
        });
    }

    // Notifies only when `f` returns true.
    template <class F>
    void modify_if(F f) {
        std::vector<std::shared_ptr<Wakeup>> wakes;
        {
            std::lock_guard lock(m_);
            if (!f(value_)) return;
            ++version_;
            wakes = subscribers();
        }
        cv_.notify_all();
        for (auto& w : wakes) w->notify();
    }

    T get() const {
        std::lock_guard lock(m_);
        return value_;
    }

    // The value and its version.
    std::pair<T, uint64_t> get_versioned() const {
        std::lock_guard lock(m_);
        return {value_, version_};
    }

    uint64_t version() const {
        std::lock_guard lock(m_);
        return version_;
    }

    // Waits until the version differs from `seen` (true; `seen` is updated) or the watch closes
    // or the deadline passes (false).
    bool wait_changed(uint64_t& seen, std::optional<Clock::time_point> deadline = std::nullopt) {
        std::unique_lock lock(m_);
        auto ready = [&] { return closed_ || version_ != seen; };
        if (deadline) {
            cv_.wait_until(lock, *deadline, ready);
        } else {
            cv_.wait(lock, ready);
        }
        if (version_ != seen) {
            seen = version_;
            return true;
        }
        return false;
    }

    // No more changes; waiters return.
    void close() {
        std::vector<std::shared_ptr<Wakeup>> wakes;
        {
            std::lock_guard lock(m_);
            closed_ = true;
            wakes = subscribers();
        }
        cv_.notify_all();
        for (auto& w : wakes) w->notify();
    }

    bool closed() const {
        std::lock_guard lock(m_);
        return closed_;
    }

    // `w` is poked on every change until it is destroyed.
    void subscribe(const std::shared_ptr<Wakeup>& w) {
        std::lock_guard lock(m_);
        subs_.push_back(w);
    }

private:
    // Live subscribers; forgets dead ones. Call with m_ held.
    std::vector<std::shared_ptr<Wakeup>> subscribers() {
        std::vector<std::shared_ptr<Wakeup>> out;
        std::erase_if(subs_, [&](const std::weak_ptr<Wakeup>& w) {
            auto s = w.lock();
            if (s) out.push_back(std::move(s));
            return !s;
        });
        return out;
    }

    mutable std::mutex m_;
    std::condition_variable cv_;
    T value_;
    uint64_t version_ = 0;
    bool closed_ = false;
    std::vector<std::weak_ptr<Wakeup>> subs_;
};

// Runs `f` when the scope ends.
template <class F>
struct Defer {
    F f;
    ~Defer() { f(); }
};
template <class F>
Defer(F) -> Defer<F>;

}  // namespace ld
