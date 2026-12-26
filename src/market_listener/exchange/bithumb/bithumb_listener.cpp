#include <algorithm>
#include <chrono>
#include <set>
#include <stdexcept>
#include <string>
#include <fmt/core.h>
#include <nlohmann/json.hpp>
#include <quill/LogMacros.h>

#include "utils/datetime.hpp"
#include "market_listener/exchange/bithumb/bithumb_common.hpp"
#include "market_listener/exchange/bithumb/bithumb_listener.hpp"
#include "market_listener/exchange/bithumb/market_dtypes.hpp"


namespace Omni::Listener::Bithumb {

template<class... Ts> struct overloaded : Ts... { using Ts::operator()...; };
template<class... Ts> overloaded(Ts...) -> overloaded<Ts...>;


static constexpr long REST_TIMEOUT_SEC = 10;
static constexpr int SYNC_RETRY_SEC = 5;
// Per product and state. Far more orders than an outage can produce at the trader's
// pace, and a bound on how long a sync can take.
static constexpr int MAX_ORDER_PAGES = 10;
static constexpr size_t MAX_SEEN_TRADES = 4096;


// The docs give the orderbook timestamp in microseconds, the live feed sends
// milliseconds. Accept both.
static std::optional<int64_t> to_epoch_ms(int64_t timestamp) {
    if (timestamp <= 0) return std::nullopt;
    return timestamp > 100000000000000 ? timestamp / 1000 : timestamp;
}


BithumbListener::BithumbListener(
    const ListenerConfig& config,
    quill::Logger* logger,
    moodycamel::BlockingConcurrentQueue<ListenerEvent>* event_queue
)
:   logger_(logger),
    config_(config),
    event_queue_(event_queue),
    io_context_(std::make_unique<boost::asio::io_context>()),
    running_(false)
{
    auto rest_url = BT::get_endpoint("rest", config.domain_type);
    auto ws_public_url = BT::get_endpoint("ws_public", config.domain_type);
    auto ws_private_url = BT::get_endpoint("ws_private", config.domain_type);
    if (!rest_url.first || !ws_public_url.first || !ws_private_url.first) {
        throw std::runtime_error(fmt::format(
            "No Bithumb endpoints for domain_type \"{}\" (Bithumb has no test environment)",
            config.domain_type
        ));
    }
    ws_public_url_ = ws_public_url.second;
    ws_private_url_ = ws_private_url.second;

    signer_ = BT::make_signer();
    rest_client_ = std::make_unique<BT::BithumbRestClient>(
        logger_, rest_url.second, signer_, REST_TIMEOUT_SEC
    );

    for (const auto& spec : config.product_specs) {
        switch (spec.category) {
            case Category::spot:
                if (BT::is_krw_market(spec.product)) {
                    spot_products_.push_back(spec.product);
                } else {
                    LOG_WARNING(logger_, "Only KRW-* markets are supported; skipping {}", spec.product);
                }
                break;
            case Category::asset:
                asset_products_.push_back(spec.product);
                break;
            case Category::futures:
                LOG_WARNING(
                    logger_, "Bithumb has no futures; skipping {} (write it as {}:spot)",
                    spec.product, spec.product
                );
                break;
        }
    }
}


BithumbListener::~BithumbListener() {
    stop();
}


void BithumbListener::create_client(Link& link) {
    auto* target = &link;
    auto status_cb = [this, target](bool connecting, bool opened) {
        ws_event_queue_.enqueue(WsStatus{target, connecting, opened});
    };
    auto message_cb = [this, target](const std::string& payload) {
        ws_event_queue_.enqueue(WsPayload{target, payload});
    };

    auto subscribe = nlohmann::json::array();
    subscribe.push_back({{"ticket", fmt::format("omni-{}", get_curr_tstamp_ns())}});
    if (&link == &market_) {
        subscribe.push_back({{"type", "orderbook"}, {"codes", spot_products_}});
        subscribe.push_back({{"type", "trade"}, {"codes", spot_products_}});
        subscribe.push_back({{"format", "DEFAULT"}});
        link.client = std::make_unique<BT::BithumbWebsocketClient>(
            ws_public_url_, logger_, subscribe.dump(), status_cb, message_cb
        );
    } else {
        if (!spot_products_.empty()) {
            subscribe.push_back({{"type", "myOrder"}, {"codes", spot_products_}});
        }
        subscribe.push_back({{"type", "myAsset"}});
        subscribe.push_back({{"format", "DEFAULT"}});
        // The token is good for one handshake, so each dial signs a new one.
        link.client = std::make_unique<BT::BithumbWebsocketClient>(
            ws_private_url_, logger_, subscribe.dump(), status_cb, message_cb,
            std::map<std::string, std::string>{{"Authorization", "Bearer " + signer_->sign("")}}
        );
    }
}


void BithumbListener::start() {
    running_.store(true);

    io_thread_ = std::thread([this]() {
        auto work_guard = boost::asio::make_work_guard(*io_context_);
        try {
            io_context_->run();
        } catch (const std::exception& e) {
            LOG_WARNING(logger_, "Exception within Bithumb io_context thread: {}", e.what());
        }
    });

    worker_thread_ = std::thread([this]() { worker_loop(); });

    // Every client is created and destroyed on io_thread_; see BinanceListener::start.
    boost::asio::post(*io_context_, [this]() {
        if (!spot_products_.empty()) create_client(market_);
        if (signer_) {
            create_client(user_);
        } else {
            LOG_WARNING(logger_, "No Bithumb credentials; own orders and balances disabled");
        }
    });
}


void BithumbListener::stop() {
    if (!running_.exchange(false)) return;

    ws_event_queue_.enqueue(WsStatus{&market_, false, false});   // wakes the worker

    if (io_context_) io_context_->stop();
    if (io_thread_.joinable()) io_thread_.join();
    if (worker_thread_.joinable()) worker_thread_.join();

    market_.client.reset();
    user_.client.reset();
}


// On io_thread_, never the socket's own: this destroys the client, whose destructor
// joins that thread.
void BithumbListener::schedule_reconnect(Link& link) {
    link.client.reset();
    link.reconnect_timer = std::make_unique<boost::asio::steady_timer>(*io_context_);
    link.reconnect_timer->expires_after(std::chrono::seconds(
        std::min(1 << std::min(link.reconnect_cnt.fetch_add(1), 5), 30)
    ));
    link.reconnect_timer->async_wait([this, &link](const boost::system::error_code ec) {
        // Cleared before the dial: if this attempt fails too, its status has to be able
        // to schedule the next one.
        link.reconnect_pending.store(false);
        if (!ec && running_.load()) {
            LOG_INFO(logger_, "Reconnecting {} (attempt {})", link.name, link.reconnect_cnt.load());
            create_client(link);
        }
    });
}


void BithumbListener::worker_loop() {
    while (running_.load()) {
        WsEvent event;
        ws_event_queue_.wait_dequeue(event);
        if (!running_.load()) break;

        std::visit(overloaded{
            [&](const WsStatus& status) { on_ws_status(status); },
            [&](const WsPayload& payload) {
                if (payload.link == &user_) handle_user_payload(payload.payload);
                else handle_market_payload(payload.payload);
            }
        }, event);
    }
}


void BithumbListener::on_ws_status(const WsStatus& status) {
    auto& link = *status.link;
    const bool was_opened = link.opened.exchange(status.opened);

    if (!was_opened && status.opened) {
        link.reconnect_cnt.store(0);
        if (&link == &user_) {
            boost::asio::post(*io_context_, [this]() { sync_after_open(); });
        }
    } else if (!status.opened && !status.connecting) {
        // Whenever it is down and not dialling, not only on the way down from open --
        // otherwise a first dial that fails is never retried. Deduped because the
        // close, fail and pong-timeout paths can all report one drop.
        if (!link.reconnect_pending.exchange(true)) {
            boost::asio::post(*io_context_, [this, &link]() { schedule_reconnect(link); });
        }
    }

    event_queue_->enqueue(ListenerStatusUpdate{
        .connection = link.name, .connecting = status.connecting, .opened = status.opened
    });
}


void BithumbListener::sync_after_open() {
    if (sync_user_state()) return;
    // Not optional: until this succeeds, a fill missed while the socket was down is
    // missing from the trader's position.
    LOG_WARNING(logger_, "Bithumb order sync failed; retrying in {} s", SYNC_RETRY_SEC);
    sync_retry_timer_ = std::make_unique<boost::asio::steady_timer>(*io_context_);
    sync_retry_timer_->expires_after(std::chrono::seconds(SYNC_RETRY_SEC));
    sync_retry_timer_->async_wait([this](const boost::system::error_code ec) {
        // If the socket has dropped again, its next open starts a sync of its own.
        if (!ec && running_.load() && user_.opened.load()) sync_after_open();
    });
}


void BithumbListener::publish_user_state() {
    // A trader that connects mid-session learns of resting orders and balances here.
    if (signer_) sync_user_state();
}


bool BithumbListener::sync_user_state() {
    std::lock_guard<std::mutex> sync_lock(sync_mutex_);

    auto balances = rest_client_->fetch_balances();
    if (!balances) return false;
    // The venue leaves out a currency the account has never held or no longer holds.
    for (const auto& asset : asset_products_) {
        bool listed = std::any_of(balances->begin(), balances->end(), [&](const auto& msg) {
            return msg.product == asset;
        });
        if (!listed) {
            Omni::PositionMsg msg;
            msg.product = asset;
            msg.position_data.balance = 0.0;
            msg.position_data.available_balance = 0.0;
            balances->push_back(std::move(msg));
        }
    }
    for (auto& msg : *balances) event_queue_->enqueue(std::move(msg));

    std::vector<BT::OrderSnapshot> snapshots;
    if (!fetch_order_snapshots(snapshots)) return false;

    std::lock_guard<std::mutex> lock(tracker_mutex_);
    const bool is_baseline = !tracker_.has_baseline();
    for (auto& msg : tracker_.on_snapshot(snapshots)) {
        if (!is_baseline && msg.execution_data.is_executed) {
            LOG_WARNING(
                logger_, "Recovered a fill the stream missed: {} order_no={} qty={}",
                msg.product, msg.execution_data.order_no,
                msg.execution_data.execute_qty.value_or(0.0)
            );
        }
        event_queue_->enqueue(std::move(msg));
    }
    return true;
}


bool BithumbListener::fetch_order_snapshots(std::vector<BT::OrderSnapshot>& snapshots) {
    std::vector<std::string> live_orders;
    bool has_baseline;
    {
        std::lock_guard<std::mutex> lock(tracker_mutex_);
        live_orders = tracker_.live_orders();
        has_baseline = tracker_.has_baseline();
    }

    std::set<std::string> fetched;
    for (const auto& product : spot_products_) {
        // Working orders in full; finished ones only back to where our own knowledge
        // begins, since the account's history is unbounded. Newest first, so the first
        // page holding an order we know is the last one worth reading.
        for (const char* state : {"wait", "done", "cancel"}) {
            const bool is_history = std::string_view(state) != "wait";
            for (int page = 1; ; ++page) {
                auto orders = rest_client_->fetch_orders(product, state, page);
                if (!orders) return false;

                bool reached_known = false;
                for (auto& order : *orders) {
                    if (is_history) {
                        std::lock_guard<std::mutex> lock(tracker_mutex_);
                        reached_known |= tracker_.knows(order.order_no);
                    }
                    fetched.insert(order.order_no);
                    snapshots.push_back(std::move(order));
                }
                if (orders->size() < static_cast<size_t>(BT::BithumbRestClient::ORDERS_PAGE_SIZE)) break;
                if (is_history && (!has_baseline || reached_known)) break;
                if (page == MAX_ORDER_PAGES) {
                    LOG_WARNING(
                        logger_, "Stopped after {} pages of {} orders for {}; an older fill "
                        "may have been missed", page, state, product
                    );
                    break;
                }
            }
        }
    }

    // An order that was resting before the gap and finished during it can be too old for
    // the history pages above, so ask for those by id.
    for (const auto& order_no : live_orders) {
        if (fetched.contains(order_no)) continue;
        auto order = rest_client_->fetch_order(order_no);
        if (!order) return false;
        snapshots.push_back(std::move(*order));
    }
    return true;
}


bool BithumbListener::is_new_trade(const std::string& product, int64_t sequential_id) {
    auto& seen = seen_trades_[product];
    if (!seen.ids.insert(sequential_id).second) return false;
    seen.order.push_back(sequential_id);
    if (seen.order.size() > MAX_SEEN_TRADES) {
        seen.ids.erase(seen.order.front());
        seen.order.pop_front();
    }
    return true;
}


static constexpr glz::opts CLASSIFY_OPTS{
    .format = glz::JSON, .error_on_unknown_keys = false, .partial_read = true
};
static constexpr glz::opts READ_OPTS{.format = glz::JSON, .error_on_unknown_keys = false};


void BithumbListener::handle_market_payload(const std::string& payload) {
    try {
        BT::EventClassifier classifier;
        if (glz::read<CLASSIFY_OPTS>(classifier, payload)) return;

        if (classifier.type == "orderbook") {
            BT::OrderbookEvent event;
            if (glz::read<READ_OPTS>(event, payload)) return;
            Omni::OrderbookMsg msg;
            msg.product = event.code;
            auto& book = msg.orderbook_data;
            const auto max_levels = static_cast<size_t>(std::max(config_.orderbook_levels, 0));
            // The sides share an array, so the shorter one is padded with zero prices.
            for (const auto& unit : event.orderbook_units) {
                if (unit.bid_price > 0.0 && book.bid_book.size() < max_levels) {
                    book.bid_book.push_back({unit.bid_price, unit.bid_size});
                }
                if (unit.ask_price > 0.0 && book.ask_book.size() < max_levels) {
                    book.ask_book.push_back({unit.ask_price, unit.ask_size});
                }
            }
            book.server_tstamp_ms = to_epoch_ms(event.timestamp);
            event_queue_->enqueue(std::move(msg));
        } else if (classifier.type == "trade") {
            BT::TradeEvent event;
            if (glz::read<READ_OPTS>(event, payload)) return;
            if (!is_new_trade(event.code, event.sequential_id)) return;
            Omni::TradeMsg msg;
            msg.product = event.code;
            msg.trade_data.trade_price = event.trade_price;
            msg.trade_data.cum_trade_qty = event.trade_volume;
            msg.trade_data.server_tstamp_ms = to_epoch_ms(event.trade_timestamp);
            event_queue_->enqueue(std::move(msg));
        } else if (payload.find("\"error\"") != std::string::npos) {
            LOG_WARNING(logger_, "Bithumb market stream: {}", payload);
        }
    } catch (const std::exception& e) {
        LOG_WARNING(logger_, "Exception parsing market payload: {}", e.what());
    }
}


void BithumbListener::handle_user_payload(const std::string& payload) {
    try {
        BT::EventClassifier classifier;
        if (glz::read<CLASSIFY_OPTS>(classifier, payload)) return;
        if (classifier.type.empty()) {
            // Keepalive notices ({"status":"UP"}) come every few seconds; an error, such
            // as a rejected subscription, is the only other thing without a type.
            if (payload.find("\"error\"") != std::string::npos) {
                LOG_WARNING(logger_, "Bithumb user stream: {}", payload);
            }
            return;
        }
        LOG_INFO(logger_, "[UserStream] {}", payload);

        if (classifier.type == "myOrder") {
            BT::MyOrderEvent event;
            if (auto ec = glz::read<READ_OPTS>(event, payload)) {
                // A fill we cannot read is a position error, so never drop one quietly.
                LOG_ERROR(logger_, "Unreadable myOrder event: {}", glz::format_error(ec, payload));
                return;
            }
            std::lock_guard<std::mutex> lock(tracker_mutex_);
            for (auto& msg : tracker_.on_event(event)) event_queue_->enqueue(std::move(msg));
        } else if (classifier.type == "myAsset") {
            BT::MyAssetEvent event;
            if (glz::read<READ_OPTS>(event, payload)) return;
            for (const auto& asset : event.assets) {
                Omni::PositionMsg msg;
                msg.product = asset.currency;
                msg.position_data.balance = asset.balance + asset.locked;
                msg.position_data.available_balance = asset.balance;
                event_queue_->enqueue(std::move(msg));
            }
        }
    } catch (const std::exception& e) {
        LOG_WARNING(logger_, "Exception parsing user payload: {}", e.what());
    }
}

} // namespace Omni::Listener::Bithumb
