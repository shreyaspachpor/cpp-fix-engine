#include "web/web_gateway.h"

#include <httplib.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include "json_view.h"
#include "sim/market_simulator.h"

namespace exch {
namespace {

using nlohmann::json;
using Clock = std::chrono::steady_clock;

constexpr std::size_t kBookDepth = 50;
constexpr std::size_t kTradeHistory = 400;  // per symbol
// Bounds what one update can carry if the broadcaster falls behind.
constexpr std::size_t kMaxNewTrades = 2000;
constexpr std::size_t kClosedHistory = 50;
constexpr std::size_t kMaxStreams = 16;
// Above the stream cap so that open streams cannot starve ordinary requests.
constexpr std::size_t kWorkerThreads = 32;
constexpr std::size_t kClientQueueLimit = 100;
constexpr std::size_t kMaxBodyBytes = 16 * 1024;
constexpr auto kTick = std::chrono::milliseconds(50);
constexpr auto kStatsInterval = std::chrono::milliseconds(500);
constexpr auto kPingInterval = std::chrono::seconds(10);
constexpr auto kSocketCheckInterval = std::chrono::milliseconds(200);

struct Client {
    std::deque<std::shared_ptr<const std::string>> queue;
    bool dropped = false;
};

bool is_closed(OrderStatus status) {
    return status == OrderStatus::Filled || status == OrderStatus::Cancelled ||
           status == OrderStatus::Rejected;
}

std::int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

bool is_loopback_name(const std::string& host) {
    return host == "localhost" || host == "127.0.0.1" || host == "::1" || host == "[::1]";
}

// Accepts "name" or "name:port" where name is a loopback name.
bool is_loopback_authority(const std::string& authority) {
    const std::string value = lower(authority);
    for (const std::string name : {"localhost", "127.0.0.1", "[::1]"}) {
        if (value.compare(0, name.size(), name) != 0) continue;
        if (value.size() == name.size()) return true;
        if (value[name.size()] != ':') continue;
        const std::string port = value.substr(name.size() + 1);
        return !port.empty() && port.find_first_not_of("0123456789") == std::string::npos;
    }
    return false;
}

bool is_json_content_type(const std::string& value) {
    std::string type = lower(value.substr(0, value.find(';')));
    type.erase(type.find_last_not_of(" \t") + 1);
    return type == "application/json";
}

std::string dump(const json& value) {
    // A FIX client may share the web account and send bytes that are not UTF-8.
    return value.dump(-1, ' ', false, json::error_handler_t::replace);
}

std::shared_ptr<const std::string> sse_event(const char* name, const json& data) {
    return std::make_shared<const std::string>(std::string("event: ") + name +
                                               "\ndata: " + dump(data) + "\n\n");
}

void reply(httplib::Response& res, int status, const json& body) {
    res.status = status;
    res.set_content(dump(body), "application/json");
}

void refuse(httplib::Response& res, int status, const std::string& text) {
    reply(res, status, {{"accepted", false}, {"text", text}});
}

struct BadRequest : std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::string string_field(const json& body, const char* name) {
    const auto it = body.find(name);
    if (it == body.end() || !it->is_string()) {
        throw BadRequest(std::string("\"") + name + "\" must be a string");
    }
    return it->get<std::string>();
}

double number_field(const json& body, const char* name) {
    const auto it = body.find(name);
    if (it == body.end() || !it->is_number()) {
        throw BadRequest(std::string("\"") + name + "\" must be a number");
    }
    return it->get<double>();
}

Price price_field(const json& body) {
    Price price = 0;
    if (!price_from_double(number_field(body, "price"), price)) {
        throw BadRequest("\"price\" is out of range or finer than 0.01");
    }
    return price;
}

Quantity quantity_field(const json& body) {
    const double value = number_field(body, "quantity");
    if (!std::isfinite(value) || std::floor(value) != value || std::fabs(value) > 1e15) {
        throw BadRequest("\"quantity\" must be a whole number");
    }
    return static_cast<Quantity>(value);
}

void set_listen_options(socket_t sock) {
    // httplib's default sets SO_REUSEPORT, which lets a second server share a
    // busy port instead of failing to bind.
#ifdef _WIN32
    httplib::set_socket_opt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#else
    httplib::set_socket_opt(sock, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
}

}  // namespace

class WebGateway::Impl {
public:
    Impl(Exchange& exchange, MarketSimulator* simulator, WebConfig config)
        : exchange_(exchange), simulator_(simulator), config_(std::move(config)) {
        const std::int64_t ts = now_ms();
        for (const OrderView& view : exchange_.open_orders(config_.account)) {
            web::OrderRow& row = orders_[view.order_id];
            row = {view.order_id,
                   view.cl_ord_id,
                   view.symbol,
                   view.side,
                   view.type,
                   view.tif,
                   view.status,
                   view.price,
                   view.order_qty,
                   view.cum_qty,
                   view.leaves_qty,
                   view.avg_px,
                   {},
                   ts};
        }
    }

