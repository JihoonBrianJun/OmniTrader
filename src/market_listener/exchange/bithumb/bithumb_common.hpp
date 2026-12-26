#pragma once
#include <memory>
#include <string>
#include <utility>

#include <fmt/core.h>

#include "config_handlers/config_utils.hpp"
#include "config_handlers/signer.hpp"

// Shared Bithumb helpers: exchange id, endpoint selection and credentials.

namespace Omni::Bithumb {

constexpr char const* EXCHANGE = "bithumb";

// Only KRW markets are supported: the tick schedule in utils/tick_configs.cpp is
// theirs, and the BTC and USDT markets step differently.
constexpr char const* KRW_MARKET_PREFIX = "KRW-";

inline bool is_krw_market(const std::string& product) {
    return product.starts_with(KRW_MARKET_PREFIX);
}

// key is one of: rest, ws_public, ws_private. Bithumb has no test environment, so
// domain/bithumb.json only declares the "real" endpoints.
inline std::pair<bool, std::string> get_endpoint(
    const std::string& key, const std::string& domain_type
) {
    return Omni::Config::get_domain(EXCHANGE, fmt::format("{}_{}", key, domain_type));
}

inline std::shared_ptr<Omni::Config::JwtHs256Signer> make_signer() {
    auto keys = Omni::Config::get_auth_keys(EXCHANGE);
    if (!keys.first || keys.second.key.empty() || keys.second.secret.empty()) return nullptr;
    return std::make_shared<Omni::Config::JwtHs256Signer>(keys.second.key, keys.second.secret);
}

} // namespace Omni::Bithumb
