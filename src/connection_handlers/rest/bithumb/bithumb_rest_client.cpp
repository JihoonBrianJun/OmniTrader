#include <chrono>
#include <cstdio>

#include <fmt/core.h>
#include <nlohmann/json.hpp>
#include <quill/LogMacros.h>

#include "bithumb_rest_client.hpp"


namespace Omni::Bithumb {

// Bithumb sends decimals as strings, and leaves out or nulls the ones that do not
// apply (the price of a market order).
static double number_field(const nlohmann::json& j, const char* key) {
    auto it = j.find(key);
    if (it == j.end() || it->is_null()) return 0.0;
    if (it->is_number()) return it->get<double>();
    auto text = it->get<std::string>();
    return text.empty() ? 0.0 : std::stod(text);
}

static std::string string_field(const nlohmann::json& j, const char* key) {
    auto it = j.find(key);
    return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string{};
}


// "2026-12-23T13:13:42+09:00" -> epoch ms, 0 if it is not of that form.
static int64_t parse_iso8601_ms(const std::string& text) {
    int y, mo, d, h, mi, s, off_h = 0, off_m = 0;
    char sign = '+';
    int n = std::sscanf(
        text.c_str(), "%d-%d-%dT%d:%d:%d%c%d:%d", &y, &mo, &d, &h, &mi, &s, &sign, &off_h, &off_m
    );
    if (n < 6) return 0;
    using namespace std::chrono;
    auto days = sys_days{
        year{y} / month{static_cast<unsigned>(mo)} / day{static_cast<unsigned>(d)}
    };
    auto offset = hours{off_h} + minutes{off_m};
    auto utc = days.time_since_epoch() + hours{h} + minutes{mi} + seconds{s}
        - (sign == '-' ? -offset : offset);
    return duration_cast<milliseconds>(utc).count();
}


static OrderSnapshot parse_order(const nlohmann::json& j) {
    return OrderSnapshot{
        .order_no = j.at("uuid").get<std::string>(),
        .client_order_id = string_field(j, "client_order_id"),
        .product = j.at("market").get<std::string>(),
        .state = j.at("state").get<std::string>(),
        .is_bid = (j.at("side").get<std::string>() == "bid"),
        .price = number_field(j, "price"),
        .qty = number_field(j, "volume"),
        .executed_qty = number_field(j, "executed_volume"),
        .executed_funds = number_field(j, "executed_funds"),
        .created_at_ms = parse_iso8601_ms(string_field(j, "created_at"))
    };
}


ApiError parse_error(const std::string& body) {
    auto j = nlohmann::json::parse(body, nullptr, /*allow_exceptions=*/false);
    if (!j.is_object() || !j.contains("error") || !j["error"].is_object()) return {};
    return {string_field(j["error"], "name"), string_field(j["error"], "message")};
}


BithumbRestClient::BithumbRestClient(
    quill::Logger* logger,
    const std::string& rest_domain,
    std::shared_ptr<Omni::Config::ISigner> signer,
    long timeout_sec
)
:   logger_(logger),
    rest_domain_(rest_domain),
    signer_(std::move(signer)),
    http_(logger)
{
    http_.set_timeout_sec(timeout_sec);
}


Omni::Connection::RestResponse BithumbRestClient::request(
    const std::string& method, const std::string& path, const Params& params
) {
    if (!signer_) return {.success = false, .error_msg = "No Bithumb credentials"};

    std::string query;
    for (const auto& [key, value] : params) {
        if (!query.empty()) query += "&";
        query += key + "=" + value;
    }
    auto url = rest_domain_ + path;

    Omni::Connection::RestResponse response;
    {
        std::lock_guard<std::mutex> lock(http_mutex_);
        // Signed under the lock, so the token's timestamp is taken when the request
        // really goes out rather than when it started waiting its turn.
        std::map<std::string, std::string> headers{
            {"Authorization", "Bearer " + signer_->sign(query)}
        };
        if (method == "POST") {
            nlohmann::ordered_json body = nlohmann::ordered_json::object();
            for (const auto& [key, value] : params) body[key] = value;
            headers["content-type"] = "application/json; charset=utf-8";
            response = http_.post(url, body.dump(), headers);
        } else {
            if (!query.empty()) url += "?" + query;
            response = (method == "DELETE") ? http_.del(url, headers) : http_.get(url, headers);
        }
    }
    response.success = response.success
        && response.status_code >= 200 && response.status_code < 300;
    return response;
}


std::optional<std::string> BithumbRestClient::get_body(
    const std::string& path, const Params& params
) {
    auto response = request("GET", path, params);
    if (!response.success) {
        LOG_WARNING(
            logger_, "Bithumb GET {} failed: {} {} {}",
            path, response.error_msg, response.status_code, response.body
        );
        return std::nullopt;
    }
    return std::move(response.body);
}


std::optional<std::vector<Omni::PositionMsg>> BithumbRestClient::fetch_balances() {
    auto body = get_body("/v1/accounts", {});
    if (!body) return std::nullopt;
    try {
        std::vector<Omni::PositionMsg> balances;
        for (const auto& account : nlohmann::json::parse(*body)) {
            double available = number_field(account, "balance");
            Omni::PositionMsg msg;
            msg.product = account.at("currency").get<std::string>();
            msg.position_data.balance = available + number_field(account, "locked");
            msg.position_data.available_balance = available;
            balances.push_back(std::move(msg));
        }
        return balances;
    } catch (const std::exception& e) {
        LOG_WARNING(logger_, "Failed to parse Bithumb accounts: {}", e.what());
        return std::nullopt;
    }
}


std::optional<std::vector<OrderSnapshot>> BithumbRestClient::fetch_orders(
    const std::string& product, const std::string& state, int page
) {
    auto body = get_body("/v1/orders", {
        {"market", product}, {"state", state}, {"page", std::to_string(page)},
        {"limit", std::to_string(ORDERS_PAGE_SIZE)}, {"order_by", "desc"}
    });
    if (!body) return std::nullopt;
    try {
        std::vector<OrderSnapshot> orders;
        for (const auto& order : nlohmann::json::parse(*body)) orders.push_back(parse_order(order));
        return orders;
    } catch (const std::exception& e) {
        LOG_WARNING(logger_, "Failed to parse Bithumb orders: {}", e.what());
        return std::nullopt;
    }
}


std::optional<OrderSnapshot> BithumbRestClient::fetch_order(const std::string& order_no) {
    auto body = get_body("/v1/order", {{"uuid", order_no}});
    if (!body) return std::nullopt;
    try {
        return parse_order(nlohmann::json::parse(*body));
    } catch (const std::exception& e) {
        LOG_WARNING(logger_, "Failed to parse Bithumb order {}: {}", order_no, e.what());
        return std::nullopt;
    }
}

} // namespace Omni::Bithumb
