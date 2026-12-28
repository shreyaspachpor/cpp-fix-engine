#include "journal/journal.h"

#include <array>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace exch {

namespace {

// Record: type|field|...|crc32\n. Strings are escaped so they never contain '|' or a newline.

std::uint32_t crc32(std::string_view data) {
    static const auto table = [] {
        std::array<std::uint32_t, 256> result{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t value = i;
            for (int bit = 0; bit < 8; ++bit) {
                value = (value & 1U) != 0 ? 0xEDB88320U ^ (value >> 1U) : value >> 1U;
            }
            result[i] = value;
        }
        return result;
    }();
    std::uint32_t crc = 0xFFFFFFFFU;
    for (const char c : data) {
        crc = table[(crc ^ static_cast<unsigned char>(c)) & 0xFFU] ^ (crc >> 8U);
    }
    return crc ^ 0xFFFFFFFFU;
}

void add_text(std::string& record, std::string_view text) {
    record += '|';
    for (const char c : text) {
        switch (c) {
            case '\\': record += "\\\\"; break;
            case '|': record += "\\p"; break;
            case '\n': record += "\\n"; break;
            case '\r': record += "\\r"; break;
            default: record += c;
        }
    }
}

template <typename T>
void add_number(std::string& record, T value) {
    record += '|';
    record += std::to_string(value);
}

std::string encode(const JournalCommand& command) {
    std::string record;
    if (const auto* entry = std::get_if<JournaledNew>(&command)) {
        const NewOrderRequest& request = entry->request;
        record = "N";
        add_number(record, entry->order_id);
        add_text(record, request.account);
        add_text(record, request.cl_ord_id);
        add_text(record, request.symbol);
        add_number(record, static_cast<int>(request.side));
        add_number(record, static_cast<int>(request.type));
        add_number(record, static_cast<int>(request.tif));
        add_number(record, request.price);
        add_number(record, request.quantity);
    } else if (const auto* cancel = std::get_if<CancelRequest>(&command)) {
        record = "C";
        add_text(record, cancel->account);
        add_text(record, cancel->cl_ord_id);
        add_text(record, cancel->orig_cl_ord_id);
    } else {
        const auto& replace = std::get<ReplaceRequest>(command);
        record = "R";
        add_text(record, replace.account);
        add_text(record, replace.cl_ord_id);
        add_text(record, replace.orig_cl_ord_id);
        add_number(record, replace.price);
        add_number(record, replace.quantity);
    }
    char checksum[16];
    std::snprintf(checksum, sizeof checksum, "|%08x\n", static_cast<unsigned>(crc32(record)));
    record += checksum;
    return record;
}

class Fields {
public:
    explicit Fields(std::string_view record) : rest_(record) {}

    bool text(std::string& out) {
        std::string_view raw;
        if (!next(raw)) return false;
        out.clear();
        for (std::size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] != '\\') {
                out += raw[i];
                continue;
            }
            if (++i == raw.size()) return false;
            switch (raw[i]) {
                case '\\': out += '\\'; break;
                case 'p': out += '|'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                default: return false;
            }
        }
        return true;
    }

    template <typename T>
    bool number(T& out) {
        std::string_view raw;
        if (!next(raw)) return false;
        const auto result = std::from_chars(raw.data(), raw.data() + raw.size(), out);
        return result.ec == std::errc() && result.ptr == raw.data() + raw.size();
    }

    template <typename Enum>
    bool enumeration(Enum& out, Enum last) {
        int value = 0;
        if (!number(value) || value < 0 || value > static_cast<int>(last)) return false;
        out = static_cast<Enum>(value);
        return true;
    }

    [[nodiscard]] bool done() const { return done_; }

private:
    bool next(std::string_view& out) {
        if (done_) return false;
        const std::size_t end = rest_.find('|');
        out = rest_.substr(0, end);
        if (end == std::string_view::npos) {
            done_ = true;
        } else {
            rest_.remove_prefix(end + 1);
        }
        return true;
    }

    std::string_view rest_;
    bool done_ = false;
};

