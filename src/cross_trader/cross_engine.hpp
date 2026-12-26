#pragma once
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <quill/Logger.h>

#include "common/feed_msg_types.hpp"
#include "cross_trader/cross_dtypes.hpp"
#include "cross_trader/ledger.hpp"
#include "trader/order_gateway/order_gateway.hpp"

namespace Omni::Cross {

// The cross-venue strategy: decides quotes, keeps one order per side on the maker venue,
// hedges what fills, and watches its own limits.
//
// Single-threaded and without a clock, a socket or a file of its own. Every call carries
// the time, so the same code runs live, against the paper venue, and over recorded data.
//
// HEDGING works on the position, not on events: what the taker venue has to trade is
// always -(perp + coin) less what is already on its way. However a difference came about
// -- a fill, a hedge that only half filled, a fill found out about late -- the next hedge
// closes it.
class CrossEngine {
    public:
        struct Hooks {
            // Ask a leg's listener for a fresh account snapshot.
            std::function<void(Leg)> request_user_state = [](Leg) {};
            std::function<void(const FillRecord&)> on_fill = [](const FillRecord&) {};
            std::function<void(const HedgeRecord&)> on_hedge = [](const HedgeRecord&) {};
        };

        CrossEngine(
            const CrossConfig& config, const CrossParams& params, PersistentState state,
            Omni::OrderGateway::IOrderGateway* maker_gateway,
            Omni::OrderGateway::IOrderGateway* taker_gateway,
            Hooks hooks, quill::Logger* logger
        );

        void on_link(Leg leg, bool connected, int64_t now_ns);
        void on_market_data(Leg leg, const Omni::MarketDataResponse& data, int64_t now_ns);
        void on_response(Leg leg, const Omni::OrderGateway::OrderResponse& response, int64_t now_ns);
        // Call at least every few milliseconds: samples the premium, chases timeouts, and
        // requotes.
        void on_timer(int64_t now_ns);

        // Pull every quote, let the hedges finish, and close the position if the config
        // says so. Poll finished() while still delivering events.
        void begin_shutdown(int64_t now_ns);
        bool finished() const;

        void halt(const std::string& reason);

        const PersistentState& state() const { return state_; }
        // True once after each change that has to reach the state file.
        bool take_dirty() { return std::exchange(dirty_, false); }
        nlohmann::json status(int64_t now_ns) const;

    private:
        struct Touch {
            double bid = 0.0, ask = 0.0;
            int64_t recv_ns = 0, server_ms = 0;
            bool valid() const { return bid > 0.0 && ask > bid; }
            double mid() const { return 0.5 * (bid + ask); }
        };

        // EWMA of ln(taker mid / maker mid), sampled once a second.
        struct FairPremium {
            double decay = 0.0;
            double value = 0.0;
            double last = 0.0;             // the latest sample
            long samples = 0, needed = 0;
            bool ready() const { return samples >= needed; }
            void add(double premium);
        };

        enum class Request { none, place, amend, cancel };

        // The one order this trader keeps on each side.
        struct Quote {
            bool active = false;
            uint64_t cid = 0;
            std::string order_no;
            double price = 0.0;
            double total = 0.0;            // order size, what has filled included
            double filled = 0.0;
            // One request at a time per order; the next waits for the reply.
            Request request = Request::none;
            uint64_t request_cid = 0;
            int64_t request_ns = 0;
            double next_price = 0.0, next_total = 0.0;
            bool must_cancel = false;      // its state is in doubt
            int64_t last_action_ns = 0;
        };

        // An order we placed on the maker, kept a while after it is gone: its fills can be
        // reported late.
        struct MakerOrder {
            size_t pair = 0;
            bool is_bid = false;
            double filled = 0.0;
            int64_t placed_ns = 0;
        };

        struct Hedge {
            size_t pair = 0;
            bool is_bid = false;
            double qty = 0.0;
            // The stream reports fills one by one, a query the total so far. Both describe
            // the same fills, so what counts is the larger.
            double stream_qty = 0.0, stream_value = 0.0;
            double query_qty = 0.0, query_value = 0.0;
            double applied_qty = 0.0, applied_value = 0.0;
            std::string order_no;
            bool open = true;
            bool is_over = false;          // the venue is done with it; the total is unconfirmed
            int64_t sent_ns = 0, reply_ns = 0, asked_ns = 0;
            // What it covers, for the record.
            int64_t fill_ns = 0;
            double touch_at_fill = 0.0, maker_price = 0.0, mu = 0.0;
            double signed_left() const { return (is_bid ? 1 : -1) * (qty - applied_qty); }
        };

        // Maker fills not yet handed to a hedge.
        struct Unhedged {
            double qty = 0.0, value = 0.0, mu_qty = 0.0;
            double touch = 0.0;
            int64_t first_ns = 0;
        };

        // A venue's report that differs from our own count, until it is confirmed.
        struct Mismatch {
            bool pending = false;
            double value = 0.0;
            int64_t first_ns = 0, asked_ns = 0;
        };

