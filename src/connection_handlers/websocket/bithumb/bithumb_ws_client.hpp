#pragma once
#include <functional>
#include <map>
#include <string>

#include "connection_handlers/websocket/websocket_client.hpp"


namespace Omni::Bithumb {

// TLS websocket client for Bithumb's public and private streams. Differs from the
// Binance one in what a connection needs to become useful: the streams are chosen by a
// message sent after the socket opens rather than by the URL, and the private endpoint
// authenticates in the handshake headers.
class BithumbWebsocketClient
    : public Omni::Connection::BaseWebsocketClient<Omni::Connection::WsTlsConfig> {
    public:
        using Base = Omni::Connection::BaseWebsocketClient<Omni::Connection::WsTlsConfig>;
        using StatusCb = std::function<void(bool connecting, bool opened)>;
        using MessageCb = std::function<void(const std::string& payload)>;

        // Bithumb drops a connection after ~120 s without traffic, so the ping has to
        // come well inside that: a private stream is silent for as long as the account
        // is.
        BithumbWebsocketClient(
            const std::string& uri, quill::Logger* logger,
            const std::string& subscribe_message,
            StatusCb status_cb, MessageCb message_cb,
            const std::map<std::string, std::string>& handshake_headers = {},
            int ping_interval_sec = 30
        );

    private:
        std::string subscribe_message_;
        StatusCb status_cb_;
        MessageCb message_cb_;

        void notify_websocket_status() override;
        void on_stream_message(Base::message_ptr msg) override;
};

} // namespace Omni::Bithumb