    ~Impl() { stop(); }

    void start() {
        if (server_) return;
        server_ = std::make_unique<httplib::Server>();
        configure(*server_);
        if (!server_->bind_to_port(config_.host, config_.port)) {
            server_.reset();
            throw std::runtime_error("cannot listen on " + config_.host + ":" +
                                     std::to_string(config_.port) +
                                     " (port in use or address not available)");
        }
        stopping_ = false;
        broadcaster_ = std::thread([this] { broadcast_loop(); });
        listener_ = std::thread([this] { server_->listen_after_bind(); });
    }

    void stop() {
        if (!server_) return;
        {
            std::lock_guard<std::mutex> lock(stream_mutex_);
            stopping_ = true;
        }
        stream_wake_.notify_all();
        server_->stop();
        if (listener_.joinable()) listener_.join();
        if (broadcaster_.joinable()) broadcaster_.join();
        server_.reset();
    }

    void on_execution(const ExecutionReport& event) {
        if (event.account != config_.account || event.order_id == 0) return;
        std::lock_guard<std::mutex> lock(state_mutex_);
        const bool known = orders_.count(event.order_id) != 0;
        web::OrderRow& row = orders_[event.order_id];
        const bool was_closed = known && is_closed(row.status);
        if (!known) row.ts_ms = event.timestamp_ns / 1'000'000;
        row.order_id = event.order_id;
        row.cl_ord_id = event.cl_ord_id;
        row.symbol = event.symbol;
        row.side = event.side;
        row.type = event.type;
        row.tif = event.tif;
        row.status = event.status;
        row.price = event.price;
        row.quantity = event.order_qty;
        row.filled = event.cum_qty;
        row.leaves = event.leaves_qty;
        row.avg_px = event.avg_px;
        if (event.exec_type == ExecType::Rejected) {
            row.text = to_string(event.reject_reason);
        } else if (event.exec_type == ExecType::Cancelled) {
            row.text = to_string(event.cancel_reason);
        }
        if (!was_closed && is_closed(row.status)) closed_.push_back(row.order_id);
        dirty_orders_.insert(row.order_id);
        account_dirty_ = true;
    }

    void on_trade(const TradePrint& event) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        std::deque<TradePrint>& history = trades_[event.symbol];
        history.push_back(event);
        if (history.size() > kTradeHistory) history.pop_front();
        if (new_trades_.size() < kMaxNewTrades) new_trades_.push_back(event);
        dirty_books_.insert(event.symbol);
        account_dirty_ = true;  // the mark price moved
    }

