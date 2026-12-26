#pragma once
#include <memory>
#include <string>
#include <quill/Logger.h>

#include "connection_handlers/rest/bithumb/bithumb_rest_client.hpp"
#include "trader/trader_dtypes.hpp"
#include "trader/order_gateway/order_gateway.hpp"
#include "utils/tick_configs.hpp"
#include "utils/task_runner.hpp"


namespace Omni::Bithumb {

// Bithumb KRW spot order gateway (REST; the venue takes no orders over websocket).
//
// Requests are queued on one worker and leave in the order they were issued, over a
// connection that stays open between them. The trader's cid goes out as client_order_id
// and comes back on the myOrder stream, so an order is recognised there even when the
// stream beats the REST reply.
class BithumbOrderGateway : public Omni::OrderGateway::IOrderGateway {
    public:
        BithumbOrderGateway(const Omni::Trader::TraderConfig& config, quill::Logger* logger);
        ~BithumbOrderGateway() override;

        bool place_order(const Omni::OrderGateway::OrderPlaceInfo& info) override;
        // Not supported by the venue; always reported as failed. The trader replaces
        // orders by cancel-then-place.
        bool amend_order(const Omni::OrderGateway::OrderAmendInfo& info) override;
        bool cancel_order(const Omni::OrderGateway::OrderCancelInfo& info) override;
        bool query_order(const Omni::OrderGateway::OrderQueryInfo& info) override;
        void heartbeat(const std::vector<std::string>& products) override;

    private:
        quill::Logger* logger_;
        Omni::TickFunc tick_func_;
        std::unique_ptr<BithumbRestClient> rest_client_;
        Omni::SerialTaskRunner runner_;

        // Queue one request; its outcome is delivered through the response sink.
        bool send(
            const char* what, const char* method, const char* path, Params params, uint64_t cid
        );
        // Report a request that never left as a failed response, so the trader does not
        // wait on a reply that is not coming.
        bool report_not_sent(uint64_t cid, const char* what, const std::string& reason);
};

} // namespace Omni::Bithumb
