#include <algorithm>
#include "order_tracker.hpp"


namespace Omni::Bithumb {

// Below the venue's 8-decimal quantity step, above double rounding error.
static constexpr double QTY_EPSILON = 1e-9;
static constexpr size_t MAX_FINISHED_ORDERS = 20000;


static Omni::ExecutionMsg make_msg(
    const std::string& product, const std::string& order_no,
    const std::string& client_order_id, bool is_bid, double order_price
) {
    Omni::ExecutionMsg msg;
    msg.product = product;
    auto& d = msg.execution_data;
    d.order_no = order_no;
    d.client_order_id = client_order_id;
    d.is_bid = is_bid;
    d.order_price = order_price;
    // Spot has no position to query, so the trader keeps its own from the fills.
    d.update_position_on_fill = true;
    return msg;
}

static Omni::ExecutionMsg accepted(Omni::ExecutionMsg msg, double open_qty) {
    auto& d = msg.execution_data;
    d.is_accept_data = true;
    d.is_place = true;
    d.is_accepted = true;
    d.order_qty = open_qty;
    return msg;
}

static Omni::ExecutionMsg filled(Omni::ExecutionMsg msg, double price, double qty) {
    auto& d = msg.execution_data;
    d.is_executed = true;
    d.execute_price = price;
    d.execute_qty = qty;
    return msg;
}

// The order is no longer working, for whatever reason. Sent for a completed order as
// well as a cancelled one; the trader has normally dropped the former by then.
static Omni::ExecutionMsg closed(Omni::ExecutionMsg msg) {
    auto& d = msg.execution_data;
    d.is_accept_data = true;
    d.is_cancel = true;
    d.original_order_no = d.order_no;
    return msg;
}


void OrderTracker::finish(const std::string& order_no, Order& order) {
    if (order.finished) return;
    order.finished = true;
    finished_.push_back(order_no);
    if (finished_.size() > MAX_FINISHED_ORDERS) {
        auto it = orders_.find(finished_.front());
        if (it != orders_.end()) {
            forgotten_before_ms_ = std::max(forgotten_before_ms_, it->second.created_at_ms + 1);
            orders_.erase(it);
        }
        finished_.pop_front();
    }
}


std::vector<std::string> OrderTracker::live_orders() const {
    std::vector<std::string> live;
    for (const auto& [order_no, order] : orders_) {
        if (!order.finished) live.push_back(order_no);
    }
    return live;
}


std::vector<Omni::ExecutionMsg> OrderTracker::on_event(const MyOrderEvent& event) {
    std::vector<Omni::ExecutionMsg> out;
    if (event.order_id.empty()) return out;

    const double order_qty = event.order_quantity.value_or(0.0);
    const double fill_qty = event.trade_quantity.value_or(0.0);
    const auto msg = make_msg(
        event.code, event.order_id, event.client_order_id.value_or(""),
        event.side == "buy" || event.side == "bid", event.order_price.value_or(0.0)
    );

    auto [it, is_new] = orders_.try_emplace(event.order_id);
    auto& order = it->second;
    if (is_new) {
        order.created_at_ms = event.order_timestamp.value_or(0);
        // Fills before this one that we were not here for.
        if (is_old(order.created_at_ms)) {
            order.reported_qty = std::max(0.0, event.executed_quantity.value_or(0.0) - fill_qty);
        }
    }

    if (event.state == "wait") {
        if (!order.finished) out.push_back(accepted(msg, order_qty - order.reported_qty));
    } else if (event.state == "trade") {
        double executed = event.executed_quantity.value_or(order.reported_qty + fill_qty);
        double unreported = executed - order.reported_qty;
        if (unreported > QTY_EPSILON) {
            out.push_back(filled(msg, event.trade_price.value_or(0.0), unreported));
            order.reported_qty = executed;
        }
    } else if (event.state == "done" || event.state == "cancel") {
        // A limit order that completed without being cut short filled in full, whether
        // or not every one of its trade events reached us.
        bool filled_in_full = event.state == "done" && event.order_type == "limit"
            && event.cancel_type.value_or("").empty();
        double unreported = order_qty - order.reported_qty;
        if (filled_in_full && !is_new && unreported > QTY_EPSILON) {
            out.push_back(filled(msg, event.order_price.value_or(0.0), unreported));
            order.reported_qty = order_qty;
        }
        if (!order.finished) out.push_back(closed(msg));
        finish(event.order_id, order);
    }
    return out;
}


std::vector<Omni::ExecutionMsg> OrderTracker::on_snapshot(
    const std::vector<OrderSnapshot>& snapshots
) {
    std::vector<Omni::ExecutionMsg> out;
    int64_t newest_ms = 0;

    for (const auto& s : snapshots) {
        newest_ms = std::max(newest_ms, s.created_at_ms);
        const bool is_finished = (s.state == "done" || s.state == "cancel");
        const auto msg = make_msg(s.product, s.order_no, s.client_order_id, s.is_bid, s.price);

        auto [it, is_new] = orders_.try_emplace(s.order_no);
        auto& order = it->second;
        if (is_new) {
            order.created_at_ms = s.created_at_ms;
            if (is_old(s.created_at_ms)) {
                order.reported_qty = s.executed_qty;
                if (is_finished) {
                    finish(s.order_no, order);
                    continue;
                }
            }
        }

        double unreported = s.executed_qty - order.reported_qty;
        if (unreported > QTY_EPSILON) {
            // Only the order's average price is known here, not the missed fill's own.
            double price = s.executed_funds > 0.0 ? s.executed_funds / s.executed_qty : s.price;
            out.push_back(filled(msg, price, unreported));
            order.reported_qty = s.executed_qty;
        }
        if (order.finished) continue;   // the stream got ahead of this snapshot
        if (is_finished) {
            out.push_back(closed(msg));
            finish(s.order_no, order);
        } else if (s.state == "wait") {
            out.push_back(accepted(msg, s.qty - order.reported_qty));
        }
    }

    if (!has_baseline_) {
        has_baseline_ = true;
        forgotten_before_ms_ = std::max(forgotten_before_ms_, newest_ms);
    }
    return out;
}

} // namespace Omni::Bithumb