    void on_book_delta(const BookDelta& event) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        dirty_books_.insert(event.symbol);
    }

private:
    void configure(httplib::Server& server) {
        server.new_task_queue = [] { return new httplib::ThreadPool(kWorkerThreads); };
        server.set_socket_options(set_listen_options);
        server.set_payload_max_length(kMaxBodyBytes);
        server.set_keep_alive_timeout(2);
        server.set_read_timeout(2);
        server.set_write_timeout(1);
        server.set_default_headers(
            {{"X-Content-Type-Options", "nosniff"},
             {"Content-Security-Policy", "default-src 'self'; style-src 'self' 'unsafe-inline'"}});
        server.set_file_extension_and_mimetype_mapping("html", "text/html; charset=utf-8");
        server.set_file_extension_and_mimetype_mapping("js", "text/javascript; charset=utf-8");
        server.set_file_extension_and_mimetype_mapping("css", "text/css; charset=utf-8");
        server.set_file_extension_and_mimetype_mapping("svg", "image/svg+xml");
        server.set_file_extension_and_mimetype_mapping("woff2", "font/woff2");
        server.set_mount_point("/", config_.web_root);
        server.set_file_request_handler([](const httplib::Request&, httplib::Response& res) {
            res.set_header("Cache-Control", "no-cache");
        });

        const bool loopback = is_loopback_name(config_.host);
        server.set_pre_routing_handler(
            [loopback](const httplib::Request& req, httplib::Response& res) {
                if (!loopback || is_loopback_authority(req.get_header_value("Host"))) {
                    return httplib::Server::HandlerResponse::Unhandled;
                }
                refuse(res, 403, "Unexpected Host header");
                // The body has not been read, so the connection cannot be reused.
                res.set_header("Connection", "close");
                return httplib::Server::HandlerResponse::Handled;
            });

        server.Get("/api/stream", [this](const httplib::Request& req, httplib::Response& res) {
            open_stream(req, res);
        });
        post(server, "/api/orders", &Impl::new_order);
        post(server, "/api/orders/cancel", &Impl::cancel_order);
        post(server, "/api/orders/replace", &Impl::replace_order);
        post(server, "/api/simulator", &Impl::control_simulator);
    }

    static bool origin_allowed(const httplib::Request& req) {
        if (!req.has_header("Origin")) return true;
        const std::string origin = lower(req.get_header_value("Origin"));
        const std::string host = lower(req.get_header_value("Host"));
        return origin == "http://" + host || origin == "https://" + host;
    }

    using PostHandler = void (Impl::*)(const json&, httplib::Response&);

    void post(httplib::Server& server, const char* path, PostHandler handler) {
        server.Post(path, [this, handler](const httplib::Request& req, httplib::Response& res) {
            if (!origin_allowed(req)) return refuse(res, 403, "Cross-origin request refused");
            if (!is_json_content_type(req.get_header_value("Content-Type"))) {
                return refuse(res, 415, "Content-Type must be application/json");
            }
            const json body = json::parse(req.body, nullptr, false);
            if (!body.is_object()) return refuse(res, 400, "Body must be a JSON object");
            try {
                (this->*handler)(body, res);
            } catch (const BadRequest& error) {
                refuse(res, 400, error.what());
            }
        });
    }

    // Retries with the next number while the ID is taken: after journal recovery
    // earlier WEB-n IDs, including those of cancel requests, are already used.
    template <typename Send>
    void send_with_new_id(httplib::Response& res, Send send) {
        for (;;) {
            const ClOrdId id = config_.account + "-" + std::to_string(++last_cl_ord_id_);
            if (exchange_.find_order(config_.account, id)) continue;
            const RequestResult result = send(id);
            if (result.reason == RejectReason::DuplicateClOrdId) continue;
            if (!result.accepted) return refuse(res, 422, std::string(to_string(result.reason)));
            return reply(res, 200,
                         {{"accepted", true}, {"cl_ord_id", id}, {"order_id", result.order_id}});
        }
    }

