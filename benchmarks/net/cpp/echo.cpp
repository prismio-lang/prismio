// The echo server: `echo <port>`. C++20 coroutines over kqueue on one thread, written for
// this benchmark: a read or write is tried first and the coroutine suspends on EAGAIN.
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <coroutine>
#include <cstdio>
#include <cstdlib>
#include <vector>

static int poller;
static std::vector<struct kevent> changes;

struct Ready {
    int fd;
    short filter;
    bool await_ready() const { return false; }
    void await_suspend(std::coroutine_handle<> h) const {
        struct kevent ev;
        EV_SET(&ev, fd, filter, EV_ADD | EV_ONESHOT, 0, 0, h.address());
        changes.push_back(ev);
    }
    void await_resume() const {}
};

struct Task {
    struct promise_type {
        Task get_return_object() { return {}; }
        std::suspend_never initial_suspend() { return {}; }
        std::suspend_never final_suspend() noexcept { return {}; }
        void return_void() {}
        void unhandled_exception() { std::abort(); }
    };
};

static void nonblocking(int fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK); }

static Task echo(int fd) {
    std::vector<char> buffer(1024);
    for (;;) {
        ssize_t n = recv(fd, buffer.data(), buffer.size(), 0);
        if (n < 0 && errno == EAGAIN) {
            co_await Ready{fd, EVFILT_READ};
            continue;
        }
        if (n <= 0) break;
        ssize_t done = 0;
        while (done < n) {
            ssize_t sent = send(fd, buffer.data() + done, n - done, 0);
            if (sent >= 0) done += sent;
            else if (errno == EAGAIN) co_await Ready{fd, EVFILT_WRITE};
            else break;
        }
        if (done < n) break;
    }
    close(fd);
}

static Task accept_all(int server) {
    for (;;) {
        int fd = accept(server, nullptr, nullptr);
        if (fd < 0) {
            co_await Ready{server, EVFILT_READ};
            continue;
        }
        nonblocking(fd);
        echo(fd);
    }
}

int main(int argc, char **argv) {
    int server = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(argc > 1 ? std::atoi(argv[1]) : 0);
    inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
    if (bind(server, (sockaddr *)&address, sizeof address) || listen(server, 1024)) {
        std::perror("listen");
        return 1;
    }
    nonblocking(server);
    poller = kqueue();
    accept_all(server);
    std::vector<struct kevent> pending;
    struct kevent events[64];
    for (;;) {
        pending.swap(changes);
        changes.clear();
        int n = kevent(poller, pending.data(), (int)pending.size(), events, 64, nullptr);
        for (int i = 0; i < n; i++) std::coroutine_handle<>::from_address(events[i].udata).resume();
    }
}
