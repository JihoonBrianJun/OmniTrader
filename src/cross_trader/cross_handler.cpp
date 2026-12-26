#include <exception>
#include <stdexcept>
#include <fmt/core.h>
#include <quill/LogMacros.h>

#include "cross_trader/cross_handler.hpp"
#include "trader/order_gateway/binance/order_gateway.hpp"
#include "trader/order_gateway/bithumb/order_gateway.hpp"
#include "trader/trader_dtypes.hpp"
#include "utils/datetime.hpp"


namespace Omni::Cross {

template<class... Ts> struct overloaded : Ts... { using Ts::operator()...; };
template<class... Ts> overloaded(Ts...) -> overloaded<Ts...>;

namespace OG = Omni::OrderGateway;

static constexpr int64_t SEC = 1000000000;
static constexpr int64_t STATUS_INTERVAL = 1 * SEC;
// Well inside both what it renews (Binance's 30 s cancel countdown) and what it prevents
// (Bithumb closing a connection idle for a minute).
static constexpr int64_t HEARTBEAT_INTERVAL = 10 * SEC;


CrossHandler::CrossHandler(
    const CrossConfig& config, const CrossParams& params, quill::Logger* logger
)
:   config_(config),
    params_(params),
    logger_(logger),
    maker_queue_(queue_, Leg::maker),
    taker_queue_(queue_, Leg::taker),
    started_ns_(get_curr_tstamp_ns())
{
    PersistentState state;
    if (state.load(config_.state_path)) {
        LOG_INFO(logger_, "Position record loaded from {}", config_.state_path);
    }
    create_gateways();

    const auto date = local_date(started_ns_, config_.timezone_minute_offset);
    fill_csv_ = std::make_unique<Omni::Logger::CsvLogger<FillCsvSchema>>(
        "cross_fills", fmt::format("{}/{}.csv", config_.fill_save_path, date)
    );
    hedge_csv_ = std::make_unique<Omni::Logger::CsvLogger<HedgeCsvSchema>>(
        "cross_hedges", fmt::format("{}/{}.csv", config_.hedge_save_path, date)
    );
    CrossEngine::Hooks hooks{
        // A listener answers every subscription with a fresh account snapshot.
        .request_user_state = [this](Leg leg) {
            auto& feed = leg == Leg::maker ? maker_feed_ : taker_feed_;
            if (feed && feed->connected()) {
                feed->subscribe(
                    products(leg).front(),
                    leg == Leg::maker ? Omni::Category::futures : Omni::Category::spot
                );
            }
        },
        .on_fill = [this](const FillRecord& r) {
            fill_csv_->write_log(
                r.ts, r.product, r.is_bid ? "buy" : "sell", r.price, r.qty, r.mu_bp, r.perp,
                r.coin, r.is_maker, r.fee
            );
        },
        .on_hedge = [this](const HedgeRecord& r) {
            hedge_csv_->write_log(
                r.ts, r.product, r.is_bid ? "buy" : "sell", r.qty, r.filled, r.vwap,
                r.touch_at_fill, r.maker_price, r.edge_bp, r.slippage_bp, r.decide_us,
                r.reply_ms, r.done_ms
            );
        }
    };
    engine_ = std::make_unique<CrossEngine>(
        config_, params_, std::move(state), maker_gateway_, taker_gateway_, std::move(hooks),
        logger_
    );

    maker_feed_ = std::make_unique<FeedClient>(
        logger_, &maker_queue_, config_.maker_listener_address, config_.maker_listener_port
    );
    taker_feed_ = std::make_unique<FeedClient>(
        logger_, &taker_queue_, config_.taker_listener_address, config_.taker_listener_port
    );
    maker_feed_->start();
    taker_feed_->start();
}


CrossHandler::~CrossHandler() {
    // The gateways first: they deliver into the queue from threads of their own.
    live_maker_.reset();
    live_taker_.reset();
    if (maker_feed_) maker_feed_->stop();
    if (taker_feed_) taker_feed_->stop();
}


std::vector<std::string> CrossHandler::products(Leg leg) const {
    std::vector<std::string> out;
    for (const auto& pair : params_.pairs) {
        out.push_back(leg == Leg::maker ? pair.maker_product : pair.taker_product);
    }
    return out;
}


void CrossHandler::create_gateways() {
    if (config_.is_live()) {
        auto gateway_config = [&](const std::string& exchange, Leg leg) {
            Omni::Trader::TraderConfig gateway;
            gateway.exchange = exchange;
            gateway.domain_type = config_.domain_type;
            gateway.trade_products = products(leg);
            return gateway;
        };
        live_maker_ = std::make_unique<Omni::Binance::BinanceOrderGateway>(
            gateway_config(config_.maker_exchange, Leg::maker), logger_
        );
        live_taker_ = std::make_unique<Omni::Bithumb::BithumbOrderGateway>(
            gateway_config(config_.taker_exchange, Leg::taker), logger_
        );
        live_maker_->set_response_sink([this](const OG::OrderResponse& response) {
            maker_queue_.enqueue(response);
        });
        live_taker_->set_response_sink([this](const OG::OrderResponse& response) {
            taker_queue_.enqueue(response);
        });
        maker_gateway_ = live_maker_.get();
        taker_gateway_ = live_taker_.get();
        return;
    }

    auto create_paper = [this](Leg leg, long order_ms, long notice_ms) {
        auto paper = std::make_unique<PaperVenue>(
            order_ms, notice_ms, [this, leg](const Omni::ExecutionMsg& msg) {
                paper_events_.push_back({leg, Omni::MarketDataResponse{
                    .feed = Omni::MarketDataResponse::Execution, .product = msg.product,
                    .data = msg.execution_data
                }});
            }
        );
        paper->set_response_sink([this, leg](const OG::OrderResponse& response) {
            paper_events_.push_back({leg, response});
        });
        return paper;
    };
    paper_maker_ = create_paper(
        Leg::maker, config_.paper_maker_order_ms, config_.paper_maker_notice_ms
    );
    paper_taker_ = create_paper(Leg::taker, config_.paper_taker_order_ms, 0);
    maker_gateway_ = paper_maker_.get();
    taker_gateway_ = paper_taker_.get();
}


void CrossHandler::subscribe(Leg leg) {
    auto& feed = leg == Leg::maker ? maker_feed_ : taker_feed_;
    std::vector<std::string> assets;
    for (const auto& pair : params_.pairs) {
        assets.push_back(leg == Leg::maker ? pair.maker_quote_asset : pair.coin);
    }
    if (leg == Leg::taker) assets.push_back("KRW");
    for (const auto& asset : assets) feed->subscribe(asset, Omni::Category::asset);
    for (const auto& product : products(leg)) {
        feed->subscribe(
            product, leg == Leg::maker ? Omni::Category::futures : Omni::Category::spot
        );
    }
}


void CrossHandler::handle(const Task& task) {
    const auto now_ns = get_curr_tstamp_ns();
    std::visit(overloaded{
        [&](const Omni::ListenerStatusUpdate& update) {
            if (update.connected) subscribe(task.leg);
            engine_->on_link(task.leg, update.connected, now_ns);
        },
        [&](const Omni::ListenerSubscribeUpdate&) {},
        [&](const Omni::MarketDataResponse& data) {
            using Feed = Omni::MarketDataResponse::Feed;
            // The paper venue sees the market first: its orders meet the book as it is.
            if (auto* paper = (task.leg == Leg::maker ? paper_maker_ : paper_taker_).get()) {
                paper->advance(now_ns);
                if (data.feed == Feed::Orderbook) {
                    const auto& book = std::get<Omni::OrderbookData>(data.data);
                    paper->on_book(data.product, book);
                } else if (data.feed == Feed::Trade) {
                    const auto& trade = std::get<Omni::TradeData>(data.data);
                    if (trade.trade_price) paper->on_trade(data.product, *trade.trade_price);
                } else if (data.feed == Feed::Execution) {
                    return;   // the real account's; none of this trader's business
                }
            }
            engine_->on_market_data(task.leg, data, now_ns);
        },
        [&](const OG::OrderResponse& response) {
            engine_->on_response(task.leg, response, now_ns);
        }
    }, task.event);
}


void CrossHandler::drain_paper(int64_t now_ns) {
    if (!paper_maker_) return;
    paper_maker_->advance(now_ns);
    paper_taker_->advance(now_ns);
    while (!paper_events_.empty()) {
        auto task = std::move(paper_events_.front());
        paper_events_.pop_front();
        std::visit(overloaded{
            [&](const Omni::MarketDataResponse& data) {
                engine_->on_market_data(task.leg, data, now_ns);
            },
            [&](const OG::OrderResponse& response) {
                engine_->on_response(task.leg, response, now_ns);
            },
            [](const auto&) {}
        }, task.event);
    }
}


void CrossHandler::run() {
    Task task;
    // One millisecond bounds how late a timeout or a paper fill can be noticed.
    if (queue_.wait_dequeue_timed(task, std::chrono::milliseconds(1))) {
        do {
            handle(task);
            drain_paper(get_curr_tstamp_ns());
        } while (queue_.try_dequeue(task));
    }
    const auto now_ns = get_curr_tstamp_ns();
    drain_paper(now_ns);
    engine_->on_timer(now_ns);
    housekeeping(now_ns);
}


void CrossHandler::housekeeping(int64_t now_ns) {
    if (engine_->take_dirty()) save_state();
    if (now_ns - last_heartbeat_ns_ >= HEARTBEAT_INTERVAL) {
        last_heartbeat_ns_ = now_ns;
        maker_gateway_->heartbeat(products(Leg::maker));
        taker_gateway_->heartbeat(products(Leg::taker));
    }
    if (now_ns - last_status_ns_ >= STATUS_INTERVAL) write_status(now_ns);
}


void CrossHandler::save_state() {
    try {
        engine_->state().save(config_.state_path);
    } catch (const std::exception& e) {
        // Without the record a restart would not know what it holds.
        engine_->halt(fmt::format("cannot write the position record: {}", e.what()));
    }
}


void CrossHandler::write_status(int64_t now_ns, bool is_final) {
    last_status_ns_ = now_ns;
    try {
        auto status = engine_->status(now_ns);
        status["started_ms"] = started_ns_ / 1000000;
        if (is_final) status["state"] = "stopped";
        write_atomically(config_.status_path, status.dump(1));
    } catch (const std::exception& e) {
        LOG_WARNING(logger_, "Cannot write the status file: {}", e.what());
    }
}


bool CrossHandler::shutdown() {
    engine_->begin_shutdown(get_curr_tstamp_ns());
    const auto deadline = get_curr_tstamp_ns() + config_.shutdown_timeout_ms * 1000000;
    while (!engine_->finished() && get_curr_tstamp_ns() < deadline) run();
    const bool is_clean = engine_->finished();
    save_state();
    write_status(get_curr_tstamp_ns(), true);
    if (is_clean) LOG_INFO(logger_, "[Shutdown] clean");
    else LOG_ERROR(logger_, "[Shutdown] TIMED OUT; check both venues for orders and exposure");
    return is_clean;
}

} // namespace Omni::Cross