    void new_order(const json& body, httplib::Response& res) {
        NewOrderRequest order;
        order.account = config_.account;
        order.symbol = string_field(body, "symbol");

        const std::string side = string_field(body, "side");
        if (side != "BUY" && side != "SELL") throw BadRequest("\"side\" must be BUY or SELL");
        order.side = side == "BUY" ? Side::Buy : Side::Sell;

        const std::string type = string_field(body, "type");
        if (type != "LIMIT" && type != "MARKET") {
            throw BadRequest("\"type\" must be LIMIT or MARKET");
        }
        order.type = type == "LIMIT" ? OrderType::Limit : OrderType::Market;

        const std::string tif = body.contains("tif") ? string_field(body, "tif") : "DAY";
        if (tif == "DAY") {
            order.tif = TimeInForce::Day;
        } else if (tif == "IOC") {
            order.tif = TimeInForce::ImmediateOrCancel;
        } else if (tif == "FOK") {
            order.tif = TimeInForce::FillOrKill;
        } else {
            throw BadRequest("\"tif\" must be DAY, IOC or FOK");
        }

        if (order.type == OrderType::Limit) order.price = price_field(body);
        order.quantity = quantity_field(body);

        send_with_new_id(res, [this, &order](const ClOrdId& id) {
            order.cl_ord_id = id;
            return exchange_.submit(order);
        });
    }

    void cancel_order(const json& body, httplib::Response& res) {
        CancelRequest request;
        request.account = config_.account;
        request.orig_cl_ord_id = string_field(body, "cl_ord_id");
        send_with_new_id(res, [this, &request](const ClOrdId& id) {
            request.cl_ord_id = id;
            return exchange_.cancel(request);
        });
    }

    void replace_order(const json& body, httplib::Response& res) {
        ReplaceRequest request;
        request.account = config_.account;
        request.orig_cl_ord_id = string_field(body, "cl_ord_id");
        request.price = price_field(body);
        request.quantity = quantity_field(body);
        send_with_new_id(res, [this, &request](const ClOrdId& id) {
            request.cl_ord_id = id;
            return exchange_.replace(request);
        });
    }

    void control_simulator(const json& body, httplib::Response& res) {
        std::optional<bool> paused;
        std::optional<double> speed;
        if (body.contains("paused")) {
            if (!body["paused"].is_boolean()) throw BadRequest("\"paused\" must be true or false");
            paused = body["paused"].get<bool>();
        }
        if (body.contains("speed")) {
            speed = number_field(body, "speed");
            if (!std::isfinite(*speed) || *speed <= 0) throw BadRequest("\"speed\" must be > 0");
        }
        if (!simulator_) return refuse(res, 422, "The simulator is not running");
        if (speed) simulator_->set_speed(*speed);
        if (paused) simulator_->set_paused(*paused);
        json out = simulator_state();
        out["accepted"] = true;
        reply(res, 200, out);
    }

    json simulator_state() const {
        if (!simulator_) return web::simulator_json(false, false, 1.0);
        return web::simulator_json(true, simulator_->paused(), simulator_->speed());
    }

    void open_stream(const httplib::Request& req, httplib::Response& res) {
        if (!origin_allowed(req)) return refuse(res, 403, "Cross-origin request refused");
        auto client = std::make_shared<Client>();
        {
            std::lock_guard<std::mutex> lock(stream_mutex_);
            if (stream_count_ >= kMaxStreams) return refuse(res, 503, "Too many open streams");
            ++stream_count_;
            joining_.push_back(client);
        }
        res.set_header("Cache-Control", "no-store");
        res.set_chunked_content_provider(
            "text/event-stream",
            [this, client](std::size_t, httplib::DataSink& sink) {
                return write_stream(*client, sink);
            },
            [this, client](bool) { close_stream(client); });
    }

    bool write_stream(Client& client, httplib::DataSink& sink) {
        std::deque<std::shared_ptr<const std::string>> batch;
        const auto ping_at = Clock::now() + kPingInterval;
        for (;;) {
            std::unique_lock<std::mutex> lock(stream_mutex_);
            stream_wake_.wait_for(lock, kSocketCheckInterval, [this, &client] {
                return stopping_ || client.dropped || !client.queue.empty();
            });
            if (stopping_ || client.dropped) return false;
            batch.swap(client.queue);
            if (!batch.empty() || Clock::now() >= ping_at) break;
            // Outside the lock: the socket check can block on a slow client.
            lock.unlock();
            if (!sink.is_writable()) return false;
        }
        if (batch.empty()) batch.push_back(std::make_shared<const std::string>(": ping\n\n"));
        for (const auto& message : batch) {
            if (!sink.write(message->data(), message->size())) return false;
        }
        return true;
    }