bool decode(std::string_view line, JournalCommand& command) {
    const std::size_t separator = line.rfind('|');
    if (separator == std::string_view::npos || line.size() - separator != 9) return false;
    const std::string_view payload = line.substr(0, separator);
    std::uint32_t checksum = 0;
    const char* end = line.data() + line.size();
    const auto parsed = std::from_chars(line.data() + separator + 1, end, checksum, 16);
    if (parsed.ec != std::errc() || parsed.ptr != end || checksum != crc32(payload)) return false;

    Fields fields(payload);
    std::string type;
    if (!fields.text(type)) return false;
    if (type == "N") {
        JournaledNew entry;
        NewOrderRequest& request = entry.request;
        if (!fields.number(entry.order_id) || !fields.text(request.account) ||
            !fields.text(request.cl_ord_id) || !fields.text(request.symbol) ||
            !fields.enumeration(request.side, Side::Sell) ||
            !fields.enumeration(request.type, OrderType::Market) ||
            !fields.enumeration(request.tif, TimeInForce::FillOrKill) ||
            !fields.number(request.price) || !fields.number(request.quantity)) {
            return false;
        }
        command = std::move(entry);
    } else if (type == "C") {
        CancelRequest request;
        if (!fields.text(request.account) || !fields.text(request.cl_ord_id) ||
            !fields.text(request.orig_cl_ord_id)) {
            return false;
        }
        command = std::move(request);
    } else if (type == "R") {
        ReplaceRequest request;
        if (!fields.text(request.account) || !fields.text(request.cl_ord_id) ||
            !fields.text(request.orig_cl_ord_id) || !fields.number(request.price) ||
            !fields.number(request.quantity)) {
            return false;
        }
        command = std::move(request);
    } else {
        return false;
    }
    return fields.done();
}

struct Scan {
    std::size_t records = 0;
    std::uintmax_t intact_bytes = 0;
};

Scan scan(const std::string& path, const std::function<void(const JournalCommand&)>& visitor) {
    Scan result;
    std::ifstream file(path, std::ios::binary);
    std::string line;
    JournalCommand command;
    // getline reaching end of file means the final newline, and so part of the record, is missing.
    while (std::getline(file, line) && !file.eof() && decode(line, command)) {
        if (visitor) visitor(command);
        ++result.records;
        result.intact_bytes += line.size() + 1;
    }
    return result;
}

// Replay stops at the first damaged record, so anything appended after one would be lost.
// Cut the file back to its intact prefix, keeping the removed bytes in <path>.damaged.
void truncate_damaged_tail(const std::string& path) {
    std::error_code missing;
    const std::uintmax_t size = std::filesystem::file_size(path, missing);
    if (missing) return;
    const std::uintmax_t intact = scan(path, nullptr).intact_bytes;
    if (intact >= size) return;
    {
        std::ifstream source(path, std::ios::binary);
        source.seekg(static_cast<std::streamoff>(intact));
        std::ofstream saved(path + ".damaged", std::ios::binary | std::ios::app);
        saved << source.rdbuf();
        if (!saved) throw std::runtime_error("cannot save damaged journal tail of " + path);
    }
    std::filesystem::resize_file(path, intact);
    std::fprintf(stderr, "journal %s: moved %ju damaged bytes to %s.damaged\n", path.c_str(),
                 size - intact, path.c_str());
}

}  // namespace

Journal::Journal(const std::string& path) {
    truncate_damaged_tail(path);
    file_.open(path, std::ios::binary | std::ios::app);
    if (!file_) throw std::runtime_error("cannot open journal " + path);
    thread_ = std::thread([this] { run(); });
}

Journal::~Journal() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_one();
    thread_.join();
}

void Journal::append(const JournalCommand& command) {
    const std::string record = encode(command);
    bool was_empty = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        was_empty = buffer_.empty();
        buffer_ += record;
        ++appended_;
    }
    if (was_empty) wake_.notify_one();
}

void Journal::flush() {
    std::unique_lock<std::mutex> lock(mutex_);
    const std::uint64_t target = appended_;
    flushed_.wait(lock, [&] { return written_ >= target; });
}

void Journal::run() {
    std::string batch;
    std::unique_lock<std::mutex> lock(mutex_);
    while (true) {
        wake_.wait(lock, [this] { return !buffer_.empty() || stopping_; });
        if (buffer_.empty()) return;
        batch.swap(buffer_);
        const std::uint64_t target = appended_;
        lock.unlock();
        file_.write(batch.data(), static_cast<std::streamsize>(batch.size()));
        file_.flush();
        batch.clear();
        const bool failed = !file_;
        lock.lock();
        if (failed && !failed_) {
            failed_ = true;
            std::fputs("journal write failed; later commands are not being recorded\n", stderr);
        }
        written_ = target;
        flushed_.notify_all();
    }
}

std::size_t Journal::replay(const std::string& path,
                            const std::function<void(const JournalCommand&)>& visitor) {
    return scan(path, visitor).records;
}

}  // namespace exch