        struct PairState {
            PairParams params;
            PairLedger* ledger = nullptr;  // in state_
            Touch maker, taker;
            FairPremium fair;
            int64_t last_sample_sec = 0;

            double tick = 0.0, step = 0.0, min_notional = 0.0;
            double unit = 0.0;             // coins, on the maker's lot grid

            Quote bid, ask;
            Unhedged unhedged;

            std::optional<double> perp_report, coin_report;   // before the start-up sync
            int64_t coin_report_ns = 0;
            bool synced = false, clean_start = false;
            Mismatch perp_mismatch, coin_mismatch;
            int64_t last_fill_ns = 0, last_hedge_fill_ns = 0;

            bool cancel_all_wanted = false;
            uint64_t cancel_all_cid = 0;   // non-zero while one is out
            int64_t cancel_all_ns = 0;
            int64_t recheck_ns = 0;        // when to ask for the perp position again

            int hedge_failures = 0;
            int64_t hedge_failing_since_ns = 0, hedge_retry_ns = 0;
            std::string hedge_error;
            int64_t exposed_since_ns = 0;
            uint64_t unwind_cid = 0;
            int64_t unwind_ns = 0;
            bool unwound = false;

            std::string pause;             // why it is not quoting; empty when it is
            int post_only_rejects = 0;
        };

        struct Target { double price = 0.0, qty = 0.0; };   // qty 0: no quote

        CrossConfig config_;
        CrossParams params_;
        PersistentState state_;
        Omni::OrderGateway::IOrderGateway* maker_gateway_;
        Omni::OrderGateway::IOrderGateway* taker_gateway_;
        Hooks hooks_;
        quill::Logger* logger_;

        std::vector<PairState> pairs_;
        std::map<uint64_t, MakerOrder> maker_orders_;
        std::map<uint64_t, Hedge> hedges_;
        std::map<uint64_t, uint64_t> requests_;       // amend / cancel request -> order cid
        std::map<Leg, bool> linked_{{Leg::maker, false}, {Leg::taker, false}};
        std::map<std::string, bool> venue_up_;        // the listeners' own sockets
        std::optional<double> krw_available_;

        uint64_t last_cid_ = 0;
        std::deque<int64_t> request_times_;
        int consecutive_rejects_ = 0;
        std::string halt_reason_;
        int64_t halted_ns_ = 0;
        bool shutting_down_ = false;
        bool dirty_ = false;
        int64_t last_prune_ns_ = 0;

        std::deque<double> hedge_ms_, reply_ms_, slippage_bp_;   // recent, for the status

        uint64_t reserve_cid(int64_t now_ns);
        PairState* find_pair(Leg leg, const std::string& product);

        void on_book(PairState& pair, Leg leg, const Omni::OrderbookData& book, int64_t now_ns);
        void on_maker_execution(const Omni::ExecutionData& data, int64_t now_ns);
        void on_taker_execution(const Omni::ExecutionData& data, int64_t now_ns);
        void on_position(Leg leg, const std::string& product, const Omni::PositionData& data, int64_t now_ns);

        // Start-up: agree with both venues on what is held before trading.
        void try_sync(PairState& pair, int64_t now_ns);
        void check_perp_report(PairState& pair, double reported, int64_t now_ns);
        void check_coin_report(PairState& pair, double reported, int64_t now_ns);

        void sample_premium(PairState& pair, int64_t now_ns);
        void roll_day(int64_t now_ns);
        void set_unit(PairState& pair);

        std::string pause_reason(const PairState& pair, int64_t now_ns) const;
        Target target(const PairState& pair, bool is_bid) const;
        void requote(PairState& pair, int64_t now_ns);
        void manage(PairState& pair, bool is_bid, const Target& target, int64_t now_ns);
        void place(PairState& pair, bool is_bid, const Target& target, int64_t now_ns);
        void cancel(PairState& pair, bool is_bid, int64_t now_ns);
        void start_cancel_all(PairState& pair, int64_t now_ns);
        void send_cancel_all(PairState& pair, int64_t now_ns);
        bool take_request_budget(int64_t now_ns);

        void apply_maker_fill(PairState& pair, bool is_bid, double price, double qty,
                              const Omni::ExecutionData& data, int64_t now_ns);
        double hedge_need(const PairState& pair) const;
        void hedge(PairState& pair, int64_t now_ns);
        void update_hedge(uint64_t cid, Hedge& hedge, int64_t now_ns);
        void finish_hedge(uint64_t cid, Hedge& hedge, int64_t now_ns);
        void close_hedge(uint64_t cid, Hedge& hedge, int64_t now_ns);
        void chase_hedges(int64_t now_ns);
        void watch_exposure(PairState& pair, int64_t now_ns);
        void unwind(PairState& pair, double maker_qty, int64_t now_ns);

        void check_limits();
        double day_net() const;
        // Cash free on the taker venue; the dry run keeps its own.
        double krw_available() const;
};

} // namespace Omni::Cross