    void close_stream(const std::shared_ptr<Client>& client) {
        std::lock_guard<std::mutex> lock(stream_mutex_);
        joining_.erase(std::remove(joining_.begin(), joining_.end(), client), joining_.end());
        streams_.erase(std::remove(streams_.begin(), streams_.end(), client), streams_.end());
        --stream_count_;
    }

    void broadcast_loop() {
        std::string last_portfolio;
        std::string last_simulator;
        std::string last_stats;
        auto stats_due = Clock::now();
        auto stats_taken = Clock::now();
        std::uint64_t requests_before = 0;
        json stats;

        for (;;) {
            std::vector<std::shared_ptr<Client>> joining;
            {
                std::unique_lock<std::mutex> lock(stream_mutex_);
                if (stream_wake_.wait_for(lock, kTick, [this] { return stopping_; })) return;
                joining = joining_;
            }
            const bool snapshot_needed = !joining.empty();

            // Changes and snapshot are copied under one lock, so a joining
            // client's snapshot ends exactly where its first update begins.
            std::set<Symbol> books;
            std::vector<TradePrint> new_trades;
            std::vector<TradePrint> all_trades;
            std::vector<web::OrderRow> changed_orders;
            std::vector<web::OrderRow> all_orders;
            bool account_dirty = false;
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                books.swap(dirty_books_);
                new_trades.swap(new_trades_);
                for (const OrderId id : dirty_orders_) changed_orders.push_back(orders_.at(id));
                dirty_orders_.clear();
                while (closed_.size() > kClosedHistory) {
                    orders_.erase(closed_.front());
                    closed_.pop_front();
                }
                account_dirty = std::exchange(account_dirty_, false);
                if (snapshot_needed) {
                    for (const auto& entry : trades_) {
                        all_trades.insert(all_trades.end(), entry.second.begin(),
                                          entry.second.end());
                    }
                    for (const auto& entry : orders_) all_orders.push_back(entry.second);
                }
            }

            std::stable_sort(all_trades.begin(), all_trades.end(),
                             [](const TradePrint& a, const TradePrint& b) {
                                 return a.timestamp_ns < b.timestamp_ns;
                             });

            const auto now = Clock::now();
            bool stats_sampled = false;
            if (now >= stats_due || stats.is_null()) {
                const EngineStats engine = exchange_.stats();
                const std::uint64_t requests = engine.orders + engine.cancels + engine.replaces;
                const double seconds = std::chrono::duration<double>(now - stats_taken).count();
                const double rate =
                    stats.is_null() || seconds <= 0
                        ? 0.0
                        : std::round(static_cast<double>(requests - requests_before) / seconds);
                stats = web::stats_json(engine, rate);
                requests_before = requests;
                stats_taken = now;
                stats_due = now + kStatsInterval;
                stats_sampled = true;
            }

            json update = json::object();
            json portfolio;
            if (account_dirty || snapshot_needed) {
                portfolio = web::portfolio_json(exchange_.account(config_.account));
                std::string text = dump(portfolio);
                if (text != last_portfolio) update["portfolio"] = portfolio;
                last_portfolio = std::move(text);
            }
            const json simulator = simulator_state();
            std::string simulator_text = dump(simulator);
            if (simulator_text != last_simulator) update["simulator"] = simulator;
            last_simulator = std::move(simulator_text);
            if (stats_sampled) {
                std::string text = dump(stats);
                if (text != last_stats) update["stats"] = stats;
                last_stats = std::move(text);
            }

            for (const Symbol& symbol : books) {
                if (auto book = exchange_.book(symbol, kBookDepth)) {
                    update["books"][symbol] = web::book_json(*book);
                }
            }
            for (const TradePrint& trade : new_trades) {
                update["trades"].push_back(web::trade_json(trade));
            }
            for (const web::OrderRow& order : changed_orders) {
                update["orders"].push_back(web::order_json(order));
            }

            std::shared_ptr<const std::string> update_event;
            if (!update.empty()) update_event = sse_event("update", update);

            std::shared_ptr<const std::string> snapshot_event;
            if (snapshot_needed) {
                json snapshot = {{"account", config_.account}, {"instruments", json::array()},
                                 {"books", json::object()},    {"trades", json::array()},
                                 {"orders", json::array()},    {"portfolio", std::move(portfolio)},
                                 {"simulator", simulator},     {"stats", stats}};
                for (const Instrument& instrument : exchange_.instruments()) {
                    snapshot["instruments"].push_back(web::instrument_json(instrument));
                    if (auto book = exchange_.book(instrument.symbol, kBookDepth)) {
                        snapshot["books"][instrument.symbol] = web::book_json(*book);
                    }
                }
                for (const TradePrint& trade : all_trades) {
                    snapshot["trades"].push_back(web::trade_json(trade));
                }
                for (const web::OrderRow& order : all_orders) {
                    snapshot["orders"].push_back(web::order_json(order));
                }
                snapshot_event = sse_event("snapshot", snapshot);
            }

            publish(joining, update_event, snapshot_event);
        }
    }

    void publish(const std::vector<std::shared_ptr<Client>>& joining,
                 const std::shared_ptr<const std::string>& update,
                 const std::shared_ptr<const std::string>& snapshot) {
        if (!update && !snapshot) return;
        {
            std::lock_guard<std::mutex> lock(stream_mutex_);
            if (update) {
                for (const auto& client : streams_) {
                    if (client->queue.size() >= kClientQueueLimit) {
                        client->dropped = true;
                    } else {
                        client->queue.push_back(update);
                    }
                }
            }
            for (const auto& client : joining) {
                const auto it = std::find(joining_.begin(), joining_.end(), client);
                if (it == joining_.end()) continue;  // disconnected meanwhile
                joining_.erase(it);
                client->queue.push_back(snapshot);
                streams_.push_back(client);
            }
        }
        stream_wake_.notify_all();
    }

    Exchange& exchange_;
    MarketSimulator* const simulator_;
    const WebConfig config_;

    std::unique_ptr<httplib::Server> server_;
    std::thread listener_;
    std::thread broadcaster_;
    std::atomic<std::uint64_t> last_cl_ord_id_{0};

    // Never held together with stream_mutex_ or across a call into Exchange.
    std::mutex state_mutex_;
    std::map<OrderId, web::OrderRow> orders_;
    std::deque<OrderId> closed_;
    std::map<Symbol, std::deque<TradePrint>> trades_;
    std::vector<TradePrint> new_trades_;
    std::set<OrderId> dirty_orders_;
    std::set<Symbol> dirty_books_;
    bool account_dirty_ = false;

    std::mutex stream_mutex_;
    std::condition_variable stream_wake_;
    std::vector<std::shared_ptr<Client>> joining_;
    std::vector<std::shared_ptr<Client>> streams_;
    std::size_t stream_count_ = 0;
    bool stopping_ = false;
};

WebGateway::WebGateway(Exchange& exchange, MarketSimulator* simulator, WebConfig config)
    : impl_(std::make_unique<Impl>(exchange, simulator, std::move(config))) {}

WebGateway::~WebGateway() = default;

void WebGateway::start() {
    impl_->start();
}

void WebGateway::stop() {
    impl_->stop();
}

void WebGateway::on_execution(const ExecutionReport& event) {
    impl_->on_execution(event);
}

// The refusal reaches the browser in the HTTP response; the order is unchanged.
void WebGateway::on_cancel_reject(const CancelReject&) {}

void WebGateway::on_trade(const TradePrint& event) {
    impl_->on_trade(event);
}

void WebGateway::on_book_delta(const BookDelta& event) {
    impl_->on_book_delta(event);
}

}  // namespace exch
