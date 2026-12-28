#pragma once

#include <condition_variable>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <variant>

#include "exchange/requests.h"

namespace exch {

struct JournaledNew {
    OrderId order_id = 0;
    NewOrderRequest request;
};

using JournalCommand = std::variant<JournaledNew, CancelRequest, ReplaceRequest>;

// Write-ahead log of accepted commands. Appends happen under the symbol lock, so
// the log holds each symbol's commands in matching order and replay is
// deterministic per symbol. A background thread writes and flushes, so a crash
// can lose the last few milliseconds, and a power cut whatever the OS had not written yet;
// docs/ARCHITECTURE.md covers the trade-off.
class Journal {
public:
    explicit Journal(const std::string& path);  // opens for append; throws on failure
    ~Journal();
    Journal(const Journal&) = delete;
    Journal& operator=(const Journal&) = delete;

    void append(const JournalCommand& command);
    void flush();  // blocks until everything appended so far is handed to the OS

    // Calls visitor for each intact record, stopping at the first corrupt or
    // truncated one. A missing file yields 0. Returns the number of records read.
    static std::size_t replay(const std::string& path,
                              const std::function<void(const JournalCommand&)>& visitor);

private:
    void run();

    std::ofstream file_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::condition_variable flushed_;
    std::string buffer_;
    std::uint64_t appended_ = 0;
    std::uint64_t written_ = 0;
    bool stopping_ = false;
    bool failed_ = false;
    std::thread thread_;
};

}  // namespace exch
