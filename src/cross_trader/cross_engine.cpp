#include <algorithm>
#include <cmath>
#include <utility>
#include <fmt/core.h>
#include <quill/LogMacros.h>

#include "cross_trader/cross_engine.hpp"


namespace Omni::Cross {

namespace OG = Omni::OrderGateway;

static constexpr int64_t MS = 1000000;
static constexpr int64_t SEC = 1000 * MS;

static constexpr double QTY_EPSILON = 1e-9;
static constexpr double TAKER_QTY_STEP = 1e-8;
// Bithumb's smallest order. A difference below it cannot be traded away, so it is carried.
static constexpr double TAKER_MIN_KRW = 5000.0;

static constexpr int64_t REPLY_TIMEOUT = 3 * SEC;
static constexpr int64_t HEDGE_QUERY_AFTER = 1 * SEC;
static constexpr int64_t HEDGE_LATE = 1500 * MS;
static constexpr int64_t HEDGE_SETTLE_AFTER = 6 * SEC;
static constexpr int64_t HEDGE_LOST_AFTER = 30 * SEC;
static constexpr int64_t CONFIRM_AFTER = 1 * SEC;
static constexpr int64_t KEEP_ORDERS = 600 * SEC;
static constexpr int MAX_CONSECUTIVE_REJECTS = 5;
static constexpr size_t RECENT = 500;


static double floor_to(double value, double step) {
    return step > 0.0 ? std::floor(value / step + 1e-6) * step : value;
}

static double ceil_to(double value, double step) {
    return step > 0.0 ? std::ceil(value / step - 1e-6) * step : value;
}

static void remember(std::deque<double>& recent, double value) {
    recent.push_back(value);
    if (recent.size() > RECENT) recent.pop_front();
}

static nlohmann::json quantiles(const std::deque<double>& recent) {
    if (recent.empty()) return nullptr;
    std::vector<double> sorted(recent.begin(), recent.end());
    std::sort(sorted.begin(), sorted.end());
    auto at = [&](double q) { return sorted[static_cast<size_t>(q * (sorted.size() - 1) + 0.5)]; };
    return {{"p50", at(0.5)}, {"p95", at(0.95)}, {"max", sorted.back()}, {"n", sorted.size()}};
}


void CrossEngine::FairPremium::add(double premium) {
    last = premium;
    value = samples == 0 ? premium : decay * value + (1.0 - decay) * premium;
    ++samples;
}


CrossEngine::CrossEngine(
    const CrossConfig& config, const CrossParams& params, PersistentState state,
    OG::IOrderGateway* maker_gateway, OG::IOrderGateway* taker_gateway,
    Hooks hooks, quill::Logger* logger
)
:   config_(config),
    params_(params),
    state_(std::move(state)),
    maker_gateway_(maker_gateway),
    taker_gateway_(taker_gateway),
    hooks_(std::move(hooks)),
    logger_(logger)
{
    for (const auto& pair_params : params_.pairs) {
        auto& pair = pairs_.emplace_back();
        pair.params = pair_params;
        pair.clean_start = !state_.pairs.contains(pair_params.maker_product);
        pair.ledger = &state_.pairs[pair_params.maker_product];   // map: the address is stable
        pair.fair.decay = std::pow(2.0, -1.0 / pair_params.half_life_sec);
        pair.fair.needed = static_cast<long>(std::ceil(2.0 * pair_params.half_life_sec));
    }
}


uint64_t CrossEngine::reserve_cid(int64_t now_ns) {
    last_cid_ = std::max(last_cid_ + 1, static_cast<uint64_t>(now_ns));
    return last_cid_;
}


CrossEngine::PairState* CrossEngine::find_pair(Leg leg, const std::string& product) {
    for (auto& pair : pairs_) {
        if (product == (leg == Leg::maker ? pair.params.maker_product : pair.params.taker_product)) {
            return &pair;
        }
    }
    return nullptr;
}


void CrossEngine::halt(const std::string& reason) {
    if (!halt_reason_.empty()) return;
    halt_reason_ = reason;
    LOG_ERROR(logger_, "[HALT] {}", reason);
}


// ---- Input ----------------------------------------------------------------------------

void CrossEngine::on_link(Leg leg, bool connected, int64_t now_ns) {
    if (linked_[leg] != connected) {
        LOG_INFO(
            logger_, "{} listener link {}", leg == Leg::maker ? "Maker" : "Taker",
            connected ? "up" : "down"
        );
    }
    linked_[leg] = connected;
    on_timer(now_ns);
}


void CrossEngine::on_market_data(
    Leg leg, const Omni::MarketDataResponse& data, int64_t now_ns
) {
    using Feed = Omni::MarketDataResponse::Feed;
    switch (data.feed) {
        case Feed::Orderbook:
            if (auto* pair = find_pair(leg, data.product)) {
                on_book(*pair, leg, std::get<Omni::OrderbookData>(data.data), now_ns);
            }
            break;
        case Feed::Execution: {
            const auto& execution = std::get<Omni::ExecutionData>(data.data);
            if (leg == Leg::maker) on_maker_execution(execution, now_ns);
            else on_taker_execution(execution, now_ns);
            break;
        }
        case Feed::Position:
            on_position(leg, data.product, std::get<Omni::PositionData>(data.data), now_ns);
            break;
        case Feed::ProductInfo:
            if (auto* pair = find_pair(leg, data.product); pair && leg == Leg::maker) {
                const auto& info = std::get<Omni::ProductInfoData>(data.data);
                pair->tick = info.tick_size.value_or(0.0);
                pair->step = info.lot_size.value_or(0.0);
                pair->min_notional = info.min_notional.value_or(0.0);
                if (pair->tick > 0.0 && pair->step > 0.0) {
                    maker_gateway_->set_product_grid(data.product, pair->tick, pair->step);
                }
            }
            break;
        case Feed::VenueStatus: {
            const auto& status = std::get<Omni::VenueStatusData>(data.data);
            auto [it, is_new] = venue_up_.try_emplace(status.connection, status.opened);
            if (is_new || it->second != status.opened) {
                LOG_INFO(logger_, "{} {}", status.connection, status.opened ? "up" : "down");
            }
            it->second = status.opened;
            break;
        }
        case Feed::Trade:
        case Feed::Error:
            break;
    }
}


void CrossEngine::on_book(
    PairState& pair, Leg leg, const Omni::OrderbookData& book, int64_t now_ns
) {
    auto& touch = leg == Leg::maker ? pair.maker : pair.taker;
    // The maker's best-price and depth streams arrive on their own schedules, and an
    // older message must not take the touch back.
    const auto server_ms = book.server_tstamp_ms.value_or(0);
    if (server_ms > 0 && server_ms < touch.server_ms) return;
    if (book.bid_book.empty() || book.ask_book.empty()) return;
    touch.bid = book.bid_book[0].price.value_or(0.0);
    touch.ask = book.ask_book[0].price.value_or(0.0);
    touch.server_ms = server_ms;
    touch.recv_ns = now_ns;
    if (hedge_need(pair) != 0.0) hedge(pair, now_ns);
    requote(pair, now_ns);
}


void CrossEngine::on_maker_execution(const Omni::ExecutionData& data, int64_t now_ns) {
    uint64_t cid = 0;
    try {
        cid = std::stoull(data.client_order_id);
    } catch (const std::exception&) {
        return;   // not one of ours; its effect shows up in the position report
    }
    auto it = maker_orders_.find(cid);
    if (it == maker_orders_.end()) return;
    auto& order = it->second;
    auto& pair = pairs_[order.pair];
    auto& quote = order.is_bid ? pair.bid : pair.ask;
    const bool is_quote = quote.active && quote.cid == cid;

    // By the running total where the venue gives one, whatever the event: that picks up a
    // fill whose own message never came, and ignores one that comes twice.
    const double qty = data.cum_execute_qty
        ? *data.cum_execute_qty - order.filled
        : data.is_executed ? data.execute_qty.value_or(0.0) : 0.0;
    if (qty > QTY_EPSILON) {
        order.filled += qty;
        if (is_quote) quote.filled = order.filled;
        const double price = data.is_executed ? data.execute_price.value_or(0.0)
            : data.order_price.value_or(pair.maker.mid());
        apply_maker_fill(pair, order.is_bid, price, qty, data, now_ns);
    }

    if (data.is_executed) {
        if (is_quote && data.is_order_filled) quote = Quote{.last_action_ns = quote.last_action_ns};
        requote(pair, now_ns);
    } else if (data.is_cancel || data.is_rejected) {
        if (is_quote) quote = Quote{.last_action_ns = quote.last_action_ns};
    } else if (data.is_place && is_quote) {
        quote.order_no = data.order_no;
    }
}


void CrossEngine::on_taker_execution(const Omni::ExecutionData& data, int64_t now_ns) {
    uint64_t cid = 0;
    try {
        cid = std::stoull(data.client_order_id);
    } catch (const std::exception&) {
    }
    auto it = hedges_.find(cid);
    if (it == hedges_.end() && !data.order_no.empty()) {
        it = std::find_if(hedges_.begin(), hedges_.end(), [&](const auto& entry) {
            return entry.second.order_no == data.order_no;
        });
    }
    if (it == hedges_.end()) return;
    auto& hedge = it->second;
    if (hedge.order_no.empty()) hedge.order_no = data.order_no;

    if (data.is_executed) {
        double qty = data.execute_qty.value_or(0.0);
        hedge.stream_qty += qty;
        hedge.stream_value += qty * data.execute_price.value_or(0.0);
        update_hedge(it->first, hedge, now_ns);
    } else if (data.is_cancel || data.is_rejected) {
        finish_hedge(it->first, hedge, now_ns);
    }
}


void CrossEngine::on_position(
    Leg leg, const std::string& product, const Omni::PositionData& data, int64_t now_ns
) {
    if (!config_.is_live()) return;   // the paper account is not the real one

    if (leg == Leg::maker) {
        if (auto* pair = find_pair(leg, product)) {
            if (!data.balance) return;
            pair->perp_report = data.balance;
            if (pair->synced) check_perp_report(*pair, *data.balance, now_ns);
            return;
        }
        if (data.funding_fee) {
            // Paid on the account, not per product; split it by what each pair held.
            double held = 0.0;
            for (const auto& pair : pairs_) {
                if (pair.params.maker_quote_asset == product) {
                    held += std::abs(pair.ledger->perp) * pair.maker.mid();
                }
            }
            if (held <= 0.0) return;
            for (auto& pair : pairs_) {
                if (pair.params.maker_quote_asset != product) continue;
                pair.ledger->total.funding +=
                    *data.funding_fee * std::abs(pair.ledger->perp) * pair.maker.mid() / held;
            }
            dirty_ = true;
            LOG_INFO(logger_, "[Funding] {} {}", *data.funding_fee, product);
        }
        return;
    }

    if (product == "KRW") {
        if (data.available_balance) krw_available_ = data.available_balance;
        return;
    }
    for (auto& pair : pairs_) {
        if (pair.params.coin != product || !data.balance) continue;
        pair.coin_report = data.balance;
        pair.coin_report_ns = now_ns;
        if (pair.synced) check_coin_report(pair, *data.balance, now_ns);
    }
}


// ---- Agreeing with the venues on what is held -------------------------------------------

void CrossEngine::try_sync(PairState& pair, int64_t now_ns) {
    if (pair.synced || pair.step <= 0.0 || !pair.maker.valid() || !pair.taker.valid()) return;
    if (pair.unit <= 0.0) set_unit(pair);
    if (pair.unit <= 0.0) return;

    if (!config_.is_live()) {
        pair.synced = true;
        return;
    }
    if (!pair.perp_report || !pair.coin_report || !krw_available_) return;

    auto& ledger = *pair.ledger;
    const double perp = *pair.perp_report, coins = *pair.coin_report;
    const auto& name = pair.params.maker_product;

    if (pair.clean_start) {
        // No record. A perp position we did not open is only ours if we are told so.
        if (std::abs(perp) > pair.step / 2 && !config_.adopt_position) {
            halt(fmt::format(
                "{}: the account holds {} and there is no record of it; close it or set "
                "adopt_position", name, perp
            ));
            return;
        }
        ledger.perp = perp;
        ledger.coin = std::clamp(-perp, 0.0, coins);
        ledger.base_coin = coins - ledger.coin;
        ledger.total.cash_maker = -perp * pair.maker.mid();
        ledger.total.cash_taker = -ledger.coin * pair.taker.mid();
    } else {
        // Something may have filled while we were down. Take the perp as the venue has it
        // and let the hedger close the difference, unless it is too big to be ours.
        double perp_gap = perp - ledger.perp;
        double coin_gap = coins - ledger.base_coin - ledger.coin;
        const double limit = 1.5 * pair.unit;
        if ((std::abs(perp_gap) > limit || std::abs(coin_gap) > limit) && !config_.adopt_position) {
            halt(fmt::format(
                "{}: record says perp {} coin {}, the accounts say {} and {}; check them, then "
                "set adopt_position", name, ledger.perp, ledger.coin, perp,
                coins - ledger.base_coin
            ));
            return;
        }
        if (std::abs(perp_gap) > pair.step / 2) {
            LOG_WARNING(logger_, "{}: perp is {}, the record said {}", name, perp, ledger.perp);
            ledger.total.cash_maker -= perp_gap * pair.maker.mid();
            ledger.perp = perp;
        }
        if (std::abs(coin_gap) > TAKER_QTY_STEP) {
            LOG_WARNING(
                logger_, "{}: coins are {}, the record said {}", name,
                coins - ledger.base_coin, ledger.coin
            );
            ledger.total.cash_taker -= coin_gap * pair.taker.mid();
            ledger.coin += coin_gap;
        }
    }
    if (ledger.perp > pair.step / 2) {
        halt(fmt::format("{}: long perp {}; this trader only runs short", name, ledger.perp));
        return;
    }
    pair.synced = true;
    dirty_ = true;
    LOG_INFO(
        logger_, "{}: synced, perp {} coin {} (other coins {}), KRW {}", name, ledger.perp,
        ledger.coin, ledger.base_coin, *krw_available_
    );
    // Whatever an earlier run left resting is not in our books.
    start_cancel_all(pair, now_ns);
    hedge(pair, now_ns);
}


void CrossEngine::check_perp_report(PairState& pair, double reported, int64_t now_ns) {
    auto& ledger = *pair.ledger;
    auto& mismatch = pair.perp_mismatch;
    double gap = reported - ledger.perp;
    if (std::abs(gap) <= pair.step / 2) {
        mismatch = {};
        return;
    }
    // A report can pass a fill on the way here, so one disagreement proves nothing. It has
    // to be repeated by a later report with no fill of ours in between.
    if (!mismatch.pending || mismatch.value != reported || pair.last_fill_ns >= mismatch.first_ns) {
        mismatch = {.pending = true, .value = reported, .first_ns = now_ns, .asked_ns = now_ns};
        return;
    }
    if (now_ns - mismatch.first_ns < CONFIRM_AFTER) return;
    mismatch = {};
    if (std::abs(gap) > 1.5 * pair.unit) {
        halt(fmt::format(
            "{}: the venue reports perp {}, we count {}", pair.params.maker_product, reported,
            ledger.perp
        ));
        return;
    }
    LOG_ERROR(
        logger_, "{}: missed a fill; perp is {}, we counted {}", pair.params.maker_product,
        reported, ledger.perp
    );
    apply_maker_fill(pair, gap > 0.0, pair.maker.mid(), std::abs(gap), {}, now_ns);
}


void CrossEngine::check_coin_report(PairState& pair, double reported, int64_t now_ns) {
    auto& ledger = *pair.ledger;
    auto& mismatch = pair.coin_mismatch;
    for (const auto& [cid, hedge] : hedges_) {
        if (&pairs_[hedge.pair] == &pair && hedge.open) return;   // moving; chase_hedges reads it
    }
    double gap = reported - ledger.base_coin - ledger.coin;
    if (std::abs(gap) * pair.taker.mid() < 100.0) {   // KRW; dust and rounding
        mismatch = {};
        return;
    }
    if (!mismatch.pending || mismatch.value != reported
        || pair.last_hedge_fill_ns >= mismatch.first_ns) {
        mismatch = {.pending = true, .value = reported, .first_ns = now_ns, .asked_ns = now_ns};
        return;
    }
    if (now_ns - mismatch.first_ns < CONFIRM_AFTER) return;
    mismatch = {};
    // Our own fills are recovered by the listener from the order history, so what is left is
    // a deposit, a withdrawal or a manual trade: not ours, and not to be hedged.
    LOG_WARNING(
        logger_, "{}: coin balance moved by {} from outside", pair.params.taker_product, gap
    );
    ledger.base_coin += gap;
    dirty_ = true;
    if (ledger.base_coin < -TAKER_QTY_STEP) {
        halt(fmt::format(
            "{}: the account holds fewer coins than this trader bought", pair.params.taker_product
        ));
    }
}


// ---- Clock ------------------------------------------------------------------------------

void CrossEngine::on_timer(int64_t now_ns) {
    for (auto& pair : pairs_) {
        try_sync(pair, now_ns);
        sample_premium(pair, now_ns);

        for (auto* quote : {&pair.bid, &pair.ask}) {
            if (quote->request != Request::none && now_ns - quote->request_ns > REPLY_TIMEOUT
                && pair.cancel_all_cid == 0 && !pair.cancel_all_wanted) {
                LOG_WARNING(
                    logger_, "{}: no reply to an order request; cancelling everything",
                    pair.params.maker_product
                );
                start_cancel_all(pair, now_ns);
            }
        }
        if (pair.cancel_all_cid != 0 && now_ns - pair.cancel_all_ns > REPLY_TIMEOUT) {
            send_cancel_all(pair, now_ns);   // no answer, or it failed: ask again
        } else if (pair.cancel_all_wanted) {
            start_cancel_all(pair, now_ns);
        }
        if (pair.recheck_ns != 0 && now_ns >= pair.recheck_ns) {
            pair.recheck_ns = 0;
            hooks_.request_user_state(Leg::maker);
        }
        for (auto [mismatch, leg] : {std::pair{&pair.perp_mismatch, Leg::maker},
                                     std::pair{&pair.coin_mismatch, Leg::taker}}) {
            if (mismatch->pending && now_ns - mismatch->asked_ns > CONFIRM_AFTER) {
                mismatch->asked_ns = now_ns;
                hooks_.request_user_state(leg);
            }
        }
    }
    chase_hedges(now_ns);
    for (auto& pair : pairs_) watch_exposure(pair, now_ns);
    roll_day(now_ns);
    check_limits();
    if (!halt_reason_.empty() && halted_ns_ == 0) {
        halted_ns_ = now_ns;
        // Only where we have traded: before the sync nothing resting there is ours.
        for (auto& pair : pairs_) {
            if (pair.synced) start_cancel_all(pair, now_ns);
        }
    }
    for (auto& pair : pairs_) requote(pair, now_ns);

    if (now_ns - last_prune_ns_ > 60 * SEC) {
        last_prune_ns_ = now_ns;
        std::erase_if(maker_orders_, [&](const auto& entry) {
            const auto& pair = pairs_[entry.second.pair];
            return now_ns - entry.second.placed_ns > KEEP_ORDERS
                && pair.bid.cid != entry.first && pair.ask.cid != entry.first;
        });
        std::erase_if(hedges_, [&](const auto& entry) {
            return !entry.second.open && now_ns - entry.second.sent_ns > KEEP_ORDERS;
        });
        std::erase_if(requests_, [&](const auto& entry) {
            return static_cast<int64_t>(entry.first) < now_ns - KEEP_ORDERS;
        });
    }
}


void CrossEngine::sample_premium(PairState& pair, int64_t now_ns) {
    const int64_t second = now_ns / SEC;
    if (second == pair.last_sample_sec) return;
    pair.last_sample_sec = second;
    if (!pair.maker.valid() || !pair.taker.valid()) return;
    if (now_ns - pair.maker.recv_ns > config_.maker_stale_ms * MS) return;
    if (now_ns - pair.taker.recv_ns > config_.taker_stale_ms * MS) return;
    pair.fair.add(std::log(pair.taker.mid() / pair.maker.mid()));
}


void CrossEngine::set_unit(PairState& pair) {
    double coins = pair.params.unit_krw / pair.taker.mid();
    double unit = std::round(coins / pair.step) * pair.step;
    double value = unit * pair.maker.mid();
    if (unit <= 0.0 || value < pair.min_notional) {
        double least = ceil_to(pair.min_notional / pair.maker.mid(), pair.step);
        halt(fmt::format(
            "{}: a unit of {:.0f} KRW is {} coins, below the venue's minimum order; it needs at "
            "least {} ({:.0f} KRW)", pair.params.maker_product, pair.params.unit_krw, unit,
            least, std::max(least, pair.step) * pair.taker.mid()
        ));
        return;
    }
    pair.unit = unit;
    LOG_INFO(
        logger_, "{}: unit {} coins ({:.0f} KRW)", pair.params.maker_product, unit,
        unit * pair.taker.mid()
    );
}


void CrossEngine::roll_day(int64_t now_ns) {
    for (const auto& pair : pairs_) {
        if (!pair.synced || !pair.fair.ready() || !pair.maker.valid() || !pair.taker.valid()) return;
    }
    const auto today = local_date(now_ns, config_.timezone_minute_offset);
    if (state_.date == today) {
        for (auto& pair : pairs_) {   // a pair added to the config during the day
            if (pair.ledger->fx > 0.0) continue;
            pair.ledger->start_day(std::exp(pair.fair.value), pair.maker.mid(), pair.taker.mid());
            dirty_ = true;
        }
        return;
    }
    if (!state_.date.empty()) {
        DaySummary day{.date = state_.date};
        for (const auto& pair : pairs_) {
            const auto& ledger = *pair.ledger;
            const auto &total = ledger.total, &start = ledger.day_start;
            day.net += ledger.net_pnl(pair.maker.mid(), pair.taker.mid()) - ledger.day_start_net;
            day.cash += ledger.cash_pnl(pair.maker.mid(), pair.taker.mid()) - ledger.day_start_cash;
            day.fee += total.fee_taker - start.fee_taker;
            day.rebate += total.rebate - start.rebate;
            day.funding += (total.funding - start.funding) * ledger.fx;
            day.volume += total.volume_taker - start.volume_taker;
            day.fills += total.fills - start.fills;
        }
        LOG_INFO(logger_, "[Day] {} net {:.0f} KRW, {} fills", day.date, day.net, day.fills);
        state_.days.push_back(day);
    }
    for (auto& pair : pairs_) {
        pair.ledger->start_day(std::exp(pair.fair.value), pair.maker.mid(), pair.taker.mid());
    }
    state_.date = today;
    dirty_ = true;
}


double CrossEngine::day_net() const {
    double net = 0.0;
    for (const auto& pair : pairs_) {
        if (pair.ledger->fx <= 0.0 || !pair.maker.valid() || !pair.taker.valid()) continue;
        net += pair.ledger->net_pnl(pair.maker.mid(), pair.taker.mid()) - pair.ledger->day_start_net;
    }
    return net;
}


double CrossEngine::krw_available() const {
    if (config_.is_live()) return krw_available_.value_or(0.0);
    double paper = config_.paper_krw;
    for (const auto& pair : pairs_) {
        paper += pair.ledger->total.cash_taker - pair.ledger->total.fee_taker;
    }
    return paper;
}


void CrossEngine::check_limits() {
    if (!halt_reason_.empty()) return;
    if (config_.max_daily_loss_krw > 0.0 && day_net() < -config_.max_daily_loss_krw) {
        halt(fmt::format("daily loss limit: {:.0f} KRW", day_net()));
    }
    if (params_.rebate_volume_cap_krw > 0.0
        && state_.rebated_volume >= params_.rebate_volume_cap_krw) {
        halt("the fee rebate's volume cap is used up");
    }
    if (config_.max_prepaid_fee_krw > 0.0 && !state_.date.empty()) {
        auto month = state_.months.find(state_.date.substr(0, 7));
        if (month != state_.months.end() && month->second.rebate > config_.max_prepaid_fee_krw) {
            halt(fmt::format("{:.0f} KRW of fees are waiting for rebate", month->second.rebate));
        }
    }
}


// ---- Quoting ----------------------------------------------------------------------------

std::string CrossEngine::pause_reason(const PairState& pair, int64_t now_ns) const {
    if (!halt_reason_.empty()) return "halted";
    if (shutting_down_) return "shutting down";
    if (!linked_.at(Leg::maker) || !linked_.at(Leg::taker)) return "listener link down";
    for (const auto& [connection, is_up] : venue_up_) {
        // The dry run does not use the account streams.
        if (!is_up && (config_.is_live() || !connection.ends_with("_user"))) {
            return connection + " down";
        }
    }
    if (config_.is_live()) {
        // Fills come over these; never seen up is as bad as down.
        for (const auto& exchange : {config_.maker_exchange, config_.taker_exchange}) {
            if (!venue_up_.contains(exchange + "_user")) return "waiting for " + exchange + "_user";
        }
    }
    if (!pair.synced) return "waiting for account state";
    if (pair.cancel_all_cid != 0 || pair.cancel_all_wanted) return "cancelling";
    if (!pair.maker.valid() || now_ns - pair.maker.recv_ns > config_.maker_stale_ms * MS) {
        return "maker book stale";
    }
    if (!pair.taker.valid() || now_ns - pair.taker.recv_ns > config_.taker_stale_ms * MS) {
        return "taker book stale";
    }
    // The second: until the day's P&L has a starting point.
    if (!pair.fair.ready() || pair.ledger->fx <= 0.0) return "warming up";
    if (pair.perp_mismatch.pending) return "checking the perp position";
    if (pair.unwind_cid != 0) return "unwinding";
    for (const auto& [cid, hedge] : hedges_) {
        if (hedge.open && &pairs_[hedge.pair] == &pair && now_ns - hedge.sent_ns > HEDGE_LATE) {
            return "waiting for a hedge";
        }
    }
    if (pair.exposed_since_ns > 0
        && now_ns - pair.exposed_since_ns > config_.max_unhedged_ms * MS) {
        return "unhedged";
    }
    return "";
}


CrossEngine::Target CrossEngine::target(const PairState& pair, bool is_bid) const {
    const auto& p = pair.params;
    const double perp = pair.ledger->perp;
    const double from_center = perp - p.center_units * pair.unit;
    const double tolerance = pair.step / 2;

    // Opening trades to the end of the range, closing only back to its center.
    double offset_bp, qty;
    if (is_bid) {
        bool is_opening = from_center >= -tolerance;
        offset_bp = is_opening ? p.x_bp : -p.e_bp;
        qty = is_opening ? p.max_units * pair.unit - perp : -from_center;
    } else {
        bool is_opening = from_center <= tolerance;
        offset_bp = is_opening ? -p.x_bp : p.e_bp;
        qty = is_opening ? perp - p.min_units * pair.unit : from_center;
    }
    const double taker_px = is_bid ? pair.taker.bid : pair.taker.ask;
    double price = taker_px * std::exp(-(pair.fair.value + offset_bp * 1e-4));
    if (is_bid) {
        price = floor_to(price, pair.tick);
        if (price >= pair.maker.ask - pair.tick / 2) price = pair.maker.ask - pair.tick;
    } else {
        price = ceil_to(price, pair.tick);
        if (price <= pair.maker.bid + pair.tick / 2) price = pair.maker.bid + pair.tick;
        // Selling the perp means buying coins, fee included, with cash that hedges on
        // their way have not spent yet.
        double krw = krw_available();
        const double coin_cost = pair.taker.ask
            * (1.0 + (std::max(params_.taker_fee_bp, params_.taker_reserve_fee_bp)
                + config_.hedge_slippage_bp) * 1e-4);
        for (const auto& [cid, hedge] : hedges_) {
            if (hedge.open && hedge.is_bid) krw -= hedge.signed_left() * coin_cost;
        }
        qty = std::min(qty, krw / coin_cost);
    }
    qty = floor_to(qty, pair.step);
    // An order that only reduces is exempt from the venue's minimum, and the perp never
    // going above zero makes every bid one of those.
    if (qty < tolerance || (!is_bid && qty * price < pair.min_notional)) return {};
    return {price, qty};
}


void CrossEngine::requote(PairState& pair, int64_t now_ns) {
    pair.pause = pause_reason(pair, now_ns);
    for (bool is_bid : {true, false}) {
        manage(pair, is_bid, pair.pause.empty() ? target(pair, is_bid) : Target{}, now_ns);
    }
}


bool CrossEngine::take_request_budget(int64_t now_ns) {
    while (!request_times_.empty() && now_ns - request_times_.front() > 10 * SEC) {
        request_times_.pop_front();
    }
    return static_cast<int>(request_times_.size()) < config_.max_requests_per_10s;
}


void CrossEngine::manage(
    PairState& pair, bool is_bid, const Target& target, int64_t now_ns
) {
    auto& quote = is_bid ? pair.bid : pair.ask;
    if (quote.request != Request::none || pair.cancel_all_cid != 0 || pair.cancel_all_wanted) return;

    if (quote.active && (target.qty <= 0.0 || quote.must_cancel)) {
        // Not held back by the pace or the budget, except to not repeat a failing one.
        if (quote.request_cid == 0 || now_ns - quote.last_action_ns > 200 * MS
            || !quote.must_cancel) {
            cancel(pair, is_bid, now_ns);
        }
        return;
    }
    if (target.qty <= 0.0) return;
    if (now_ns - quote.last_action_ns < params_.min_requote_ms * MS) return;

    if (!quote.active) {
        if (take_request_budget(now_ns)) place(pair, is_bid, target, now_ns);
        return;
    }
    // The venue counts an order's size with what has filled already.
    const double total = quote.filled + target.qty;
    const bool has_moved = std::abs(target.price - quote.price)
        >= std::max(params_.requote_bp * 1e-4 * target.price, pair.tick) - pair.tick / 4;
    if (!has_moved && std::abs(total - quote.total) < pair.step / 2) return;
    if (quote.order_no.empty() || !take_request_budget(now_ns)) return;

    const auto cid = reserve_cid(now_ns);
    quote.request = Request::amend;
    quote.request_cid = cid;
    quote.request_ns = quote.last_action_ns = now_ns;
    quote.next_price = target.price;
    quote.next_total = total;
    requests_[cid] = quote.cid;
    request_times_.push_back(now_ns);
    maker_gateway_->amend_order({
        .order_no = quote.order_no, .is_bid = is_bid, .price = target.price, .qty = total,
        .product = pair.params.maker_product, .cid = cid
    });
}


void CrossEngine::place(
    PairState& pair, bool is_bid, const Target& target, int64_t now_ns
) {
    auto& quote = is_bid ? pair.bid : pair.ask;
    const auto cid = reserve_cid(now_ns);
    quote = Quote{
        .active = true, .cid = cid, .price = target.price, .total = target.qty,
        .request = Request::place, .request_cid = cid, .request_ns = now_ns,
        .last_action_ns = now_ns
    };
    maker_orders_[cid] = MakerOrder{
        .pair = static_cast<size_t>(&pair - pairs_.data()), .is_bid = is_bid, .placed_ns = now_ns
    };
    request_times_.push_back(now_ns);
    maker_gateway_->place_order({
        .is_limit = true, .is_bid = is_bid, .price = target.price, .qty = target.qty,
        .product = pair.params.maker_product, .cid = cid, .reduce_only = is_bid,
        .time_in_force = OG::TimeInForce::post_only
    });
}


void CrossEngine::cancel(PairState& pair, bool is_bid, int64_t now_ns) {
    auto& quote = is_bid ? pair.bid : pair.ask;
    if (quote.order_no.empty()) {
        start_cancel_all(pair, now_ns);
        return;
    }
    const auto cid = reserve_cid(now_ns);
    quote.request = Request::cancel;
    quote.request_cid = cid;
    quote.request_ns = quote.last_action_ns = now_ns;
    requests_[cid] = quote.cid;
    request_times_.push_back(now_ns);
    maker_gateway_->cancel_order({
        .order_no = quote.order_no, .product = pair.params.maker_product, .cid = cid
    });
}


void CrossEngine::start_cancel_all(PairState& pair, int64_t now_ns) {
    if (pair.cancel_all_cid != 0) return;
    // It travels another road than the orders do and could overtake one still on its way,
    // which would then rest with nobody watching. Wait for that one's reply, or its timeout.
    for (const auto* quote : {&pair.bid, &pair.ask}) {
        if (quote->request == Request::place && now_ns - quote->request_ns <= REPLY_TIMEOUT) {
            pair.cancel_all_wanted = true;
            return;
        }
    }
    send_cancel_all(pair, now_ns);
}


void CrossEngine::send_cancel_all(PairState& pair, int64_t now_ns) {
    pair.cancel_all_wanted = false;
    pair.cancel_all_cid = reserve_cid(now_ns);
    pair.cancel_all_ns = now_ns;
    maker_gateway_->cancel_all(pair.params.maker_product, pair.cancel_all_cid);
}


void CrossEngine::on_response(Leg leg, const OG::OrderResponse& response, int64_t now_ns) {
    if (leg == Leg::taker) {
        auto it = hedges_.find(response.cid);
        if (it == hedges_.end()) return;
        auto& hedge = it->second;
        auto& pair = pairs_[hedge.pair];
        if (response.executed_qty) {   // the answer to a query
            hedge.query_qty = *response.executed_qty;
            hedge.query_value = response.executed_value.value_or(0.0);
            update_hedge(it->first, hedge, now_ns);
            if (response.order_closed || hedge.is_over) close_hedge(it->first, hedge, now_ns);
            return;
        }
        if (response.success) {
            if (!response.order_no.empty()) hedge.order_no = response.order_no;
            if (hedge.reply_ns == 0 && hedge.asked_ns == 0) {
                hedge.reply_ns = now_ns;
                remember(reply_ms_, static_cast<double>(now_ns - hedge.sent_ns) / MS);
            }
            return;
        }
        // Only a query's answer names the order, so this is a failed query, not a refusal.
        if (!response.order_no.empty() || !hedge.open) return;
        if (response.outcome_unknown) {
            LOG_WARNING(logger_, "Hedge {}: no usable reply ({})", it->first, response.msg);
            hedge.asked_ns = now_ns;
            hooks_.request_user_state(Leg::taker);
            return;
        }
        // Refused, so nothing traded.
        ++pair.hedge_failures;
        pair.hedge_error = response.msg;
        if (pair.hedge_failing_since_ns == 0) pair.hedge_failing_since_ns = now_ns;
        pair.hedge_retry_ns = now_ns + std::min(100 << std::min(pair.hedge_failures, 5), 2000) * MS;
        LOG_ERROR(logger_, "Hedge refused ({}): {}", pair.hedge_failures, response.msg);
        hedge.open = false;
        return;
    }

    for (auto& pair : pairs_) {
        if (pair.cancel_all_cid == response.cid) {
            if (!response.success) return;   // on_timer asks again
            pair.cancel_all_cid = 0;
            // Late fills still find their order in maker_orders_.
            pair.bid = Quote{.last_action_ns = now_ns};
            pair.ask = Quote{.last_action_ns = now_ns};
            return;
        }
        if (pair.unwind_cid == response.cid && !response.success) {
            LOG_ERROR(logger_, "Unwind order refused: {}", response.msg);
            pair.unwind_cid = 0;
            return;
        }
    }

    uint64_t order_cid = response.cid;
    if (auto it = requests_.find(response.cid); it != requests_.end()) {
        order_cid = it->second;
        requests_.erase(it);
    }
    auto order = maker_orders_.find(order_cid);
    if (order == maker_orders_.end()) return;
    auto& pair = pairs_[order->second.pair];
    auto& quote = order->second.is_bid ? pair.bid : pair.ask;
    // The stream may have closed this order already, and another taken its place.
    if (!quote.active || quote.cid != order_cid || quote.request_cid != response.cid) return;

    const auto request = quote.request;
    quote.request = Request::none;
    if (response.success) {
        consecutive_rejects_ = 0;
        if (request == Request::place) {
            quote.order_no = response.order_no;
        } else if (request == Request::amend) {
            quote.price = quote.next_price;
            quote.total = quote.next_total;
        } else {
            quote = Quote{.last_action_ns = quote.last_action_ns};
        }
        requote(pair, now_ns);
        return;
    }

    if (response.code == "-5022") {   // post-only would have traded: the price moved first
        ++pair.post_only_rejects;
        quote = Quote{.last_action_ns = now_ns};
    } else if (request == Request::place) {
        LOG_WARNING(logger_, "Order refused: {} {}", response.code, response.msg);
        quote = Quote{.last_action_ns = now_ns};
        if (++consecutive_rejects_ >= MAX_CONSECUTIVE_REJECTS) {
            halt(fmt::format("the maker venue keeps refusing orders: {}", response.msg));
        }
    } else if (response.order_gone) {
        // Filled, most likely. If the fill itself does not turn up, the position tells.
        if (order->second.filled < quote.total - pair.step / 2) pair.recheck_ns = now_ns + SEC / 2;
        quote = Quote{.last_action_ns = quote.last_action_ns};
    } else if (response.code == "-5027") {   // amend to what it already is
        quote.price = quote.next_price;
        quote.total = quote.next_total;
    } else {
        LOG_WARNING(logger_, "Amend or cancel failed: {} {}", response.code, response.msg);
        quote.must_cancel = true;
    }
}


// ---- Fills and hedges -------------------------------------------------------------------

void CrossEngine::apply_maker_fill(
    PairState& pair, bool is_bid, double price, double qty,
    const Omni::ExecutionData& data, int64_t now_ns
) {
    const double sign = is_bid ? 1.0 : -1.0;
    auto& ledger = *pair.ledger;
    const double fee = data.fee.value_or(
        config_.is_live() ? 0.0 : qty * price * params_.maker_fee_bp * 1e-4
    );
    ledger.perp += sign * qty;
    if (pair.step > 0.0) ledger.perp = std::round(ledger.perp / pair.step) * pair.step;
    ledger.total.cash_maker -= sign * qty * price;
    ledger.total.volume_maker += qty * price;
    ++ledger.total.fills;
    if (data.fee_asset.empty() || data.fee_asset == pair.params.maker_quote_asset) {
        ledger.total.fee_maker += fee;
    } else if (fee != 0.0) {
        LOG_WARNING(logger_, "Maker fee of {} {} is not in the P&L", fee, data.fee_asset);
    }
    pair.last_fill_ns = now_ns;
    dirty_ = true;

    auto& open = pair.unhedged;
    if (open.first_ns == 0) {
        open.first_ns = now_ns;
        open.touch = is_bid ? pair.taker.bid : pair.taker.ask;
    }
    open.qty += qty;
    open.value += qty * price;
    open.mu_qty += qty * pair.fair.value;

    const bool is_maker = data.is_maker.value_or(true);
    if (!is_maker && pair.unwind_cid == 0 && !shutting_down_) {
        LOG_WARNING(logger_, "{}: a quote filled as taker", pair.params.maker_product);
    }
    hedge(pair, now_ns);   // before the logging: this is the path that has to be fast

    LOG_INFO(
        logger_, "[Fill] {} {} {} @ {}, perp {}", pair.params.maker_product,
        is_bid ? "buy" : "sell", qty, price, ledger.perp
    );
    hooks_.on_fill({
        .ts = now_ns, .product = pair.params.maker_product, .is_bid = is_bid, .price = price,
        .qty = qty, .mu_bp = pair.fair.value * 1e4, .perp = ledger.perp, .coin = ledger.coin,
        .is_maker = is_maker, .fee = fee
    });
}


double CrossEngine::hedge_need(const PairState& pair) const {
    double need = -(pair.ledger->perp + pair.ledger->coin);
    for (const auto& [cid, hedge] : hedges_) {
        if (hedge.open && &pairs_[hedge.pair] == &pair) need -= hedge.signed_left();
    }
    return std::abs(need) < TAKER_QTY_STEP / 2 ? 0.0 : need;
}


void CrossEngine::hedge(PairState& pair, int64_t now_ns) {
    if (!pair.synced || pair.unwind_cid != 0 || pair.unwound || now_ns < pair.hedge_retry_ns) return;
    if (!pair.taker.valid()) return;
    const double need = hedge_need(pair);
    const bool is_bid = need > 0.0;
    const double touch = is_bid ? pair.taker.ask : pair.taker.bid;
    if (std::abs(need) * touch < TAKER_MIN_KRW) return;
    // On an old book the limit price would be a guess. watch_exposure is counting.
    if (now_ns - pair.taker.recv_ns > config_.taker_stale_ms * MS) return;

    double qty = floor_to(std::abs(need), TAKER_QTY_STEP);
    if (!is_bid) {
        // Only coins that have arrived and are not being sold already.
        double coins = pair.ledger->coin;
        for (const auto& [cid, other] : hedges_) {
            if (other.open && !other.is_bid && &pairs_[other.pair] == &pair) {
                coins += other.signed_left();
            }
        }
        qty = std::min(qty, floor_to(coins, TAKER_QTY_STEP));
    }
    if (qty * touch < TAKER_MIN_KRW) return;

    auto& open = pair.unhedged;
    const auto cid = reserve_cid(now_ns);
    Hedge hedge{
        .pair = static_cast<size_t>(&pair - pairs_.data()), .is_bid = is_bid, .qty = qty,
        .sent_ns = now_ns, .fill_ns = open.first_ns ? open.first_ns : now_ns,
        .touch_at_fill = open.touch > 0.0 ? open.touch : touch,
        .maker_price = open.qty > 0.0 ? open.value / open.qty : 0.0,
        .mu = open.qty > 0.0 ? open.mu_qty / open.qty : pair.fair.value
    };
    open = {};
    hedges_[cid] = hedge;
    taker_gateway_->place_order({
        .is_limit = true, .is_bid = is_bid,
        .price = touch * (1.0 + (is_bid ? 1.0 : -1.0) * config_.hedge_slippage_bp * 1e-4),
        .qty = qty, .product = pair.params.taker_product, .cid = cid,
        .time_in_force = OG::TimeInForce::ioc
    });
}


void CrossEngine::update_hedge(uint64_t cid, Hedge& hedge, int64_t now_ns) {
    const bool use_query = hedge.query_qty > hedge.stream_qty;
    const double qty = use_query ? hedge.query_qty : hedge.stream_qty;
    const double value = use_query ? hedge.query_value : hedge.stream_value;
    const double new_qty = qty - hedge.applied_qty;
    if (new_qty > QTY_EPSILON) {
        const double new_value = value - hedge.applied_value;
        const double sign = hedge.is_bid ? 1.0 : -1.0;
        auto& pair = pairs_[hedge.pair];
        auto& ledger = *pair.ledger;
        const double fee = new_value * params_.taker_fee_bp * 1e-4;
        const double rebate = new_value * params_.taker_rebate_bp * 1e-4;
        ledger.coin += sign * new_qty;
        if (std::abs(ledger.coin) < TAKER_QTY_STEP / 2) ledger.coin = 0.0;
        ledger.total.cash_taker -= sign * new_value;
        ledger.total.fee_taker += fee;
        ledger.total.rebate += rebate;
        ledger.total.volume_taker += new_value;
        auto& month = state_.months[local_date(now_ns, config_.timezone_minute_offset).substr(0, 7)];
        month.volume += new_value;
        month.fee += fee;
        month.rebate += rebate;
        if (params_.taker_rebate_bp > 0.0) state_.rebated_volume += new_value;
        hedge.applied_qty = qty;
        hedge.applied_value = value;
        pair.last_hedge_fill_ns = now_ns;
        pair.hedge_failures = 0;
        pair.hedge_failing_since_ns = 0;
        pair.hedge_error.clear();
        dirty_ = true;
    }
    if (hedge.open && hedge.applied_qty >= hedge.qty - QTY_EPSILON) close_hedge(cid, hedge, now_ns);
}


// The stream says the order is over. If that leaves it short, make sure before trading the
// rest again: one lost message here would buy or sell the same coins twice.
void CrossEngine::finish_hedge(uint64_t cid, Hedge& hedge, int64_t now_ns) {
    if (!hedge.open || hedge.is_over) return;
    if (hedge.applied_qty < hedge.qty - QTY_EPSILON && taker_gateway_->query_order({
            .order_no = hedge.order_no,
            .product = pairs_[hedge.pair].params.taker_product, .cid = cid
        })) {
        hedge.is_over = true;
        hedge.asked_ns = now_ns;
        return;
    }
    close_hedge(cid, hedge, now_ns);
}


void CrossEngine::close_hedge(uint64_t cid, Hedge& hedge, int64_t now_ns) {
    if (!hedge.open) return;
    hedge.open = false;
    auto& pair = pairs_[hedge.pair];
    const double sign = hedge.is_bid ? 1.0 : -1.0;
    HedgeRecord record{
        .ts = now_ns, .product = pair.params.taker_product, .is_bid = hedge.is_bid,
        .qty = hedge.qty, .filled = hedge.applied_qty, .touch_at_fill = hedge.touch_at_fill,
        .maker_price = hedge.maker_price,
        .decide_us = static_cast<double>(hedge.sent_ns - hedge.fill_ns) / 1e3,
        .reply_ms = hedge.reply_ns ? static_cast<double>(hedge.reply_ns - hedge.sent_ns) / MS : 0.0,
        .done_ms = static_cast<double>(now_ns - hedge.sent_ns) / MS
    };
    if (hedge.applied_qty > QTY_EPSILON) {
        auto& total = pair.ledger->total;
        record.vwap = hedge.applied_value / hedge.applied_qty;
        record.slippage_bp = sign * (record.vwap / hedge.touch_at_fill - 1.0) * 1e4;
        if (hedge.maker_price > 0.0) {
            // Bought the perp and sold coins (or the reverse) at a premium that far from fair.
            record.edge_bp =
                -sign * (std::log(record.vwap / hedge.maker_price) - hedge.mu) * 1e4;
            total.edge += record.edge_bp * 1e-4 * hedge.applied_value;
            total.slippage += record.slippage_bp * 1e-4 * hedge.applied_value;
        }
        ++total.hedges;
        remember(hedge_ms_, static_cast<double>(now_ns - hedge.fill_ns) / MS);
        remember(slippage_bp_, record.slippage_bp);
    }
    LOG_INFO(
        logger_, "[Hedge] {} {} {} of {} @ {}, edge {:.1f} bp, slippage {:.1f} bp, {:.0f} ms (cid={})",
        record.product, hedge.is_bid ? "buy" : "sell", record.filled, record.qty, record.vwap,
        record.edge_bp, record.slippage_bp, record.done_ms, cid
    );
    hooks_.on_hedge(record);
    this->hedge(pair, now_ns);   // whatever it left
}


void CrossEngine::chase_hedges(int64_t now_ns) {
    // By key: closing one can add another.
    std::vector<uint64_t> open;
    for (const auto& [cid, hedge] : hedges_) {
        if (hedge.open) open.push_back(cid);
    }
    for (auto cid : open) {
        auto& hedge = hedges_[cid];
        auto& pair = pairs_[hedge.pair];
        const int64_t age = now_ns - hedge.sent_ns;
        if (!hedge.open || age < HEDGE_QUERY_AFTER) continue;

        if (now_ns - hedge.asked_ns > HEDGE_QUERY_AFTER) {
            hedge.asked_ns = now_ns;
            bool is_asked = !hedge.order_no.empty() && taker_gateway_->query_order({
                .order_no = hedge.order_no, .product = pair.params.taker_product, .cid = cid
            });
            // No id to ask by. The snapshot replays the fills of an order the stream missed.
            if (!is_asked) hooks_.request_user_state(Leg::taker);
        }
        // Still nothing about it. The coin balance has the last word, provided nothing else
        // can have moved it: every other open hedge is as lost as this one, and the report is
        // from well after this one was sent and the last one traded. Quoting has been paused
        // meanwhile. Of several lost ones the first takes what it can explain; which of them
        // really traded matters less than the coins being counted right.
        const bool is_quiet = std::none_of(hedges_.begin(), hedges_.end(), [&](const auto& entry) {
            const auto& other = entry.second;
            return other.open && other.pair == hedge.pair
                && (!other.order_no.empty() || now_ns - other.sent_ns <= HEDGE_SETTLE_AFTER);
        });
        const int64_t quiet_since = std::max(hedge.sent_ns, pair.last_hedge_fill_ns);
        if (age > HEDGE_SETTLE_AFTER && hedge.order_no.empty() && is_quiet && pair.coin_report
            && pair.coin_report_ns > quiet_since + HEDGE_SETTLE_AFTER / 2) {
            double moved = *pair.coin_report - pair.ledger->base_coin - pair.ledger->coin;
            double traded = std::clamp(
                (hedge.is_bid ? 1.0 : -1.0) * moved, 0.0, hedge.qty - hedge.applied_qty
            );
            LOG_ERROR(logger_, "Hedge {} settled from the balance: {} traded", cid, traded);
            hedge.query_qty = hedge.applied_qty + traded;
            hedge.query_value = hedge.applied_value + traded * hedge.touch_at_fill;
            update_hedge(cid, hedge, now_ns);
            close_hedge(cid, hedge, now_ns);
        } else if (age > HEDGE_LOST_AFTER) {
            halt(fmt::format(
                "{}: the outcome of a hedge is unknown", pair.params.taker_product
            ));
        }
    }
}


void CrossEngine::watch_exposure(PairState& pair, int64_t now_ns) {
    if (!pair.synced || !pair.taker.valid()) return;
    if (pair.unwind_cid != 0) {
        const double gap = pair.ledger->perp + pair.ledger->coin;
        if (std::abs(gap) < pair.step || now_ns - pair.unwind_ns > REPLY_TIMEOUT) {
            pair.unwind_cid = 0;
            pair.unwound = true;   // no more hedging: the taker venue is the problem
        }
        return;
    }

    const double exposure = pair.ledger->perp + pair.ledger->coin;
    if (std::abs(exposure) * pair.taker.mid() < TAKER_MIN_KRW) {
        pair.exposed_since_ns = 0;
        return;
    }
    if (pair.exposed_since_ns == 0) pair.exposed_since_ns = now_ns;
    if (hedge_need(pair) != 0.0) hedge(pair, now_ns);

    // The taker venue refuses us, or has gone quiet with nothing of ours in flight. Undo
    // the exposure on the maker, which costs its taker fee, and stop. Never while a hedge
    // may still have traded: that would double the position instead of closing it.
    for (const auto& [cid, hedge] : hedges_) {
        if (hedge.open && &pairs_[hedge.pair] == &pair) return;
    }
    // Exposure alone is not failure: under a run of fills there is always some. The last
    // line is for whatever has not been thought of.
    const int64_t patience = config_.hedge_unwind_ms * MS;
    const bool is_refused = pair.hedge_failing_since_ns > 0
        && now_ns - pair.hedge_failing_since_ns >= patience;
    const bool is_silent = now_ns - pair.taker.recv_ns >= patience
        && now_ns - pair.exposed_since_ns >= patience;
    const bool is_stuck = now_ns - pair.exposed_since_ns >= 6 * patience;
    if (pair.unwound || !(is_refused || is_silent || is_stuck)) return;
    const double qty = std::round(std::abs(exposure) / pair.step) * pair.step;
    if (qty < pair.step / 2) return;
    unwind(pair, exposure > 0.0 ? -qty : qty, now_ns);
    halt(fmt::format(
        "{}: could not hedge {} for {} s ({}); undone on the maker", pair.params.taker_product,
        exposure, config_.hedge_unwind_ms / 1000,
        pair.hedge_error.empty() ? "no book" : pair.hedge_error
    ));
}


void CrossEngine::unwind(PairState& pair, double maker_qty, int64_t now_ns) {
    const auto cid = reserve_cid(now_ns);
    const bool is_bid = maker_qty > 0.0;
    pair.unwind_cid = cid;
    pair.unwind_ns = now_ns;
    maker_orders_[cid] = MakerOrder{
        .pair = static_cast<size_t>(&pair - pairs_.data()), .is_bid = is_bid, .placed_ns = now_ns
    };
    maker_gateway_->place_order({
        .is_limit = false, .is_bid = is_bid, .price = 0.0, .qty = std::abs(maker_qty),
        .product = pair.params.maker_product, .cid = cid, .reduce_only = is_bid
    });
}


// ---- Shutdown and reporting -------------------------------------------------------------

void CrossEngine::begin_shutdown(int64_t now_ns) {
    if (shutting_down_) return;
    shutting_down_ = true;
    for (auto& pair : pairs_) {
        if (!pair.synced) continue;
        start_cancel_all(pair, now_ns);
        if (!config_.flatten_on_shutdown || pair.ledger->perp > -pair.step / 2) {
            continue;
        }
        // Buy the perp back at market. The fill comes through as any other and the hedger
        // sells the coins.
        const auto cid = reserve_cid(now_ns);
        maker_orders_[cid] = MakerOrder{
            .pair = static_cast<size_t>(&pair - pairs_.data()), .is_bid = true, .placed_ns = now_ns
        };
        maker_gateway_->place_order({
            .is_limit = false, .is_bid = true, .price = 0.0, .qty = -pair.ledger->perp,
            .product = pair.params.maker_product, .cid = cid, .reduce_only = true
        });
    }
}


bool CrossEngine::finished() const {
    for (const auto& pair : pairs_) {
        if (pair.cancel_all_cid != 0 || pair.cancel_all_wanted) return false;
        if (!pair.synced) continue;
        if (config_.flatten_on_shutdown && pair.ledger->perp < -pair.step / 2) return false;
        if (std::abs(pair.ledger->perp + pair.ledger->coin) * pair.taker.mid() >= TAKER_MIN_KRW) {
            return false;
        }
    }
    return std::none_of(hedges_.begin(), hedges_.end(), [](const auto& entry) {
        return entry.second.open;
    });
}


nlohmann::json CrossEngine::status(int64_t now_ns) const {
    nlohmann::json out;
    out["ts_ms"] = now_ns / MS;
    out["mode"] = config_.mode;
    out["name"] = config_.name;
    out["halt_reason"] = halt_reason_;

    double net = 0.0, cash = 0.0, fee = 0.0, rebate = 0.0, funding = 0.0, volume = 0.0;
    double edge = 0.0, slippage = 0.0;
    int64_t fills = 0;
    bool is_any_quoting = false;
    auto& pairs = out["pairs"] = nlohmann::json::array();
    for (const auto& pair : pairs_) {
        const auto& ledger = *pair.ledger;
        const auto &total = ledger.total, &start = ledger.day_start;
        const bool is_marked = ledger.fx > 0.0 && pair.maker.valid() && pair.taker.valid();
        const double pair_net = is_marked
            ? ledger.net_pnl(pair.maker.mid(), pair.taker.mid()) - ledger.day_start_net : 0.0;
        net += pair_net;
        if (is_marked) {
            cash += ledger.cash_pnl(pair.maker.mid(), pair.taker.mid()) - ledger.day_start_cash;
        }
        fee += total.fee_taker - start.fee_taker;
        rebate += total.rebate - start.rebate;
        funding += (total.funding - start.funding) * ledger.fx;
        volume += total.volume_taker - start.volume_taker;
        edge += total.edge - start.edge;
        slippage += total.slippage - start.slippage;
        fills += total.fills - start.fills;
        is_any_quoting |= pair.pause.empty();

        auto quote = [](const Quote& q) -> nlohmann::json {
            if (!q.active) return nullptr;
            return {{"price", q.price}, {"qty", q.total - q.filled}};
        };
        pairs.push_back({
            {"maker_product", pair.params.maker_product},
            {"taker_product", pair.params.taker_product},
            {"coin", pair.params.coin},
            {"pause", pair.pause},
            {"unit", pair.unit},
            {"perp", ledger.perp},
            {"spot", ledger.coin},
            {"unhedged", ledger.perp + ledger.coin},
            {"maker_mid", pair.maker.valid() ? pair.maker.mid() : 0.0},
            {"taker_mid", pair.taker.valid() ? pair.taker.mid() : 0.0},
            {"spot_krw", ledger.coin * (pair.taker.valid() ? pair.taker.mid() : 0.0)},
            {"premium_bp", pair.fair.samples ? (pair.fair.last - pair.fair.value) * 1e4 : 0.0},
            {"fair_krw_per_usd", pair.fair.samples ? std::exp(pair.fair.value) : 0.0},
            {"bid", quote(pair.bid)},
            {"ask", quote(pair.ask)},
            {"day_net_krw", pair_net},
            {"day_fills", total.fills - start.fills},
            {"post_only_rejects", pair.post_only_rejects},
            {"hedge_failures", pair.hedge_failures},
            {"hedge_error", pair.hedge_error},
            {"maker_age_ms", pair.maker.recv_ns ? (now_ns - pair.maker.recv_ns) / MS : -1},
            {"taker_age_ms", pair.taker.recv_ns ? (now_ns - pair.taker.recv_ns) / MS : -1}
        });
    }
    out["state"] = !halt_reason_.empty() ? "halted"
        : shutting_down_ ? "stopping" : is_any_quoting ? "running" : "paused";
    out["day"] = {
        {"date", state_.date}, {"net_krw", net}, {"cash_krw", cash}, {"fee_krw", fee},
        {"rebate_krw", rebate}, {"funding_krw", funding}, {"volume_krw", volume},
        {"edge_krw", edge}, {"slippage_krw", slippage}, {"fills", fills}
    };
    auto& months = out["months"] = nlohmann::json::object();
    for (const auto& [month, totals] : state_.months) {
        months[month] = {
            {"volume_krw", totals.volume}, {"fee_krw", totals.fee}, {"rebate_krw", totals.rebate}
        };
    }
    auto& days = out["days"] = nlohmann::json::array();
    const size_t first = state_.days.size() > 31 ? state_.days.size() - 31 : 0;
    for (size_t i = first; i < state_.days.size(); ++i) {
        const auto& day = state_.days[i];
        days.push_back({
            {"date", day.date}, {"net_krw", day.net}, {"cash_krw", day.cash},
            {"volume_krw", day.volume}, {"fills", day.fills}
        });
    }
    out["rebate_cap"] = {
        {"used_krw", state_.rebated_volume}, {"cap_krw", params_.rebate_volume_cap_krw}
    };
    out["krw_available"] = krw_available();
    out["hedge_ms"] = quantiles(hedge_ms_);
    out["hedge_reply_ms"] = quantiles(reply_ms_);
    out["hedge_slippage_bp"] = quantiles(slippage_bp_);
    out["links"] = {{"maker", linked_.at(Leg::maker)}, {"taker", linked_.at(Leg::taker)}};
    out["venues"] = venue_up_;
    return out;
}

} // namespace Omni::Cross
