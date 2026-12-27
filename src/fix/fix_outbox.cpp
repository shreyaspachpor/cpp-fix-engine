#include "fix_outbox.h"

#include <iostream>
#include <map>
#include <utility>

#ifndef _MSC_VER
#include <fcntl.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace exch::fix {
namespace {

// ThreadedSocketAcceptor keeps its sockets private. Explicit instantiation is exempt
// from access checks, which lets us read them without patching QuickFIX.
using ThreadMap = std::map<FIX::socket_handle, FIX::thread_id>;

struct ThreadsMember {
    using Type = ThreadMap FIX::ThreadedSocketAcceptor::*;
    friend Type member(ThreadsMember);
};
struct MutexMember {
    using Type = FIX::Mutex FIX::ThreadedSocketAcceptor::*;
    friend Type member(MutexMember);
};
template <typename Tag, typename Tag::Type Member>
struct Expose {
    friend typename Tag::Type member(Tag) { return Member; }
};
template struct Expose<ThreadsMember, &FIX::ThreadedSocketAcceptor::m_threads>;
template struct Expose<MutexMember, &FIX::ThreadedSocketAcceptor::m_mutex>;

bool is_current_thread(FIX::thread_id thread) {
#ifdef _MSC_VER
    return GetThreadId(thread) == GetCurrentThreadId();
#else
    return pthread_equal(thread, pthread_self()) != 0;
#endif
}

}  // namespace

SocketHandle SocketHandle::of_current_connection(FIX::ThreadedSocketAcceptor& acceptor) {
    FIX::Locker lock(acceptor.*member(MutexMember{}));
    for (const auto& [socket, thread] : acceptor.*member(ThreadsMember{})) {
        if (!is_current_thread(thread)) continue;
#ifdef _MSC_VER
        // Winsock's shutdown does not interrupt a blocked send, so bound it instead.
        const DWORD timeout_ms = 1500;
        setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout_ms),
                   sizeof(timeout_ms));
        WSAPROTOCOL_INFOW info;
        if (WSADuplicateSocketW(socket, GetCurrentProcessId(), &info) != 0) break;
        return SocketHandle(WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO,
                                       &info, 0, WSA_FLAG_OVERLAPPED));
#else
        // Keep clear of low numbers: after a logout QuickFIX polls its closed descriptor
        // once more, and must not find ours there.
        const int high = fcntl(socket, F_DUPFD_CLOEXEC, 200);
        return SocketHandle(high >= 0 ? high : dup(socket));
#endif
    }
    return SocketHandle();
}

SocketHandle::SocketHandle(SocketHandle&& other) noexcept
    : handle_(std::exchange(other.handle_, kNone)) {}

SocketHandle::~SocketHandle() {
    if (handle_ == kNone) return;
#ifdef _MSC_VER
    closesocket(handle_);
#else
    close(handle_);
#endif
}

void SocketHandle::shutdown() const {
    if (handle_ == kNone) return;
#ifdef _MSC_VER
    ::shutdown(handle_, SD_BOTH);
#else
    ::shutdown(handle_, SHUT_RDWR);
#endif
}

Outbox::Outbox(FIX::Session& session, std::string account, SocketHandle socket)
    : session_(session), account_(std::move(account)), socket_(std::move(socket)) {
    thread_ = std::thread([this] { run(); });
}

Outbox::~Outbox() {
    close();
    thread_.join();
}

void Outbox::push(FIX::Message message) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) return;
        if (queue_.size() < kMaxQueued) {
            queue_.push_back(std::move(message));
            wake_.notify_one();
            return;
        }
    }
    std::cout << "[FIX] " + account_ + " dropped: more than " + std::to_string(kMaxQueued) +
                     " messages unsent"
              << std::endl;
    close();
}

void Outbox::close() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) return;
        closed_ = true;
        queue_.clear();
    }
    wake_.notify_one();
    socket_.shutdown();
}

void Outbox::run() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (true) {
        wake_.wait(lock, [this] { return closed_ || !queue_.empty(); });
        if (closed_) return;
        FIX::Message message = std::move(queue_.front());
        queue_.pop_front();
        lock.unlock();
        try {
            session_.send(message);  // checks the logon state under its own lock
        } catch (const std::exception& error) {
            std::cerr << "[FIX] send to " + account_ + " failed: " + error.what() << std::endl;
        }
        lock.lock();
    }
}

}  // namespace exch::fix
