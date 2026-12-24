// The C++20 arm of prismio/tasks.psm: the same four workloads on a scheduler of
// the same shape as the runtime's -- one worker thread, a locked ready queue with
// a condition variable, a timer min-heap, and symmetric transfer for an await.
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using Clock = std::chrono::steady_clock;

namespace {

struct Timer {
    Clock::time_point due;
    std::coroutine_handle<> frame;
    bool operator>(const Timer& other) const { return due > other.due; }
};

std::mutex lock;
std::condition_variable work, finished;
std::deque<std::coroutine_handle<>> ready;
std::priority_queue<Timer, std::vector<Timer>, std::greater<Timer>> timers;
long long pending = 0;
bool stopping = false;

void worker() {
    std::unique_lock guard(lock);
    for (;;) {
        if (!timers.empty()) {
            auto now = Clock::now();
            while (!timers.empty() && timers.top().due <= now) {
                ready.push_back(timers.top().frame);
                timers.pop();
            }
        }
        if (!ready.empty()) {
            auto frame = ready.front();
            ready.pop_front();
            guard.unlock();
            frame.resume();
            guard.lock();
        } else if (stopping) {
            return;
        } else if (timers.empty()) {
            work.wait(guard);
        } else {
            work.wait_until(guard, timers.top().due);
        }
    }
}

struct Sleep {
    long long millis;
    bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> frame) const {
        auto due = Clock::now() + std::chrono::milliseconds(millis);
        std::lock_guard guard(lock);
        timers.push({due, frame});
    }
    void await_resume() const noexcept {}
};

// A spawned task: its frame goes away by itself at the end.
struct Task {
    struct promise_type {
        Task get_return_object() { return {std::coroutine_handle<promise_type>::from_promise(*this)}; }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_never final_suspend() noexcept {
            std::lock_guard guard(lock);
            if (--pending == 0) finished.notify_all();
            return {};
        }
        void return_void() {}
        void unhandled_exception() { std::abort(); }
    };
    std::coroutine_handle<> frame;
};

// An awaited child: transfers in, and back to its caller at the end.
struct Value {
    struct promise_type {
        int result = 0;
        std::coroutine_handle<> waiter;
        Value get_return_object() { return {std::coroutine_handle<promise_type>::from_promise(*this)}; }
        std::suspend_always initial_suspend() noexcept { return {}; }
        struct Final {
            bool await_ready() const noexcept { return false; }
            std::coroutine_handle<> await_suspend(std::coroutine_handle<promise_type> self) const noexcept {
                return self.promise().waiter;
            }
            void await_resume() const noexcept {}
        };
        Final final_suspend() noexcept { return {}; }
        void return_value(int value) { result = value; }
        void unhandled_exception() { std::abort(); }
    };
    std::coroutine_handle<promise_type> frame;
    bool await_ready() const noexcept { return false; }
    std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) const noexcept {
        frame.promise().waiter = caller;
        return frame;
    }
    int await_resume() const noexcept {
        int result = frame.promise().result;
        frame.destroy();
        return result;
    }
};

void spawn(Task task) {
    std::lock_guard guard(lock);
    ++pending;
    ready.push_back(task.frame);
    work.notify_one();
}

void wait_all() {
    std::unique_lock guard(lock);
    finished.wait(guard, [] { return pending == 0; });
}

Task nothing(int) { co_return; }
Task spin(int rounds) {
    for (int k = 0; k < rounds; ++k) co_await Sleep{0};
}
Value child(int value) {
    if (value < 0) co_await Sleep{1};
    co_return value + 1;
}
Task parent(int children) {
    int total = 0;
    for (int k = 0; k < children; ++k) total = co_await child(total);
    std::printf("answer: %d\n", total);
}
Task hold(int millis) { co_await Sleep{millis}; }

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    std::string workload = argv[1];
    int n = std::atoi(argv[2]);
    int m = argc > 3 ? std::atoi(argv[3]) : 0;
    std::thread thread(worker);
    long long count = n;
    auto start = Clock::now();
    if (workload == "spawn") {
        for (int i = 0; i < n; ++i) spawn(nothing(i));
    } else if (workload == "switch") {
        count = static_cast<long long>(n) * m;
        for (int i = 0; i < n; ++i) spawn(spin(m));
    } else if (workload == "await") {
        spawn(parent(n));
    } else if (workload == "hold") {
        for (int i = 0; i < n; ++i) spawn(hold(m));
    } else {
        return 2;
    }
    wait_all();
    auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
    std::printf("count: %lld\nelapsed_ns: %lld\n", count, static_cast<long long>(elapsed));
    {
        std::lock_guard guard(lock);
        stopping = true;
        work.notify_one();
    }
    thread.join();
}
