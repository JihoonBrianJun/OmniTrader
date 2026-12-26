#include "bithumb_ws_client.hpp"

namespace Omni::Bithumb {

BithumbWebsocketClient::BithumbWebsocketClient(
    const std::string& uri, quill::Logger* logger,
    const std::string& subscribe_message,
    StatusCb status_cb, MessageCb message_cb,
    const std::map<std::string, std::string>& handshake_headers,
    int ping_interval_sec
)
:   Base(uri, logger, ping_interval_sec),
    subscribe_message_(subscribe_message),
    status_cb_(std::move(status_cb)),
    message_cb_(std::move(message_cb))
{
    handshake_headers_ = handshake_headers;
    set_handlers();
    init_connection(uri);
}


void BithumbWebsocketClient::notify_websocket_status() {
    // Reported as open exactly once per client (from the open handler, on the socket's
    // own thread), and a redial builds a new client -- so this subscribes once per
    // connection, before the owner hears that it is up.
    if (opened_.load() && !subscribe_message_.empty()) {
        websocketpp::lib::error_code ec;
        this->send(
            connection_hdl_, subscribe_message_, websocketpp::frame::opcode::text, ec
        );
        if (ec) LOG_WARNING(logger_, "Bithumb subscribe failed: {}", ec.message());
    }
    if (status_cb_) status_cb_(connecting_.load(), opened_.load());
}


void BithumbWebsocketClient::on_stream_message(Base::message_ptr msg) {
    if (message_cb_) message_cb_(msg->get_payload());
}

} // namespace Omni::Bithumb
