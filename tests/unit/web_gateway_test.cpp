#include "web/web_gateway.h"

#include <gtest/gtest.h>
#include <httplib.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "exchange/event_dispatcher.h"
#include "journal/journal.h"
#include "sim/market_simulator.h"

namespace exch {
namespace {

using namespace std::chrono_literals;
using nlohmann::json;
namespace fs = std::filesystem;

ExchangeConfig web_config() {
    ExchangeConfig config;
    config.instruments = {{"INFY", 5, 150000, 135000, 165000, 0.12, 0.04}};
    config.default_limits.max_order_qty = 1000;
    return config;
}

fs::path make_temp_dir() {
    std::random_device random;
    const fs::path dir = fs::temp_directory_path() / ("exch-web-" + std::to_string(random()));
    fs::create_directories(dir);
    return dir;
}

std::unique_ptr<WebGateway> start_on_free_port(Exchange& exchange, MarketSimulator* simulator,
                                               WebConfig config, int& port) {
    std::random_device random;
    for (int attempt = 0;; ++attempt) {
        config.port = port = 47300 + static_cast<int>(random() % 1500);
        auto gateway = std::make_unique<WebGateway>(exchange, simulator, config);
        try {
            gateway->start();
            return gateway;
        } catch (const std::runtime_error&) {
            if (attempt == 20) throw;
        }
    }
}

// Calls handle for each server-sent event until it returns false.
void read_events(int port, const std::function<bool(const std::string&, const json&)>& handle) {
    httplib::Client client("127.0.0.1", port);
    client.set_read_timeout(5, 0);
    std::string buffer;
    client.Get("/api/stream", [&](const char* data, std::size_t length) {
        buffer.append(data, length);
        for (auto end = buffer.find("\n\n"); end != std::string::npos; end = buffer.find("\n\n")) {
            const std::string block = buffer.substr(0, end);
            buffer.erase(0, end + 2);
            const auto split = block.find("\ndata: ");
            if (block.rfind("event: ", 0) != 0 || split == std::string::npos) continue;
            if (!handle(block.substr(7, split - 7), json::parse(block.substr(split + 7)))) {
                return false;
            }
        }
        return true;
    });
}

json snapshot_of(int port) {
    json snapshot;
    read_events(port, [&](const std::string& name, const json& data) {
        EXPECT_EQ(name, "snapshot");
        snapshot = data;
        return false;
    });
    return snapshot;
}

class WebGatewayTest : public ::testing::Test {
protected:
    void SetUp() override {
        root_ = make_temp_dir();
        std::ofstream(root_ / "index.html") << "<p>dashboard</p>";
        std::ofstream(root_ / "app.js") << "1;";
        WebConfig config;
        config.web_root = root_.string();
        gateway_ = start_on_free_port(exchange_, &simulator_, config, port_);
        dispatcher_.add_sink(*gateway_);
        dispatcher_.start();
    }

    void TearDown() override {
        gateway_->stop();
        dispatcher_.stop();
        std::error_code ignored;
        fs::remove_all(root_, ignored);
    }

    httplib::Result post(const std::string& path, const std::string& body,
                         const httplib::Headers& headers = {},
                         const std::string& type = "application/json") {
        httplib::Client client("127.0.0.1", port_);
        return client.Post(path, headers, body, type);
    }

    httplib::Result order(int quantity, double price, const std::string& side = "BUY") {
        return post("/api/orders", json{{"symbol", "INFY"},
                                        {"side", side},
                                        {"type", "LIMIT"},
                                        {"tif", "DAY"},
                                        {"price", price},
                                        {"quantity", quantity}}
                                       .dump());
    }

