#pragma once
#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <variant>
#include <vector>

#include <moodycamel/blockingconcurrentqueue.h>
#include <boost/asio.hpp>
#include <boost/asio/steady_timer.hpp>

#include "config_handlers/signer.hpp"
#include "connection_handlers/rest/bithumb/bithumb_rest_client.hpp"
#include "connection_handlers/websocket/bithumb/bithumb_ws_client.hpp"
#include "market_listener/exchange/exchange_listener.hpp"
#include "market_listener/exchange/bithumb/order_tracker.hpp"


namespace Omni::Listener::Bithumb {

namespace BT = Omni::Bithumb;

// Bithumb KRW spot adapter. Owns a public socket (orderbook / trade) and a private one
// (myOrder / myAsset), with REST snapshots and per-socket reconnect.
//
// How it differs from the Binance adapter:
//   - Every orderbook message is the whole visible book, so there is no local book to
//     keep in sync and no snapshot to bootstrap one from.
//   - Spot has no position to query. A `spot` product's position is the sum of its
//     fills, which the trader keeps; see OrderTracker for what makes that safe. Coin
//     and KRW balances go out as `asset` products, for visibility.
//   - publish_product_info stays the inherited no-op: the tick is a function of price,
//     not a product constant, and lives in utils/tick_configs.cpp.
class BithumbListener : public IExchangeListener {
    public:
        BithumbListener(
            const ListenerConfig& config,
            quill::Logger* logger,
            moodycamel::BlockingConcurrentQueue<ListenerEvent>* event_queue
        );
        ~BithumbListener() override;

        void start() override;
        void stop() override;
        void publish_user_state() override;

    private:
        // A socket and its redial state. The client and timer are only ever touched on
        // io_thread_; the atomics are shared with the worker's status handler.
        struct Link {
            const char* name;   // as reported in ListenerStatusUpdate
            std::unique_ptr<BT::BithumbWebsocketClient> client;
            std::unique_ptr<boost::asio::steady_timer> reconnect_timer;
            std::atomic<int> reconnect_cnt{0};
            std::atomic<bool> reconnect_pending{false};
            std::atomic<bool> opened{false};
        };
        struct WsStatus { Link* link; bool connecting; bool opened; };
        struct WsPayload { Link* link; std::string payload; };
        using WsEvent = std::variant<WsStatus, WsPayload>;

        quill::Logger* logger_;
        ListenerConfig config_;
        moodycamel::BlockingConcurrentQueue<ListenerEvent>* event_queue_;

        std::string ws_public_url_, ws_private_url_;
        std::vector<std::string> spot_products_;    // book + trades + own orders
        std::vector<std::string> asset_products_;   // balance only

        std::shared_ptr<Omni::Config::ISigner> signer_;
        std::unique_ptr<BT::BithumbRestClient> rest_client_;

        // The venue repeats trades (the last one is replayed on every subscribe), so
        // recently seen ids are remembered per product. Worker thread only.
        struct SeenTrades {
            std::unordered_set<int64_t> ids;
            std::deque<int64_t> order;
        };
        std::map<std::string, SeenTrades> seen_trades_;

        // One REST sync at a time. Held across the requests, so never taken on the
        // worker thread, which has market data to move.
        std::mutex sync_mutex_;
        // Guards tracker_, and is held while its events are enqueued so that they reach
        // the queue in the order the tracker decided them.
        std::mutex tracker_mutex_;
        BT::OrderTracker tracker_;

        moodycamel::BlockingConcurrentQueue<WsEvent> ws_event_queue_;
        Link market_{.name = "bithumb_market"};
        Link user_{.name = "bithumb_user"};

        std::unique_ptr<boost::asio::io_context> io_context_;
        std::unique_ptr<boost::asio::steady_timer> sync_retry_timer_;
        std::thread io_thread_, worker_thread_;
        std::atomic<bool> running_;

        void create_client(Link& link);
        void schedule_reconnect(Link& link);

        // Publish balances and reconcile orders against REST. False if any request
        // failed, in which case nothing was reconciled and it needs repeating.
        bool sync_user_state();
        bool fetch_order_snapshots(std::vector<BT::OrderSnapshot>& snapshots);
        // After a (re)connect: sync, and keep trying until it succeeds.
        void sync_after_open();

        void worker_loop();
        void on_ws_status(const WsStatus& status);
        void handle_market_payload(const std::string& payload);
        void handle_user_payload(const std::string& payload);
        bool is_new_trade(const std::string& product, int64_t sequential_id);
};

} // namespace Omni::Listener::Bithumb
