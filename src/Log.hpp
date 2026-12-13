#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

namespace lg {

inline std::mutex g_mutex;
inline const std::chrono::steady_clock::time_point g_start = std::chrono::steady_clock::now();

// Also written to a file (nbot.log); if it cannot be opened, console only.
inline std::FILE* g_file = nullptr;

inline double elapsed_ms() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - g_start).count();
}

// Asynchronous writer. The main loop (detector + dodge) must not block while writing to the console:
// in the 2026-12-02 log, gaps of 1150-1920 ms were seen between status lines
// (should be 1000 ms) and on two "no trigger" hits the attack was only
// seen AFTER the hit. The line timestamp is taken at call time; writing is done on a separate thread.
struct AsyncState {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::string> q;
    std::thread th;
    bool on = false;
    bool stop = false;
};
inline AsyncState g_async;

inline void writeOut(const std::string& s) {
    std::fwrite(s.data(), 1, s.size(), stdout);
    std::fflush(stdout);
    if (g_file != nullptr) {
        std::fwrite(s.data(), 1, s.size(), g_file);
        std::fflush(g_file);
    }
}

inline void startAsync() {
    std::lock_guard<std::mutex> lk(g_async.mu);
    if (g_async.on) return;
    g_async.on = true;
    g_async.stop = false;
    g_async.th = std::thread([] {
        std::unique_lock<std::mutex> lk(g_async.mu);
        for (;;) {
            g_async.cv.wait(lk, [] { return g_async.stop || !g_async.q.empty(); });
            if (g_async.q.empty()) return;  // stop and queue empty
            std::deque<std::string> batch;
            batch.swap(g_async.q);
            lk.unlock();
            {
                std::lock_guard<std::mutex> w(g_mutex);
                for (const auto& s : batch) writeOut(s);
            }
            lk.lock();
        }
    });
}

// Writes whatever is left in the queue and ends the thread (before g_file is closed).
inline void stopAsync() {
    {
        std::lock_guard<std::mutex> lk(g_async.mu);
        if (!g_async.on) return;
        g_async.stop = true;
    }
    g_async.cv.notify_all();
    if (g_async.th.joinable()) g_async.th.join();
    std::lock_guard<std::mutex> lk(g_async.mu);
    g_async.on = false;
}

inline void line(const char* level, const char* fmt, ...) {
    const double t = elapsed_ms();
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    const int n = std::vsnprintf(nullptr, 0, fmt, ap);
    va_end(ap);
    std::string msg;
    if (n > 0) {
        msg.resize(static_cast<std::size_t>(n) + 1);
        std::vsnprintf(msg.data(), msg.size(), fmt, ap2);
        msg.resize(static_cast<std::size_t>(n));
    }
    va_end(ap2);
    char head[48];
    std::snprintf(head, sizeof(head), "[%10.1f ms] [%s] ", t, level);
    std::string s = head;
    s += msg;
    s += '\n';
    {
        std::unique_lock<std::mutex> lk(g_async.mu);
        if (g_async.on && !g_async.stop) {
            g_async.q.push_back(std::move(s));
            lk.unlock();
            g_async.cv.notify_one();
            return;
        }
    }
    std::lock_guard<std::mutex> w(g_mutex);
    writeOut(s);
}

} // namespace lg

#define LOG_LINE(level, ...) ::lg::line(level, __VA_ARGS__)

#define LOGI(...) LOG_LINE("info", __VA_ARGS__)
#define LOGW(...) LOG_LINE("warn", __VA_ARGS__)
#define LOGE(...) LOG_LINE("err ", __VA_ARGS__)
