#pragma once

#if __has_include(<version>)
#include <version>
#endif
#if __has_include(<stop_token>)
#include <stop_token>
#endif

#if defined(__cpp_lib_jthread) || defined(__cpp_lib_stop_token) || (defined(__cplusplus) && __cplusplus >= 202002L && __has_include(<stop_token>))
#define PROXY_HAS_STD_STOP_TOKEN 1
#endif

#if defined(PROXY_HAS_STD_STOP_TOKEN)

namespace Common::Compat {

using stop_token = std::stop_token;
using stop_source = std::stop_source;
using nostopstate_t = std::nostopstate_t;
inline constexpr nostopstate_t nostopstate = std::nostopstate;

template <typename Callback>
using stop_callback = std::stop_callback<Callback>;

} // namespace Common::Compat

#else

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace Common::Compat {

class stop_source;
class stop_token;

namespace detail {

    struct StopCallbackBase {
        StopCallbackBase* next { nullptr };
        StopCallbackBase* prev { nullptr };
        bool registered { false };
        virtual void execute() noexcept = 0;
        virtual ~StopCallbackBase() = default;
    };

    class StopState {
    public:
        StopState() noexcept
            : m_stopRequested(false)
            , m_refCount(1)
            , m_stopSources(1)
        {
        }

        bool request_stop() noexcept
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            if (m_stopRequested.load(std::memory_order_relaxed)) {
                return false;
            }
            m_stopRequested.store(true, std::memory_order_release);
            m_stopThreadId = std::this_thread::get_id();

            // Pop and execute one callback at a time so concurrent remove_callback() calls
            // can safely unlink pending callbacks or wait for an in-flight callback to finish.
            while (m_head != nullptr) {
                StopCallbackBase* cb = m_head;
                m_head = cb->next;
                if (m_head) {
                    m_head->prev = nullptr;
                }
                cb->next = nullptr;
                cb->prev = nullptr;
                cb->registered = false;
                m_executingCallback = cb;

                lock.unlock();
                cb->execute();
                lock.lock();

                m_executingCallback = nullptr;
                m_callbackDoneCv.notify_all();
            }
            return true;
        }

        [[nodiscard]] bool stop_requested() const noexcept
        {
            return m_stopRequested.load(std::memory_order_acquire);
        }

        [[nodiscard]] bool stop_possible() const noexcept
        {
            return m_stopRequested.load(std::memory_order_acquire)
                || m_stopSources.load(std::memory_order_acquire) > 0;
        }

        void add_source() noexcept
        {
            m_refCount.fetch_add(1, std::memory_order_relaxed);
            m_stopSources.fetch_add(1, std::memory_order_relaxed);
        }

        void release_source() noexcept
        {
            m_stopSources.fetch_sub(1, std::memory_order_acq_rel);
            release_ref();
        }

        void add_token() noexcept
        {
            m_refCount.fetch_add(1, std::memory_order_relaxed);
        }

        void release_token() noexcept
        {
            release_ref();
        }

        bool register_callback(StopCallbackBase* cb) noexcept
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            if (m_stopRequested.load(std::memory_order_relaxed)) {
                lock.unlock();
                cb->execute();
                return false;
            }
            cb->prev = nullptr;
            cb->next = m_head;
            if (m_head) {
                m_head->prev = cb;
            }
            m_head = cb;
            cb->registered = true;
            return true;
        }

        void remove_callback(StopCallbackBase* cb) noexcept
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            if (cb->registered) {
                if (cb->prev) {
                    cb->prev->next = cb->next;
                } else if (m_head == cb) {
                    m_head = cb->next;
                }
                if (cb->next) {
                    cb->next->prev = cb->prev;
                }
                cb->next = nullptr;
                cb->prev = nullptr;
                cb->registered = false;
                return;
            }

            // If another thread is currently executing this callback, wait until execute() finishes
            // so ~stop_callback() cannot destroy the callback object while it is still running.
            if (m_executingCallback == cb && m_stopThreadId != std::this_thread::get_id()) {
                m_callbackDoneCv.wait(lock, [this, cb]() { return m_executingCallback != cb; });
            }
        }

    private:
        void release_ref() noexcept
        {
            // Single combined atomic refcount prevents double-free races between sources and tokens.
            if (m_refCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                delete this;
            }
        }

        std::atomic<bool> m_stopRequested;
        std::atomic<std::size_t> m_refCount;
        std::atomic<std::size_t> m_stopSources;
        std::mutex m_mutex;
        std::condition_variable m_callbackDoneCv;
        StopCallbackBase* m_head { nullptr };
        StopCallbackBase* m_executingCallback { nullptr };
        std::thread::id m_stopThreadId { };
    };

} // namespace detail

struct nostopstate_t {
    explicit constexpr nostopstate_t() = default;
};
inline constexpr nostopstate_t nostopstate { };

class stop_token {
public:
    stop_token() noexcept = default;

