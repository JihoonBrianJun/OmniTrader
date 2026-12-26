#pragma once
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/market_msg_types.hpp"
#include "connection_handlers/rest/bithumb/bithumb_rest_client.hpp"
#include "market_listener/exchange/bithumb/market_dtypes.hpp"

namespace Omni::Bithumb {

// Turns the account's order activity into execution events that count every fill
// exactly once.
//
// That guarantee matters more here than on Binance. There is no position to query on a
// spot venue, so the trader's position is the sum of the fills it is told about, and
// one lost or repeated across a reconnect would leave it wrong for the rest of the run.
// So fills are not passed through as they arrive: the tracker remembers how much of
// each order it has already reported, and reports the difference against whichever
// source -- a stream event or a REST snapshot -- knows of more. The two can then
// overlap, arrive late or repeat without double counting, and a snapshot taken after a
// reconnect fills in whatever the stream missed.
//
// Pure bookkeeping: no I/O and no locking, both of which are the owner's.
class OrderTracker {
    public:
        std::vector<Omni::ExecutionMsg> on_event(const MyOrderEvent& event);

        // The first snapshot sets the baseline: fills from before it belong to an
        // earlier run and are not reported. Later ones report what was missed.
        std::vector<Omni::ExecutionMsg> on_snapshot(const std::vector<OrderSnapshot>& orders);

        bool has_baseline() const { return has_baseline_; }
        bool knows(const std::string& order_no) const { return orders_.contains(order_no); }

        // Orders still believed to be working, which a snapshot has to account for.
        std::vector<std::string> live_orders() const;

    private:
        struct Order {
            double reported_qty = 0.0;   // cumulative fill already passed on
            bool finished = false;
            int64_t created_at_ms = 0;
        };

        std::unordered_map<std::string, Order> orders_;
        // Finished orders oldest first, so memory stays bounded over a long session.
        std::deque<std::string> finished_;

        bool has_baseline_ = false;
        // An unknown order created before this is one we have deliberately forgotten or
        // that predates the baseline, so its fills are not news.
        int64_t forgotten_before_ms_ = 0;

        bool is_old(int64_t created_at_ms) const {
            return !has_baseline_ || created_at_ms < forgotten_before_ms_;
        }
        void finish(const std::string& order_no, Order& order);
};

} // namespace Omni::Bithumb
