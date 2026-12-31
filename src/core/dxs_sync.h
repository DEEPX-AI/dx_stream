#pragma once

#include <glib.h>
#include <mutex>

namespace dxs {

class Mutex {
public:
    Mutex() noexcept { g_mutex_init(&m_); }
    ~Mutex() { g_mutex_clear(&m_); }
    Mutex(const Mutex &) = delete;
    Mutex &operator=(const Mutex &) = delete;
    void lock() noexcept { g_mutex_lock(&m_); }
    void unlock() noexcept { g_mutex_unlock(&m_); }
    GMutex *native() noexcept { return &m_; }

private:
    GMutex m_;
};

class Cond {
public:
    Cond() noexcept { g_cond_init(&c_); }
    ~Cond() { g_cond_clear(&c_); }
    Cond(const Cond &) = delete;
    Cond &operator=(const Cond &) = delete;
    void notify_one() noexcept { g_cond_signal(&c_); }
    void notify_all() noexcept { g_cond_broadcast(&c_); }
    void wait(std::unique_lock<Mutex> &lk) noexcept { g_cond_wait(&c_, lk.mutex()->native()); }
    template <class Pred> void wait(std::unique_lock<Mutex> &lk, Pred pred)
    {
        while (!pred())
            wait(lk);
    }
    template <class Pred> bool wait_until(std::unique_lock<Mutex> &lk, gint64 deadline, Pred pred)
    {
        while (!pred())
            if (!g_cond_wait_until(&c_, lk.mutex()->native(), deadline))
                return pred();
        return true;
    }

private:
    GCond c_;
};

inline gint64 deadline_ms(gint64 ms) noexcept
{
    return g_get_monotonic_time() + ms * G_TIME_SPAN_MILLISECOND;
}

}
