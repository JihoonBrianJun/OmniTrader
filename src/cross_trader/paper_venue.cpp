#include <algorithm>
#include <utility>

#include "cross_trader/paper_venue.hpp"


namespace Omni::Cross {

namespace OG = Omni::OrderGateway;


PaperVenue::PaperVenue(long order_ms, long notice_ms, ExecutionSink execution_sink)
:   order_ns_(order_ms * 1000000),
    notice_ns_(notice_ms * 1000000),
    execution_sink_(std::move(execution_sink))
{
}


void PaperVenue::on_book(const std::string& product, const Omni::OrderbookData& book) {
    books_[product] = book;
}


void PaperVenue::on_trade(const std::string& product, double price) {
    for (auto it = resting_.begin(); it != resting_.end();) {
        const auto& order = it->second;
        bool is_through = order.is_bid ? price < order.price : price > order.price;
        if (order.product == product && is_through) {
            notify(order, order.price, order.qty, true);
            it = resting_.erase(it);
        } else {
            ++it;
        }
    }
}


void PaperVenue::advance(int64_t now_ns) {
    // An action may schedule another, so take them one at a time, each at its own time.
    while (!pending_.empty() && pending_.begin()->first <= now_ns) {
        auto it = pending_.begin();
        now_ns_ = std::max(now_ns_, it->first);
        auto action = std::move(it->second);
        pending_.erase(it);
        action();
    }
    now_ns_ = std::max(now_ns_, now_ns);
}


void PaperVenue::at(int64_t due_ns, std::function<void()> action) {
    pending_.emplace(due_ns, std::move(action));
}


void PaperVenue::reply(
    uint64_t cid, bool success, const std::string& order_no, const std::string& code, bool order_gone
) {
    OG::OrderResponse response;
    response.cid = cid;
    response.success = success;
    response.order_no = order_no;
    response.code = code;
    response.msg = code;
    response.order_gone = order_gone;
    at(now_ns_ + order_ns_ / 2, [this, response]() { deliver(response); });
}


void PaperVenue::notify(const Order& order, double fill_price, double fill_qty, bool is_done) {
    Omni::ExecutionMsg msg;
    msg.product = order.product;
    auto& d = msg.execution_data;
    d.order_no = order.order_no;
    d.client_order_id = std::to_string(order.cid);
    d.is_bid = order.is_bid;
    d.order_price = order.price;
    d.update_position_on_fill = false;
    if (fill_qty > 0.0) {
        d.is_executed = true;
        d.execute_price = fill_price;
        d.execute_qty = fill_qty;
        d.is_order_filled = is_done;
        d.is_maker = order.post_only;
        at(now_ns_ + notice_ns_, [this, msg]() { execution_sink_(msg); });
    }
    if (fill_qty <= 0.0 || (is_done && !order.post_only)) {
        // Gone: cancelled, or an immediate order that is over.
        Omni::ExecutionMsg closed = msg;
        closed.execution_data.is_executed = false;
        closed.execution_data.is_accept_data = true;
        closed.execution_data.is_cancel = true;
        at(now_ns_ + notice_ns_, [this, closed]() { execution_sink_(closed); });
    }
}


bool PaperVenue::crosses(const Order& order) const {
    auto it = books_.find(order.product);
    if (it == books_.end()) return true;
    const auto& levels = order.is_bid ? it->second.ask_book : it->second.bid_book;
    if (levels.empty() || !levels[0].price) return false;
    return order.is_bid ? order.price >= *levels[0].price : order.price <= *levels[0].price;
}


void PaperVenue::take(const OG::OrderPlaceInfo& info, Order order) {
    double left = info.qty, value = 0.0;
    const auto& book = books_[info.product];
    for (const auto& level : info.is_bid ? book.ask_book : book.bid_book) {
        double price = level.price.value_or(0.0);
        if (price <= 0.0 || left <= 0.0) break;
        if (info.is_limit && (info.is_bid ? price > info.price : price < info.price)) break;
        double qty = std::min(left, level.qty.value_or(0.0));
        value += qty * price;
        left -= qty;
    }
    double filled = info.qty - left;
    notify(order, filled > 0.0 ? value / filled : 0.0, filled, true);
}


void PaperVenue::arrive(const OG::OrderPlaceInfo& info) {
    Order order{
        .order_no = "P" + std::to_string(++last_order_no_), .product = info.product,
        .cid = info.cid, .is_bid = info.is_bid,
        .post_only = info.is_limit && info.time_in_force != OG::TimeInForce::ioc,
        .price = info.price, .qty = info.qty
    };
    if (order.post_only && crosses(order)) {
        reply(info.cid, false, "", "-5022");
        return;
    }
    reply(info.cid, true, order.order_no);
    if (order.post_only) resting_[order.order_no] = order;
    else take(info, order);
}


bool PaperVenue::place_order(const OG::OrderPlaceInfo& info) {
    at(now_ns_ + order_ns_, [this, info]() { arrive(info); });
    return true;
}


bool PaperVenue::amend_order(const OG::OrderAmendInfo& info) {
    at(now_ns_ + order_ns_, [this, info]() {
        auto it = resting_.find(info.order_no);
        if (it == resting_.end()) return reply(info.cid, false, "", "-2013", true);
        it->second.price = info.price;
        it->second.qty = info.qty;
        // As Binance does: a post-only order amended through the touch is cancelled.
        if (crosses(it->second)) {
            notify(it->second, 0.0, 0.0, true);
            resting_.erase(it);
            return reply(info.cid, false, "", "-5022", true);
        }
        reply(info.cid, true, info.order_no);
    });
    return true;
}


bool PaperVenue::cancel_order(const OG::OrderCancelInfo& info) {
    at(now_ns_ + order_ns_, [this, info]() {
        auto it = resting_.find(info.order_no);
        if (it == resting_.end()) return reply(info.cid, false, "", "-2011", true);
        notify(it->second, 0.0, 0.0, true);
        resting_.erase(it);
        reply(info.cid, true, info.order_no);
    });
    return true;
}


bool PaperVenue::cancel_all(const std::string& product, uint64_t cid) {
    at(now_ns_ + order_ns_, [this, product, cid]() {
        for (auto it = resting_.begin(); it != resting_.end();) {
            if (it->second.product == product) {
                notify(it->second, 0.0, 0.0, true);
                it = resting_.erase(it);
            } else {
                ++it;
            }
        }
        reply(cid, true, "");
    });
    return true;
}

} // namespace Omni::Cross