    fs::path root_;
    EventDispatcher dispatcher_;
    Exchange exchange_{web_config(), &dispatcher_};
    MarketSimulator simulator_{exchange_};
    std::unique_ptr<WebGateway> gateway_;
    int port_ = 0;
};

TEST_F(WebGatewayTest, ServesStaticFilesWithSecurityHeaders) {
    httplib::Client client("127.0.0.1", port_);

    const auto page = client.Get("/");
    ASSERT_TRUE(page);
    EXPECT_EQ(page->status, 200);
    EXPECT_EQ(page->body, "<p>dashboard</p>");
    EXPECT_EQ(page->get_header_value("X-Content-Type-Options"), "nosniff");
    EXPECT_EQ(page->get_header_value("Cache-Control"), "no-cache");
    EXPECT_NE(page->get_header_value("Content-Security-Policy").find("default-src 'self'"),
              std::string::npos);

    const auto script = client.Get("/app.js");
    ASSERT_TRUE(script);
    EXPECT_EQ(script->get_header_value("Content-Type"), "text/javascript; charset=utf-8");
    EXPECT_EQ(client.Get("/missing")->status, 404);
}

TEST_F(WebGatewayTest, StreamsASnapshotThenUpdates) {
    std::vector<std::string> names;
    json update;
    read_events(port_, [&](const std::string& name, const json& data) {
        names.push_back(name);
        if (name == "snapshot") {
            EXPECT_EQ(data["account"], "WEB");
            EXPECT_EQ(data["instruments"][0]["symbol"], "INFY");
            EXPECT_DOUBLE_EQ(data["instruments"][0]["tick_size"].get<double>(), 0.05);
            EXPECT_TRUE(data["books"]["INFY"]["bids"].empty());
            EXPECT_TRUE(data["orders"].empty());
            EXPECT_TRUE(data["simulator"]["available"].get<bool>());
            EXPECT_EQ(order(10, 1499.0)->status, 200);
            return true;
        }
        if (!data.contains("orders")) return true;
        update = data;
        return false;
    });

    ASSERT_GE(names.size(), 2u);
    EXPECT_EQ(names.front(), "snapshot");
    EXPECT_EQ(names.back(), "update");
    ASSERT_TRUE(update.contains("orders"));
    EXPECT_EQ(update["orders"][0]["cl_ord_id"], "WEB-1");
    EXPECT_EQ(update["orders"][0]["status"], "NEW");
    EXPECT_EQ(update["orders"][0]["leaves"], 10);
}

TEST_F(WebGatewayTest, AcceptsReplacesAndCancelsAnOrder) {
    const auto placed = order(10, 1499.0);
    ASSERT_EQ(placed->status, 200);
    EXPECT_EQ(json::parse(placed->body)["cl_ord_id"], "WEB-1");

    const auto replaced =
        post("/api/orders/replace", R"({"cl_ord_id":"WEB-1","price":1498.0,"quantity":20})");
    ASSERT_EQ(replaced->status, 200) << replaced->body;
    const std::string id = json::parse(replaced->body)["cl_ord_id"];
    EXPECT_EQ(exchange_.open_orders("WEB").at(0).order_qty, 20);

    const auto cancelled = post("/api/orders/cancel", json{{"cl_ord_id", id}}.dump());
    EXPECT_EQ(cancelled->status, 200) << cancelled->body;
    EXPECT_TRUE(exchange_.open_orders("WEB").empty());

    dispatcher_.flush();
    const json orders = snapshot_of(port_)["orders"];
    ASSERT_EQ(orders.size(), 1u);
    EXPECT_EQ(orders[0]["status"], "CANCELLED");
}

TEST_F(WebGatewayTest, ReportsRefusedRequests) {
    const auto too_big = order(100000, 1499.0);
    EXPECT_EQ(too_big->status, 422);
    EXPECT_EQ(json::parse(too_big->body)["text"], "Exceeds maximum quantity per order");

    EXPECT_EQ(post("/api/orders/cancel", R"({"cl_ord_id":"nope"})")->status, 422);
    EXPECT_EQ(post("/api/orders/replace", R"({"cl_ord_id":"nope","price":1,"quantity":1})")->status,
              422);
}

TEST_F(WebGatewayTest, RejectsMalformedBodies) {
    EXPECT_EQ(post("/api/orders", "not json")->status, 400);
    EXPECT_EQ(post("/api/orders", "{}")->status, 400);
    EXPECT_EQ(order(10, 1499.001)->status, 400);
    EXPECT_EQ(
        post("/api/orders", R"({"symbol":"INFY","side":"BUY","type":"MARKET","quantity":1.5})")
            ->status,
        400);
    EXPECT_EQ(post("/api/orders/cancel", R"({"cl_ord_id":7})")->status, 400);
    EXPECT_EQ(post("/api/orders", std::string(20000, ' '))->status, 413);
}

TEST_F(WebGatewayTest, RefusesOtherContentTypesAndForeignOrigins) {
    EXPECT_EQ(post("/api/orders", "{}", {}, "text/plain")->status, 415);
    EXPECT_EQ(post("/api/orders", "{}", {{"Origin", "http://evil.example"}})->status, 403);
    EXPECT_EQ(post("/api/orders", "{}", {{"Origin", "null"}})->status, 403);
    const std::string own = "http://127.0.0.1:" + std::to_string(port_);
    EXPECT_EQ(post("/api/orders", "{}", {{"Origin", own}})->status, 400);
}

TEST_F(WebGatewayTest, RefusesAForeignHostHeader) {
    httplib::Client client("127.0.0.1", port_);
    const auto rebound = client.Get("/", httplib::Headers{{"Host", "evil.example"}});
    ASSERT_TRUE(rebound);
    EXPECT_EQ(rebound->status, 403);
    EXPECT_EQ(client.Get("/", httplib::Headers{{"Host", "localhost:1"}})->status, 200);
}

TEST_F(WebGatewayTest, ControlsTheSimulator) {
    const auto reply = post("/api/simulator", R"({"paused":true,"speed":500})");
    ASSERT_EQ(reply->status, 200);
    EXPECT_TRUE(simulator_.paused());
    EXPECT_DOUBLE_EQ(simulator_.speed(), 20.0);
    EXPECT_EQ(post("/api/simulator", R"({"paused":"yes"})")->status, 400);
    EXPECT_EQ(post("/api/simulator", R"({"speed":-1})")->status, 400);
}

TEST_F(WebGatewayTest, CapsStreamsAndEndsThemOnStop) {
    std::atomic<int> open{0};
    std::vector<std::thread> streams;
    for (int i = 0; i < 16; ++i) {
        streams.emplace_back([this, &open] {
            read_events(port_, [&open](const std::string& name, const json&) {
                if (name == "snapshot") ++open;
                return true;
            });
        });
    }
    for (int i = 0; i < 300 && open < 16; ++i) std::this_thread::sleep_for(10ms);
    EXPECT_EQ(open, 16);

    httplib::Client client("127.0.0.1", port_);
    const auto extra = client.Get("/api/stream");
    ASSERT_TRUE(extra);
    EXPECT_EQ(extra->status, 503);

    const auto begin = std::chrono::steady_clock::now();
    gateway_->stop();
    for (std::thread& stream : streams) stream.join();
    EXPECT_LT(std::chrono::steady_clock::now() - begin, 2s);
}

TEST_F(WebGatewayTest, FailsClearlyWhenThePortIsTaken) {
    WebConfig config;
    config.port = port_;
    WebGateway second(exchange_, nullptr, config);
    EXPECT_THROW(second.start(), std::runtime_error);
}

TEST(WebGatewayWithoutSimulator, ReportsItUnavailable) {
    Exchange exchange(web_config());
    int port = 0;
    const auto gateway = start_on_free_port(exchange, nullptr, WebConfig{}, port);
    httplib::Client client("127.0.0.1", port);
    EXPECT_EQ(client.Post("/api/simulator", R"({"paused":true})", "application/json")->status, 422);
    EXPECT_FALSE(snapshot_of(port)["simulator"]["available"].get<bool>());
}

TEST(WebGatewayRecovery, ShowsRecoveredOrdersAndSkipsUsedIds) {
    const fs::path dir = make_temp_dir();
    const std::string path = (dir / "journal.log").string();
    {
        Journal journal(path);
        Exchange before(web_config(), nullptr, &journal);
        before.submit(
            {"WEB", "WEB-1", "INFY", Side::Buy, OrderType::Limit, TimeInForce::Day, 149900, 10});
        journal.flush();
    }
    Exchange exchange(web_config());
    exchange.recover(path);
    int port = 0;
    const auto gateway = start_on_free_port(exchange, nullptr, WebConfig{}, port);

    const json snapshot = snapshot_of(port);
    ASSERT_EQ(snapshot["orders"].size(), 1u);
    EXPECT_EQ(snapshot["orders"][0]["cl_ord_id"], "WEB-1");

    httplib::Client client("127.0.0.1", port);
    const auto placed = client.Post(
        "/api/orders", R"({"symbol":"INFY","side":"BUY","type":"LIMIT","price":1498,"quantity":5})",
        "application/json");
    ASSERT_EQ(placed->status, 200) << placed->body;
    EXPECT_EQ(json::parse(placed->body)["cl_ord_id"], "WEB-2");

    std::error_code ignored;
    fs::remove_all(dir, ignored);
}

}  // namespace
}  // namespace exch