    stop_token(const stop_token& other) noexcept
        : m_state(other.m_state)
    {
        if (m_state) {
            m_state->add_token();
        }
    }

    stop_token(stop_token&& other) noexcept
        : m_state(other.m_state)
    {
        other.m_state = nullptr;
    }

    stop_token& operator=(const stop_token& other) noexcept
    {
        if (this != &other) {
            if (m_state) {
                m_state->release_token();
            }
            m_state = other.m_state;
            if (m_state) {
                m_state->add_token();
            }
        }
        return *this;
    }

    stop_token& operator=(stop_token&& other) noexcept
    {
        if (this != &other) {
            if (m_state) {
                m_state->release_token();
            }
            m_state = other.m_state;
            other.m_state = nullptr;
        }
        return *this;
    }

    ~stop_token()
    {
        if (m_state) {
            m_state->release_token();
        }
    }

    [[nodiscard]] bool stop_requested() const noexcept
    {
        return m_state != nullptr && m_state->stop_requested();
    }

    [[nodiscard]] bool stop_possible() const noexcept
    {
        return m_state != nullptr && m_state->stop_possible();
    }

    void swap(stop_token& other) noexcept
    {
        std::swap(m_state, other.m_state);
    }

    [[nodiscard]] bool operator==(const stop_token& other) const noexcept
    {
        return m_state == other.m_state;
    }

    [[nodiscard]] bool operator!=(const stop_token& other) const noexcept
    {
        return !(*this == other);
    }

private:
    friend class stop_source;
    template <typename Callback>
    friend class stop_callback;

    explicit stop_token(detail::StopState* state) noexcept
        : m_state(state)
    {
        if (m_state) {
            m_state->add_token();
        }
    }

    detail::StopState* m_state { nullptr };
};

class stop_source {
public:
    stop_source()
        : m_state(new detail::StopState())
    {
    }

    explicit stop_source(nostopstate_t) noexcept
        : m_state(nullptr)
    {
    }

    stop_source(const stop_source& other) noexcept
        : m_state(other.m_state)
    {
        if (m_state) {
            m_state->add_source();
        }
    }

    stop_source(stop_source&& other) noexcept
        : m_state(other.m_state)
    {
        other.m_state = nullptr;
    }

    stop_source& operator=(const stop_source& other) noexcept
    {
        if (this != &other) {
            if (m_state) {
                m_state->release_source();
            }
            m_state = other.m_state;
            if (m_state) {
                m_state->add_source();
            }
        }
        return *this;
    }

    stop_source& operator=(stop_source&& other) noexcept
    {
        if (this != &other) {
            if (m_state) {
                m_state->release_source();
            }
            m_state = other.m_state;
            other.m_state = nullptr;
        }
        return *this;
    }

    ~stop_source()
    {
        if (m_state) {
            m_state->release_source();
        }
    }

    [[nodiscard]] bool request_stop() noexcept
    {
        return m_state && m_state->request_stop();
    }

    [[nodiscard]] bool stop_requested() const noexcept
    {
        return m_state != nullptr && m_state->stop_requested();
    }

    [[nodiscard]] bool stop_possible() const noexcept
    {
        return m_state != nullptr && m_state->stop_possible();
    }

    [[nodiscard]] stop_token get_token() const noexcept
    {
        return stop_token(m_state);
    }

    void swap(stop_source& other) noexcept
    {
        std::swap(m_state, other.m_state);
    }

    [[nodiscard]] bool operator==(const stop_source& other) const noexcept
    {
        return m_state == other.m_state;
    }

    [[nodiscard]] bool operator!=(const stop_source& other) const noexcept
    {
        return !(*this == other);
    }

private:
    detail::StopState* m_state { nullptr };
};

template <typename Callback>
class stop_callback : private detail::StopCallbackBase {
public:
    using callback_type = Callback;

    template <typename C,
        std::enable_if_t<std::is_constructible_v<Callback, C>, int> = 0>
    explicit stop_callback(const stop_token& st, C&& cb)
        : m_callback(std::forward<C>(cb))
        , m_state(st.m_state)
    {
        if (m_state) {
            m_state->add_token();
            if (!m_state->register_callback(this)) {
                m_state->release_token();
                m_state = nullptr;
            }
        }
    }

    ~stop_callback() override
    {
        if (m_state) {
            m_state->remove_callback(this);
            m_state->release_token();
        }
    }

    stop_callback(const stop_callback&) = delete;
    stop_callback(stop_callback&&) = delete;
    stop_callback& operator=(const stop_callback&) = delete;
    stop_callback& operator=(stop_callback&&) = delete;

private:
    void execute() noexcept override
    {
        m_callback();
    }

    Callback m_callback;
    detail::StopState* m_state { nullptr };
};

template <typename Callback>
stop_callback(stop_token, Callback) -> stop_callback<Callback>;

} // namespace Common::Compat

#endif
