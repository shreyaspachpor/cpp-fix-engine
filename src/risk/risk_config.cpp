#include "risk/risk_config.h"

#include <cmath>
#include <fstream>
#include <initializer_list>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <unordered_set>

namespace exch {

namespace {

using Json = nlohmann::json;

// Every error names the file and the dotted path of the field at fault.
class Reader {
public:
    explicit Reader(const std::string& path) : path_(path) {}

    [[noreturn]] void fail(const std::string& field, const std::string& problem) const {
        throw std::runtime_error(path_ + ": " + field + ": " + problem);
    }

    void require_object(const Json& value, const std::string& field,
                        std::initializer_list<const char*> allowed) const {
        if (!value.is_object()) fail(field, "must be an object");
        for (const auto& item : value.items()) {
            bool known = false;
            for (const char* name : allowed) known = known || item.key() == name;
            if (!known) fail(field + "." + item.key(), "unknown field");
        }
    }

    const Json& member(const Json& object, const std::string& field, const char* name) const {
        const auto found = object.find(name);
        if (found == object.end()) fail(field + "." + name, "is missing");
        return *found;
    }

    double number(const Json& value, const std::string& field) const {
        if (!value.is_number()) fail(field, "must be a number");
        const double result = value.get<double>();
        if (!std::isfinite(result) || result < 0.0) fail(field, "must not be negative");
        return result;
    }

    Quantity quantity(const Json& value, const std::string& field) const {
        const double result = number(value, field);
        if (result != std::floor(result) || result > 1e15) fail(field, "must be a whole number");
        return static_cast<Quantity>(result);
    }

    Price price(const Json& object, const std::string& field, const char* name) const {
        const std::string full = field + "." + name;
        Price result = 0;
        if (!price_from_double(number(member(object, field, name), full), result) || result <= 0) {
            fail(full, "must be a positive price with at most two decimals");
        }
        return result;
    }

private:
    const std::string& path_;
};

Instrument read_instrument(const Reader& reader, const Json& value, const std::string& field) {
    reader.require_object(value, field,
                          {"symbol", "tick_size", "reference_price", "lower_circuit",
                           "upper_circuit", "var_rate", "elm_rate"});
    Instrument instrument;
    const Json& symbol = reader.member(value, field, "symbol");
    if (!symbol.is_string() || symbol.get<std::string>().empty()) {
        reader.fail(field + ".symbol", "must be a non-empty string");
    }
    instrument.symbol = symbol.get<std::string>();
    instrument.tick_size = reader.price(value, field, "tick_size");

    const auto on_grid = [&](const char* name) {
        const Price result = reader.price(value, field, name);
        if (result % instrument.tick_size != 0) {
            reader.fail(field + "." + name, "is not a multiple of tick_size");
        }
        return result;
    };
    instrument.reference_price = on_grid("reference_price");
    instrument.lower_circuit = on_grid("lower_circuit");
    instrument.upper_circuit = on_grid("upper_circuit");
    if (instrument.lower_circuit >= instrument.reference_price) {
        reader.fail(field + ".lower_circuit", "must be below reference_price");
    }
    if (instrument.upper_circuit <= instrument.reference_price) {
        reader.fail(field + ".upper_circuit", "must be above reference_price");
    }

    const auto rate = [&](const char* name) {
        const std::string full = field + "." + name;
        const double result = reader.number(reader.member(value, field, name), full);
        if (result > 1.0) reader.fail(full, "must be between 0 and 1");
        return result;
    };
    instrument.var_rate = rate("var_rate");
    instrument.elm_rate = rate("elm_rate");
    return instrument;
}

// Fields that are absent keep the value from `limits`.
RiskLimits read_limits(const Reader& reader, const Json& value, const std::string& field,
                       RiskLimits limits) {
    reader.require_object(value, field,
                          {"max_order_qty", "max_order_notional", "max_position",
                           "max_account_notional", "available_margin"});
    for (const auto& item : value.items()) {
        const std::string full = field + "." + item.key();
        if (item.key() == "max_order_qty") {
            limits.max_order_qty = reader.quantity(item.value(), full);
        } else if (item.key() == "max_order_notional") {
            limits.max_order_notional = reader.number(item.value(), full);
        } else if (item.key() == "max_position") {
            limits.max_position = reader.quantity(item.value(), full);
        } else if (item.key() == "max_account_notional") {
            limits.max_account_notional = reader.number(item.value(), full);
        } else {
            limits.available_margin = reader.number(item.value(), full);
        }
    }
    return limits;
}

}  // namespace

ExchangeConfig ExchangeConfig::load_from_file(const std::string& path) {
    const Reader reader(path);
    std::ifstream file(path);
    if (!file) reader.fail("file", "cannot be opened");

    Json root;
    try {
        file >> root;
    } catch (const Json::exception& error) {
        reader.fail("file", error.what());
    }
    reader.require_object(root, "root", {"instruments", "default_limits", "account_limits"});

    ExchangeConfig config;
    const Json& instruments = reader.member(root, "root", "instruments");
    if (!instruments.is_array() || instruments.empty()) {
        reader.fail("instruments", "must be a non-empty array");
    }
    std::unordered_set<Symbol> symbols;
    for (std::size_t i = 0; i < instruments.size(); ++i) {
        const std::string field = "instruments[" + std::to_string(i) + "]";
        config.instruments.push_back(read_instrument(reader, instruments[i], field));
        if (!symbols.insert(config.instruments.back().symbol).second) {
            reader.fail(field + ".symbol", "is listed twice");
        }
    }

    config.default_limits = read_limits(reader, reader.member(root, "root", "default_limits"),
                                        "default_limits", RiskLimits{});
    if (const auto overrides = root.find("account_limits"); overrides != root.end()) {
        if (!overrides->is_object()) reader.fail("account_limits", "must be an object");
        for (const auto& item : overrides->items()) {
            config.account_limits.emplace(
                item.key(), read_limits(reader, item.value(), "account_limits." + item.key(),
                                        config.default_limits));
        }
    }
    return config;
}

const RiskLimits& ExchangeConfig::limits_for(const AccountId& account) const {
    const auto found = account_limits.find(account);
    return found == account_limits.end() ? default_limits : found->second;
}

}  // namespace exch
