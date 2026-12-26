#pragma once
#include <deque>
#include <memory>
#include <string>
#include <variant>

#include <quill/Logger.h>
#include <moodycamel/blockingconcurrentqueue.h>

#include "common/feed_msg_types.hpp"
#include "connection_handlers/tcp/market_feed_client.hpp"
#include "cross_trader/cross_dtypes.hpp"
#include "cross_trader/cross_engine.hpp"
#include "cross_trader/paper_venue.hpp"
#include "loggers/csv_logger.hpp"
#include "trader/order_gateway/order_gateway.hpp"

namespace Omni::Cross {

using LegEvent = std::variant<
    Omni::ListenerStatusUpdate, Omni::ListenerSubscribeUpdate, Omni::MarketDataResponse,
    Omni::OrderGateway::OrderResponse
>;

struct Task {
    Leg leg = Leg::maker;
    LegEvent event;
};

// What a MarketFeedClient enqueues to: the shared queue, with the leg written on each task.
class LegQueue {
    public:
        LegQueue(moodycamel::BlockingConcurrentQueue<Task>& queue, Leg leg)
        :   queue_(queue), leg_(leg) {}

        template <typename EventT>
        void enqueue(EventT&& event) {
            queue_.enqueue(Task{leg_, LegEvent(std::forward<EventT>(event))});
        }

    private:
        moodycamel::BlockingConcurrentQueue<Task>& queue_;
        Leg leg_;
};

// Runs a CrossEngine in the world: a link to each venue's listener, the two order gateways
// (or paper venues), the files, and the wall clock. All of it is handled on the caller's
// thread; the links and gateways only enqueue.
class CrossHandler {
    public:
        CrossHandler(
            const CrossConfig& config, const CrossParams& params, quill::Logger* logger
        );
        ~CrossHandler();

        // Handle what has arrived, waiting a moment if nothing has.
        void run();

        // Pull the quotes, finish the hedges (and flatten, if configured), bounded by
        // shutdown_timeout_ms. Returns false if it ended with something left undone.
        bool shutdown();

    private:
        using FeedClient = Omni::Connection::MarketFeedClient<LegEvent, LegQueue>;

        CrossConfig config_;
        CrossParams params_;
        quill::Logger* logger_;

        moodycamel::BlockingConcurrentQueue<Task> queue_;
        LegQueue maker_queue_, taker_queue_;
        // Dry run only. They call back on this thread, so their output waits here rather
        // than going round through the queue.
        std::unique_ptr<PaperVenue> paper_maker_, paper_taker_;
        std::deque<Task> paper_events_;

        std::unique_ptr<Omni::OrderGateway::IOrderGateway> live_maker_, live_taker_;
        Omni::OrderGateway::IOrderGateway* maker_gateway_ = nullptr;
        Omni::OrderGateway::IOrderGateway* taker_gateway_ = nullptr;

        std::unique_ptr<CrossEngine> engine_;
        std::unique_ptr<FeedClient> maker_feed_, taker_feed_;

        std::unique_ptr<Omni::Logger::CsvLogger<FillCsvSchema>> fill_csv_;
        std::unique_ptr<Omni::Logger::CsvLogger<HedgeCsvSchema>> hedge_csv_;

        int64_t started_ns_ = 0, last_status_ns_ = 0, last_heartbeat_ns_ = 0;

        std::vector<std::string> products(Leg leg) const;
        void create_gateways();
        void subscribe(Leg leg);
        void handle(const Task& task);
        void drain_paper(int64_t now_ns);
        void housekeeping(int64_t now_ns);
        void write_status(int64_t now_ns, bool is_final = false);
        void save_state();
};

} // namespace Omni::Cross
