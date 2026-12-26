#include <stdexcept>
#include <fmt/core.h>

#include "cross_trader/cross_dtypes.hpp"


namespace Omni::Cross {

static void require(bool ok, const std::string& what) {
    if (!ok) throw std::runtime_error(what);
}


void PairParams::parse_json(const nlohmann::json& pair) {
    nlohmann::json doc = {{"pair", pair}};
    Omni::Config::JsonSection s(doc, "pair");
    s.get("maker_product", maker_product);
    s.get("taker_product", taker_product);
    s.get("coin", coin);
    s.get("maker_quote_asset", maker_quote_asset);
    s.get("unit_krw", unit_krw);
    s.get("min_units", min_units);
    s.get("max_units", max_units);
    s.get("center_units", center_units);
    s.get("x_bp", x_bp);
    s.get("e_bp", e_bp);
    s.get("half_life_sec", half_life_sec);
    s.done();

    require(unit_krw > 0.0, maker_product + ": unit_krw must be positive");
    require(half_life_sec > 0.0, maker_product + ": half_life_sec must be positive");
    require(x_bp > e_bp && x_bp > 0.0, maker_product + ": need x_bp > 0 and x_bp > e_bp");
    require(max_units <= 0.0, maker_product + ": max_units above 0 would need short spot");
    require(
        min_units < max_units && min_units <= center_units && center_units <= max_units,
        maker_product + ": need min_units <= center_units <= max_units"
    );
}


void CrossParams::parse_json(const nlohmann::json& doc) {
    Omni::Config::JsonSection s(doc, "cross_params");
    std::vector<nlohmann::json> pair_docs;
    s.get("pairs", pair_docs);
    s.get("taker_fee_bp", taker_fee_bp);
    s.get("taker_rebate_bp", taker_rebate_bp);
    s.get("taker_reserve_fee_bp", taker_reserve_fee_bp);
    s.get("rebate_volume_cap_krw", rebate_volume_cap_krw);
    s.get("maker_fee_bp", maker_fee_bp);
    s.get("requote_bp", requote_bp);
    s.get("min_requote_ms", min_requote_ms);
    s.done();

    pairs.clear();
    for (const auto& pair_doc : pair_docs) pairs.emplace_back().parse_json(pair_doc);
    require(!pairs.empty(), "cross_params.pairs is empty");
    for (size_t i = 0; i < pairs.size(); ++i) {
        for (size_t j = 0; j < i; ++j) {
            require(
                pairs[i].maker_product != pairs[j].maker_product
                    && pairs[i].taker_product != pairs[j].taker_product,
                "two pairs share a product; their positions could not be told apart"
            );
        }
    }
    require(taker_rebate_bp <= taker_fee_bp, "taker_rebate_bp is larger than taker_fee_bp");
}


// logs/cross/state.json -> logs/cross/<name>/<mode>/state.json
static std::string instance_path(
    const std::string& path, const std::string& name, const std::string& mode, bool is_file
) {
    return is_file
        ? Omni::Config::named_log_path(Omni::Config::named_log_path(path, name), mode)
        : Omni::Config::named_save_path(Omni::Config::named_save_path(path, name), mode);
}


void CrossConfig::parse_json(const nlohmann::json& doc) {
    Omni::Config::JsonSection s(doc, "cross_config");
    s.get("name", name);
    s.get("mode", mode);
    s.get("domain_type", domain_type);
    s.get("maker_exchange", maker_exchange);
    s.get("taker_exchange", taker_exchange);
    s.get("maker_listener_address", maker_listener_address);
    s.get("maker_listener_port", maker_listener_port);
    s.get("taker_listener_address", taker_listener_address);
    s.get("taker_listener_port", taker_listener_port);
    s.get("max_daily_loss_krw", max_daily_loss_krw);
    s.get("max_prepaid_fee_krw", max_prepaid_fee_krw);
    s.get("hedge_slippage_bp", hedge_slippage_bp);
    s.get("max_unhedged_ms", max_unhedged_ms);
    s.get("hedge_unwind_ms", hedge_unwind_ms);
    s.get("maker_stale_ms", maker_stale_ms);
    s.get("taker_stale_ms", taker_stale_ms);
    s.get("max_requests_per_10s", max_requests_per_10s);
    s.get("adopt_position", adopt_position);
    s.get("flatten_on_shutdown", flatten_on_shutdown);
    s.get("shutdown_timeout_ms", shutdown_timeout_ms);
    s.get("paper_maker_order_ms", paper_maker_order_ms);
    s.get("paper_maker_notice_ms", paper_maker_notice_ms);
    s.get("paper_taker_order_ms", paper_taker_order_ms);
    s.get("paper_krw", paper_krw);
    s.get("state_path", state_path);
    s.get("status_path", status_path);
    s.get("fill_save_path", fill_save_path);
    s.get("hedge_save_path", hedge_save_path);
    s.get("log_path", log_path);
    s.get("timezone_minute_offset", timezone_minute_offset);
    s.done();

    require(mode == "dry" || mode == "live", "cross_config.mode must be \"dry\" or \"live\"");
    require(maker_exchange == "binance", "maker_exchange: only binance is supported");
    require(taker_exchange == "bithumb", "taker_exchange: only bithumb is supported");
    require(!name.empty(), "cross_config.name is empty");
    require(hedge_slippage_bp > 0.0, "hedge_slippage_bp must be positive");

    state_path = instance_path(state_path, name, mode, true);
    status_path = instance_path(status_path, name, mode, true);
    log_path = instance_path(log_path, name, mode, true);
    fill_save_path = instance_path(fill_save_path, name, mode, false);
    hedge_save_path = instance_path(hedge_save_path, name, mode, false);
}

} // namespace Omni::Cross
