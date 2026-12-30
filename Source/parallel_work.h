#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <algorithm>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

namespace owned {

// Threads for one piece of parallel work, the calling one included:
// half the logical cores, at most 8; none extra on 4 cores or fewer.
inline unsigned parallel_threads() noexcept {
    const unsigned cores = std::thread::hardware_concurrency();
    return cores <= 4 ? 1u : std::clamp(cores / 2, 1u, 8u);
}

// task(0..count-1) over up to `workers` threads, this one included; the
// extra threads run below normal priority so they never compete with the
// game and render threads. A thread that cannot start leaves its share here.
template <class Task> void run_parallel(unsigned count, unsigned workers, const Task& task) {
    workers = std::max(1u, std::min(workers, count));
    std::exception_ptr failure;
    std::mutex failure_lock;
    const auto share = [&](unsigned first) {
        try { for (unsigned at = first; at < count; at += workers) task(at); }
        catch (...) { std::lock_guard<std::mutex> guard(failure_lock); if (!failure) failure = std::current_exception(); }
    };
    std::vector<std::thread> threads;
    unsigned started = 1;
    for (; started < workers; ++started) {
        try {
            threads.emplace_back([&share, started] {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                share(started);
            });
        } catch (...) { break; }
    }
    share(0);
    for (unsigned rest = started; rest < workers; ++rest) share(rest);
    for (auto& thread : threads) thread.join();
    if (failure) std::rethrow_exception(failure);
}

} // namespace owned
