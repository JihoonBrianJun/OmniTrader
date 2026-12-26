#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include <glaze/glaze.hpp>

// Predefined glaze structs for Bithumb's websocket messages (DEFAULT format). Numbers
// arrive as JSON numbers here, unlike on REST. Unknown keys are ignored.

namespace Omni::Bithumb {

struct EventClassifier {
    std::string type = "";
};

// --- Public (websocket/v1) --------------------------------------------------
struct OrderbookUnit {
    double ask_price = 0.0;
    double bid_price = 0.0;
    double ask_size = 0.0;
    double bid_size = 0.0;
};

// Always the whole visible book (up to 15 levels, best first), never a diff.
struct OrderbookEvent {
    std::string code = "";
    std::vector<OrderbookUnit> orderbook_units = {};
    int64_t timestamp = 0;
};

struct TradeEvent {
    std::string code = "";
    double trade_price = 0.0;
    double trade_volume = 0.0;
    int64_t trade_timestamp = 0;
    int64_t sequential_id = 0;   // unique within one market
};

// --- Private (websocket/v2/private) -----------------------------------------
// Fields that do not apply to an event are left out of it, hence the optionals.
struct MyOrderEvent {
    std::string code = "";
    std::string order_id = "";
    std::optional<std::string> client_order_id = std::nullopt;
    std::string side = "";                                      // buy / sell
    std::string order_type = "";
    std::string state = "";                                     // wait / trade / done / cancel
    std::optional<double> order_price = std::nullopt;
    std::optional<double> order_quantity = std::nullopt;
    std::optional<int64_t> order_timestamp = std::nullopt;
    std::optional<double> trade_price = std::nullopt;           // this fill
    std::optional<double> trade_quantity = std::nullopt;        // this fill
    std::optional<double> executed_quantity = std::nullopt;     // cumulative
    std::optional<std::string> cancel_type = std::nullopt;
};

struct AssetEntry {
    std::string currency = "";
    double balance = 0.0;        // free, excluding `locked`
    double locked = 0.0;
};
struct MyAssetEvent {
    std::vector<AssetEntry> assets = {};
};

} // namespace Omni::Bithumb
