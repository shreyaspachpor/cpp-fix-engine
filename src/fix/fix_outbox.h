#pragma once

// QuickFIX pulls in winsock, so it must precede anything that might include windows.h.
#include <quickfix/Message.h>
#include <quickfix/Session.h>
#include <quickfix/ThreadedSocketAcceptor.h>

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

namespace exch::fix {

// A second handle to a session's TCP connection. Shutting it down is the only way to
// free a thread blocked in QuickFIX's send: that thread holds the session lock, so
// Session::disconnect would block behind it.
class SocketHandle {
public:
    // Call on the connection's own thread, as onLogon is.
    static SocketHandle of_current_connection(FIX::ThreadedSocketAcceptor& acceptor);

    SocketHandle() = default;
    SocketHandle(SocketHandle&& other) noexcept;
    SocketHandle& operator=(SocketHandle&&) = delete;
    ~SocketHandle();

    void shutdown() const;  // never blocks

private:
    explicit SocketHandle(FIX::socket_handle handle) : handle_(handle) {}

    static constexpr auto kNone = static_cast<FIX::socket_handle>(-1);
    FIX::socket_handle handle_ = kNone;
};

// Outbound queue of one logged-on session, drained by its own thread so that a slow
// reader delays nobody else.
class Outbox {
public:
    static constexpr std::size_t kMaxQueued = 10'000;

    Outbox(FIX::Session& session, std::string account, SocketHandle socket);
    ~Outbox();  // closes and joins; must not run while the session is locked
    Outbox(const Outbox&) = delete;
    Outbox& operator=(const Outbox&) = delete;

    // Never blocks on the network. On overflow the connection is dropped.
    void push(FIX::Message message);

    // Discards what is queued and drops the connection. Safe from any thread.
    void close();

private:
    void run();

    FIX::Session& session_;
    const std::string account_;
    const SocketHandle socket_;

    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<FIX::Message> queue_;
    bool closed_ = false;
    std::thread thread_;
};

}  // namespace exch::fix
