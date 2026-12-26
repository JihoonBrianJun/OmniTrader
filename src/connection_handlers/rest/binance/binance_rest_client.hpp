#pragma once
#include <string>
#include <vector>
#include <map>
#include <utility>
#include <memory>
#include <optional>

#include <quill/Logger.h>

#include "common/market_msg_types.hpp"
#include "config_handlers/signer.hpp"
#include "connection_handlers/rest/rest_client.hpp"

namespace Omni::Binance {

struct ProductFilter {
    double tick_size = 0.0;   // PRICE_FILTER tickSize
    double step_size = 0.0;   // LOT_SIZE stepSize
    double min_notional = 0.0;   // MIN_NOTIONAL notional; 0 when unknown
    int price_precision = 8;
    int qty_precision = 8;
};

struct DepthSnapshot {
    bool ok = false;
    long last_update_id = 0;
    std::vector<std::pair<double, double>> bids;
    std::vector<std::pair<double, double>> asks;
};

// Single Binance REST surface. Combines exchangeInfo product filters (tick/step
// rounding & formatting) with the REST snapshot/listenKey helpers that bootstrap
// or resync state the websockets don't push on (re)connect.
class BinanceRestClient {
    public:
        BinanceRestClient(
            quill::Logger* logger,
            const std::string& rest_domain,
            std::shared_ptr<Omni::Config::ISigner> signer = nullptr
        );

        // --- exchangeInfo product filters ---
        void load();   // GET /fapi/v1/exchangeInfo -> per-product tick/step filters

        // Overwrite one product's grid from an outside source (the trader feeds this
        // from the listener's product_info, which is refreshed periodically -- load()
        // alone would leave this frozen at construction while the venue moves).
        // Derives the display precisions from the new sizes, so formatting can never
        // disagree with the grid it is formatting onto.
        //
        // Not synchronised: on the trader this is called from the same thread as
        // place/amend, which are the only readers.
        void set_filter(const std::string& product, double tick_size, double step_size);

        bool has(const std::string& product) const;
        ProductFilter filter(const std::string& product) const;

        double round_price(const std::string& product, double price) const;
        double round_qty(const std::string& product, double qty) const;
        std::string format_price(const std::string& product, double price) const;
        std::string format_qty(const std::string& product, double qty) const;

        // --- REST snapshots / listenKey lifecycle ---
        DepthSnapshot fetch_depth(const std::string& product, int limit = 1000);

        // Authoritative position snapshot (GET /fapi/v2/positionRisk): the open positions,
        // or nullopt if the venue could not be asked, which must not read as "flat".
        std::optional<std::vector<Omni::PositionMsg>> fetch_positions();

        // Authoritative per-asset balance snapshot (GET /fapi/v2/balance), returned
        // as PositionMsgs keyed by asset symbol (balance/available_balance set).
        std::vector<Omni::PositionMsg> fetch_balances();

        // Open orders rebuilt as accept-style execution events (GET /fapi/v1/openOrders).
        std::vector<Omni::ExecutionMsg> fetch_open_orders();

        // --- Order safety, off the order path ---
        // DELETE /fapi/v1/allOpenOrders.
        Omni::Connection::RestResponse cancel_all_orders(const std::string& product);
        // POST /fapi/v1/countdownCancelAll: the venue cancels everything on `product`
        // itself unless this is called again within `countdown_ms`. 0 disarms it.
        bool arm_cancel_countdown(const std::string& product, long countdown_ms);

        // listenKey lifecycle for the user-data stream.
        std::string create_listen_key();
        void keepalive_listen_key();
        void close_listen_key();

    private:
        quill::Logger* logger_;
        std::string rest_domain_;
        std::shared_ptr<Omni::Config::ISigner> signer_;
        std::map<std::string, ProductFilter> filters_;

        Omni::Connection::RestResponse signed_request(
            const std::string& method, const std::string& path, const std::string& extra_params
        );
        std::string signed_get(const std::string& path, const std::string& extra_params = "");
};

} // namespace Omni::Binance
