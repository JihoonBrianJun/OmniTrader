#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "common/market_msg_types.hpp"
#include "trader/order_gateway/order_gateway.hpp"

namespace Omni::Cross {

// A stand-in venue for the dry run and for replaying recorded data: an IOrderGateway that
// fills orders against the real market data instead of sending them.
//
// - An order takes effect `order_ms` after it is sent, against the book as it is then.
// - A resting order fills in full when a trade prints strictly through its price. A print
//   at its price does not count, since we cannot know our place in the queue; quotes here
//   sit well away from the touch, so that costs little (binance-research/xvbt README).
// - An IOC or market order walks the visible book. It does not deplete it.
//
// Single-threaded, on the caller's clock: advance() runs whatever has come due.
class PaperVenue : public Omni::OrderGateway::IOrderGateway {
    public:
        using ExecutionSink = std::function<void(const Omni::ExecutionMsg&)>;

        PaperVenue(long order_ms, long notice_ms, ExecutionSink execution_sink);

        void on_book(const std::string& product, const Omni::OrderbookData& book);
        void on_trade(const std::string& product, double price);
        void advance(int64_t now_ns);

        bool place_order(const Omni::OrderGateway::OrderPlaceInfo& info) override;
        bool amend_order(const Omni::OrderGateway::OrderAmendInfo& info) override;
        bool cancel_order(const Omni::OrderGateway::OrderCancelInfo& info) override;
        bool cancel_all(const std::string& product, uint64_t cid) override;

    private:
        struct Order {
            std::string order_no, product;
            uint64_t cid = 0;
            bool is_bid = false, post_only = false;
            double price = 0.0, qty = 0.0;
        };

        const int64_t order_ns_, notice_ns_;
        ExecutionSink execution_sink_;
        int64_t now_ns_ = 0;
        uint64_t last_order_no_ = 0;
        std::map<std::string, Omni::OrderbookData> books_;
        std::map<std::string, Order> resting_;                    // by order_no
        std::multimap<int64_t, std::function<void()>> pending_;   // by due time

        void at(int64_t due_ns, std::function<void()> action);
        void reply(uint64_t cid, bool success, const std::string& order_no,
                   const std::string& code = "", bool order_gone = false);
        void notify(const Order& order, double fill_price, double fill_qty, bool is_done);
        void arrive(const Omni::OrderGateway::OrderPlaceInfo& info);
        void take(const Omni::OrderGateway::OrderPlaceInfo& info, Order order);
        bool crosses(const Order& order) const;
};

} // namespace Omni::Cross
