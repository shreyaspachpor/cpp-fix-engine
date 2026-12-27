#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "exchange/event_dispatcher.h"
#include "exchange/exchange.h"
#include "journal/journal.h"
#include "sim/market_simulator.h"
#include "web/web_gateway.h"
#ifdef EXCH_HAS_FIX
#include "fix/fix_gateway.h"
#endif

namespace {

volatile std::sig_atomic_t stop_requested = 0;

extern "C" void request_stop(int) {
    stop_requested = 1;
}

struct Options {
    std::string config;
    std::string fix_config;
    std::string web_root;
    std::string journal;
    std::string host = "127.0.0.1";
    int port = 8080;
    bool web = true;
    bool fix = true;
    bool demo = false;
};

const char* const kUsage =
    "usage: exchange_server [options]\n"
    "  --config PATH      instruments and risk limits (config/exchange.json)\n"
    "  --fix-config PATH  FIX session settings (config/fix_session.cfg)\n"
    "  --web-root PATH    dashboard files (web)\n"
    "  --host ADDRESS     HTTP bind address (127.0.0.1)\n"
    "  --port NUMBER      HTTP port (8080)\n"
    "  --no-web           do not serve HTTP\n"
    "  --no-fix           do not accept FIX connections\n"
    "  --demo             run the market simulator\n"
    "  --journal PATH     recover from this journal, then append to it\n"
    "  --help             show this text\n";

[[noreturn]] void usage_error(const std::string& message) {
    std::cerr << message << '\n' << kUsage;
    std::exit(2);
}

Options parse_options(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const auto value = [&]() -> std::string {
            if (i + 1 >= argc) usage_error(arg + " needs a value");
            return argv[++i];
        };
        if (arg == "--help" || arg == "-h") {
            std::cout << kUsage;
            std::exit(0);
        } else if (arg == "--config") {
            options.config = value();
        } else if (arg == "--fix-config") {
            options.fix_config = value();
        } else if (arg == "--web-root") {
            options.web_root = value();
        } else if (arg == "--journal") {
            options.journal = value();
        } else if (arg == "--host") {
            options.host = value();
        } else if (arg == "--port") {
            const std::string text = value();
            const bool digits = !text.empty() && text.size() <= 5 &&
                                text.find_first_not_of("0123456789") == std::string::npos;
            options.port = digits ? std::stoi(text) : 0;
            if (options.port < 1 || options.port > 65535) usage_error("invalid port: " + text);
        } else if (arg == "--no-web") {
            options.web = false;
        } else if (arg == "--no-fix") {
            options.fix = false;
        } else if (arg == "--demo") {
            options.demo = true;
        } else {
            usage_error("unknown option: " + arg);
        }
    }
    return options;
}

// A default path is looked up in the current directory, then in the source tree.
std::string resolve(const std::string& given, const std::string& fallback) {
    namespace fs = std::filesystem;
    if (!given.empty()) return given;
    std::error_code ignored;
    if (fs::exists(fallback, ignored)) return fallback;
    const fs::path in_source = fs::path(EXCH_SOURCE_DIR) / fallback;
    return fs::exists(in_source, ignored) ? in_source.string() : fallback;
}

#ifdef EXCH_HAS_FIX
std::string fix_ports(const std::string& path) {
    std::ifstream file(path);
    std::vector<std::string> ports;
    const std::string key = "SocketAcceptPort=";
    for (std::string line; std::getline(file, line);) {
        if (line.compare(0, key.size(), key) != 0) continue;
        std::string port = line.substr(key.size());
        port.erase(port.find_last_not_of(" \t\r") + 1);
        if (std::find(ports.begin(), ports.end(), port) == ports.end()) ports.push_back(port);
    }
    std::string joined;
    for (const std::string& port : ports) joined += (joined.empty() ? "" : ", ") + port;
    return joined;
}
#endif

int serve(const Options& options) {
    using namespace exch;

    const std::string config_path = resolve(options.config, "config/exchange.json");
    ExchangeConfig config = ExchangeConfig::load_from_file(config_path);

    EventDispatcher dispatcher;
    std::unique_ptr<Journal> journal;
    if (!options.journal.empty()) journal = std::make_unique<Journal>(options.journal);
    Exchange exchange(std::move(config), &dispatcher, journal.get());
    std::size_t recovered = 0;
    if (journal) recovered = exchange.recover(options.journal);

    std::unique_ptr<MarketSimulator> simulator;
    if (options.demo) simulator = std::make_unique<MarketSimulator>(exchange);

    std::unique_ptr<WebGateway> web;
    if (options.web) {
        WebConfig web_config;
        web_config.host = options.host;
        web_config.port = options.port;
        web_config.web_root = resolve(options.web_root, "web");
        if (!std::filesystem::is_directory(web_config.web_root)) {
            std::cerr << "warning: no dashboard files at " << web_config.web_root << '\n';
        }
        web = std::make_unique<WebGateway>(exchange, simulator.get(), web_config);
        dispatcher.add_sink(*web);
    }

#ifdef EXCH_HAS_FIX
    const std::string fix_config = resolve(options.fix_config, "config/fix_session.cfg");
    std::unique_ptr<FixGateway> fix;
    if (options.fix) {
        fix = std::make_unique<FixGateway>(exchange, fix_config);
        dispatcher.add_sink(*fix);
    }
#endif

    // Also runs when a start() below throws: the dispatcher must be stopped
    // before the sinks it delivers to are destroyed.
    struct Shutdown {
        std::function<void()> run;
        ~Shutdown() { run(); }
    } shutdown{[&] {
        if (web) web->stop();
#ifdef EXCH_HAS_FIX
        if (fix) fix->stop();
#endif
        if (simulator) simulator->stop();
        dispatcher.stop();
        if (journal) journal->flush();
    }};

    dispatcher.start();
    if (web) web->start();
#ifdef EXCH_HAS_FIX
    if (fix) fix->start();
#endif
    if (simulator) simulator->start();

    if (web) {
        const bool any = options.host == "0.0.0.0" || options.host == "::";
        const std::string host = any ? "localhost" : options.host;
        const bool ipv6 = host.find(':') != std::string::npos;
        std::cout << "Dashboard: http://" << (ipv6 ? "[" + host + "]" : host) << ':' << options.port
                  << '/' << '\n';
    } else {
        std::cout << "Dashboard: off\n";
    }
#ifdef EXCH_HAS_FIX
    std::cout << "FIX 4.2:   " << (fix ? "port " + fix_ports(fix_config) : "off") << '\n';
#else
    std::cout << "FIX 4.2:   not built\n";
#endif
    std::cout << "Symbols:  ";
    for (const Instrument& instrument : exchange.instruments()) {
        std::cout << ' ' << instrument.symbol;
    }
    std::cout << "\nSimulator: " << (simulator ? "running" : "off (start with --demo)") << '\n';
    if (journal) {
        std::cout << "Journal:   " << options.journal << " (" << recovered
                  << " commands recovered)\n";
    }
    std::cout << "Press Ctrl+C to stop." << std::endl;

    while (!stop_requested) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    std::cout << "Shutting down." << std::endl;
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const Options options = parse_options(argc, argv);
    std::signal(SIGINT, request_stop);
    std::signal(SIGTERM, request_stop);
#ifdef SIGBREAK
    std::signal(SIGBREAK, request_stop);
#endif
    try {
        return serve(options);
    } catch (const std::exception& error) {
        std::cerr << "error: " << error.what() << '\n';
        return 1;
    }
}
