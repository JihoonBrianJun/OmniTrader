#pragma once

#include <memory>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include <glaze/glaze.hpp>
#include <quill/Logger.h>
#include <quill/LogMacros.h>
#include <moodycamel/blockingconcurrentqueue.h>
#include <boost/asio.hpp>
#include <boost/asio/steady_timer.hpp>

#include "loggers/csv_logger.hpp"
#include "connection_handlers/tcp/tcp_server.hpp"
#include "market_listener/market_listener_dtypes.hpp"
#include "market_listener/exchange/exchange_listener.hpp"


namespace Omni::Listener {

class MarketListener {
    public:
        MarketListener(const ListenerConfig& config, quill::Logger* logger);
        ~MarketListener();

        // Blocks on one normalized event and processes it (broadcast + log).
        void listen();

    private:
        quill::Logger* logger_;
        ListenerConfig config_;

        moodycamel::BlockingConcurrentQueue<ListenerEvent> event_queue_;

        std::unique_ptr<boost::asio::io_context> tcp_io_context_;
        std::unique_ptr<Connection::TcpServer> tcp_server_;
        std::thread tcp_context_thread_;

        std::unique_ptr<IExchangeListener> adapter_;

        // Drives the adapter's periodic product-info refresh. On its own context and
        // thread so the fetch -- a blocking REST call inside the adapter -- can never
        // sit in front of the broadcast server's work, and so every
        // publish_product_info call is made from one and the same thread.
        std::unique_ptr<boost::asio::io_context> product_info_io_context_;
        std::unique_ptr<boost::asio::steady_timer> product_info_timer_;
        std::thread product_info_thread_;

        std::map<std::string, std::shared_ptr<Logger::CsvLogger<OrderbookCsvSchema>>> orderbook_loggers_;
        std::map<std::string, std::shared_ptr<Logger::CsvLogger<TradeCsvSchema>>> trade_loggers_;

        // Rate-limits the snapshot republished when a client subscribes; see the
        // definition. Guarded because the subscribe hook runs on the TCP server's
        // broadcast worker, not this object's own thread.
        std::mutex user_state_mutex_;
        long last_user_state_publish_ms_ = 0;
        bool should_publish_user_state();

        // Periodic user-state snapshot (--user_state_refresh_sec), on the same context.
        std::unique_ptr<boost::asio::steady_timer> user_state_timer_;
        void schedule_user_state_refresh();

        // Last known state of each adapter socket, replayed to new subscribers. Written on
        // the listen() thread, read on the product-info one.
        std::mutex venue_status_mutex_;
        std::map<std::string, bool> venue_status_;
        void broadcast_venue_status(const std::string& connection, bool opened);

        void start_tcp_server();
        void start_product_info_refresh();
        void schedule_product_info_refresh();

        template<typename T>
        void broadcast_market_data(const T& msg) {
            if (!tcp_server_) return;
            try {
                std::string json_buffer;
                auto ec = glz::write_json(msg, json_buffer);
                if (ec) {
                    LOG_WARNING(logger_, "Failed write_json while broadcasting");
                } else {
                    tcp_server_->broadcast_to_subscribers(msg.product, json_buffer);
                    // LOG_INFO(logger_, "{}", json_buffer);
                }
            } catch (const std::exception& e) {
                LOG_WARNING(logger_, "Exception while broadcasting: {}", e.what());
            }
        }

        Logger::CsvLogger<OrderbookCsvSchema>* get_orderbook_logger(const std::string& product);
        Logger::CsvLogger<TradeCsvSchema>* get_trade_logger(const std::string& product);
        void log_orderbook_data(const OrderbookMsg& msg);
        void log_trade_data(const TradeMsg& msg);
};

// Factory: build the adapter for the configured exchange. Defined in the .cpp so
// the per-exchange headers are only pulled in there.
std::unique_ptr<IExchangeListener> create_exchange_listener(
    const ListenerConfig& config,
    quill::Logger* logger,
    moodycamel::BlockingConcurrentQueue<ListenerEvent>* queue
);

} // namespace Omni::Listener
