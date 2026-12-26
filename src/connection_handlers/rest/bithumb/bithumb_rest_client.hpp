#pragma once
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <quill/Logger.h>

#include "common/market_msg_types.hpp"
#include "config_handlers/signer.hpp"
#include "connection_handlers/rest/rest_client.hpp"

namespace Omni::Bithumb {

// Request parameters in the order they are sent. Order matters: the token carries a
// hash of "k=v&k=v", and the venue rebuilds that string from what it received.
using Params = std::vector<std::pair<std::string, std::string>>;

// {"error":{"name":"...","message":"..."}}. `name` is the stable identifier.
struct ApiError {
    std::string name = "";
    std::string message = "";
};
ApiError parse_error(const std::string& body);

// One order as GET /v1/orders and GET /v1/order report it.
struct OrderSnapshot {
    std::string order_no = "";
    std::string client_order_id = "";
    std::string product = "";
    std::string state = "";          // wait / watch / done / cancel
    bool is_bid = false;
    double price = 0.0;              // 0 for an order type that carries none
    double qty = 0.0;
    double executed_qty = 0.0;       // cumulative
    double executed_funds = 0.0;     // cumulative, quote currency
    int64_t created_at_ms = 0;       // whole seconds: all the venue gives
};

// Bithumb's signed REST surface (API 2.0). Keeps one connection open across calls, so
// only the first request pays for a TLS handshake; calls are serialized on it.
//
// The fetches return nullopt on any failure, as distinct from an empty result: the
// listener reconciles its fills against these, and "could not ask" must not read as
// "there is nothing there".
class BithumbRestClient {
    public:
        static constexpr int ORDERS_PAGE_SIZE = 100;   // the venue's maximum

        BithumbRestClient(
            quill::Logger* logger,
            const std::string& rest_domain,
            std::shared_ptr<Omni::Config::ISigner> signer,
            long timeout_sec
        );

        // Sign and send. GET and DELETE carry the parameters in the URL, POST in a JSON
        // body. `success` is set only for a 2xx reply; otherwise error_msg describes a
        // transport failure and the body holds the venue's error.
        Omni::Connection::RestResponse request(
            const std::string& method, const std::string& path, const Params& params = {}
        );

        // GET /v1/accounts, as PositionMsgs keyed by currency ("BTC", "KRW"): `balance`
        // includes what is locked in open orders, `available_balance` does not.
        std::optional<std::vector<Omni::PositionMsg>> fetch_balances();

        // GET /v1/orders, newest first. `page` counts from 1.
        std::optional<std::vector<OrderSnapshot>> fetch_orders(
            const std::string& product, const std::string& state, int page
        );

        // GET /v1/order.
        std::optional<OrderSnapshot> fetch_order(const std::string& order_no);

    private:
        quill::Logger* logger_;
        std::string rest_domain_;
        std::shared_ptr<Omni::Config::ISigner> signer_;

        std::mutex http_mutex_;
        Omni::Connection::RestClient http_;

        // GET that logs a failure; nullopt unless the reply was a 2xx.
        std::optional<std::string> get_body(const std::string& path, const Params& params);
};

} // namespace Omni::Bithumb
