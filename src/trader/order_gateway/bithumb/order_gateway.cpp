#include <cmath>
#include <stdexcept>
#include <fmt/core.h>
#include <nlohmann/json.hpp>
#include <quill/LogMacros.h>

#include "market_listener/exchange/bithumb/bithumb_common.hpp"
#include "order_gateway.hpp"


namespace Omni::Bithumb {

namespace OG = Omni::OrderGateway;

// Tight, because the trader and its shutdown both wait on the reply; the same bound as
// the KIS gateway.
static constexpr long ORDER_REST_TIMEOUT_SEC = 5;

// How far past the touch a market buy may trade; see place_order.
static constexpr double MARKET_BUY_MAX_SLIPPAGE = 0.01;


// Plain decimal with no trailing zeros. Eight places is the venue's finest quantity
// step and finer than any KRW tick.
static std::string format_decimal(double value) {
    auto text = fmt::format("{:.8f}", value);
    text.erase(text.find_last_not_of('0') + 1);
    if (text.back() == '.') text.pop_back();
    return text;
}


BithumbOrderGateway::BithumbOrderGateway(
    const Omni::Trader::TraderConfig& config, quill::Logger* logger
)
:   logger_(logger),
    tick_func_(Omni::get_tick_func(EXCHANGE)),
    runner_(logger, "bithumb rest order gateway")
{
    // Fail at startup rather than on the first order.
    for (const auto& product : config.trade_products) {
        if (!is_krw_market(product)) {
            throw std::runtime_error(fmt::format(
                "Bithumb: only KRW-* markets are supported, got \"{}\"", product
            ));
        }
    }
    auto rest_domain = get_endpoint("rest", config.domain_type);
    if (!rest_domain.first) {
        throw std::runtime_error(fmt::format(
            "No Bithumb rest endpoint for domain_type \"{}\" (Bithumb has no test environment)",
            config.domain_type
        ));
    }
    auto signer = make_signer();
    if (!signer) {
        throw std::runtime_error(
            "Bithumb order gateway needs API credentials (account/bithumb/auth_keys.json)"
        );
    }
    rest_client_ = std::make_unique<BithumbRestClient>(
        logger_, rest_domain.second, signer, ORDER_REST_TIMEOUT_SEC
    );
}


BithumbOrderGateway::~BithumbOrderGateway() {
    // The queued requests use the members above.
    runner_.drain();
}


bool BithumbOrderGateway::report_not_sent(
    uint64_t cid, const char* what, const std::string& reason
) {
    LOG_WARNING(logger_, "Bithumb {} not sent: {} (cid={})", what, reason, cid);
    OG::OrderResponse response;
    response.cid = cid;
    response.success = false;
    response.msg = reason;
    deliver(response);
    return false;
}


bool BithumbOrderGateway::send(
    const char* what, const char* method, const char* path, Params params, uint64_t cid
) {
    bool queued = runner_.post([this, what, method, path, params = std::move(params), cid]() {
        auto reply = rest_client_->request(method, path, params);

        // No server timestamp: the reply's created_at is in whole seconds, too coarse
        // for the latency measurement that field exists for.
        OG::OrderResponse response;
        response.cid = cid;
        response.success = reply.success;
        if (reply.success) {
            auto body = nlohmann::json::parse(reply.body, nullptr, /*allow_exceptions=*/false);
            if (body.is_object() && body.contains("order_id") && body["order_id"].is_string()) {
                response.order_no = body["order_id"].get<std::string>();
            } else {
                // Accepted all the same. The myOrder stream carries the id too.
                LOG_WARNING(logger_, "Bithumb {} reply has no order_id: {}", what, reply.body);
            }
        } else {
            auto error = parse_error(reply.body);
            // No status means no answer: the request may have been carried out. A 5xx says
            // no more than that either.
            response.outcome_unknown = reply.status_code == 0 || reply.status_code >= 500;
            response.code = error.name;
            response.msg = error.name.empty()
                ? fmt::format("{} {} {}", reply.error_msg, reply.status_code, reply.body)
                : fmt::format("{}: {}", error.name, error.message);
            // Not order_not_ready, which means the order is still being accepted: that
            // one is about to be live, and the trader has to keep it to cancel it.
            response.order_gone = (error.name == "order_not_found");
            LOG_WARNING(logger_, "Bithumb {} failed (cid={}): {}", what, cid, response.msg);
        }
        deliver(response);
    });
    return queued || report_not_sent(cid, what, "request backlog is full");
}


bool BithumbOrderGateway::place_order(const OG::OrderPlaceInfo& info) {
    Params params{
        {"market", info.product},
        {"side", info.is_bid ? "bid" : "ask"}
    };
    if (info.is_limit) {
        auto tick = tick_func_(info.price);
        params.emplace_back("order_type", "limit");
        params.emplace_back("price", format_decimal(std::round(info.price / tick) * tick));
        params.emplace_back("volume", format_decimal(info.qty));
        if (info.time_in_force == OG::TimeInForce::ioc) {
            params.emplace_back("time_in_force", "ioc");
        } else if (info.time_in_force == OG::TimeInForce::post_only) {
            return report_not_sent(info.cid, "place", "post-only is not implemented");
        }
    } else if (!info.is_bid) {
        params.emplace_back("order_type", "market");
        params.emplace_back("volume", format_decimal(info.qty));
    } else {
        // The venue's market buy spends an amount of KRW, so how much coin it returns is
        // up to the fill price. This is only ever used to buy back an exact quantity, so
        // it goes out as an immediate-or-cancel limit priced through the book instead.
        if (info.ref_price <= 0.0) {
            return report_not_sent(info.cid, "place", "market buy needs a reference price");
        }
        double limit = info.ref_price * (1.0 + MARKET_BUY_MAX_SLIPPAGE);
        auto tick = tick_func_(limit);
        params.emplace_back("order_type", "limit");
        params.emplace_back("price", format_decimal(std::ceil(limit / tick) * tick));
        params.emplace_back("volume", format_decimal(info.qty));
        params.emplace_back("time_in_force", "ioc");
    }
    params.emplace_back("client_order_id", std::to_string(info.cid));
    return send("place", "POST", "/v2/orders", std::move(params), info.cid);
}


bool BithumbOrderGateway::amend_order(const OG::OrderAmendInfo& info) {
    return report_not_sent(info.cid, "amend", "Bithumb does not support amending orders");
}


bool BithumbOrderGateway::cancel_order(const OG::OrderCancelInfo& info) {
    return send("cancel", "DELETE", "/v2/order", {{"order_id", info.order_no}}, info.cid);
}


bool BithumbOrderGateway::query_order(const OG::OrderQueryInfo& info) {
    return runner_.post([this, info]() {
        OG::OrderResponse response;
        response.cid = info.cid;
        response.order_no = info.order_no;
        if (auto order = rest_client_->fetch_order(info.order_no)) {
            response.success = true;
            response.executed_qty = order->executed_qty;
            response.executed_value = order->executed_funds;
            response.order_closed = (order->state == "done" || order->state == "cancel");
        }
        deliver(response);
    });
}


void BithumbOrderGateway::heartbeat(const std::vector<std::string>& /*products*/) {
    // The venue drops a connection that has been idle for a minute, and the next order then
    // pays for a new TLS handshake. Any signed request keeps it open. Never queued in front
    // of real work: while an order is in flight the connection is not idle anyway.
    if (runner_.pending() > 0) return;
    runner_.post([this]() { rest_client_->request("GET", "/v1/accounts"); });
}

} // namespace Omni::Bithumb
