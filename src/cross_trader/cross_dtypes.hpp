#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

#include "config_handlers/json_config.hpp"

// Configuration of the cross-venue trader: post-only quotes on the maker venue (Binance
// USD-M perp), every fill hedged at once as a taker on the other (Bithumb KRW spot).

namespace Omni::Cross {

// The two legs. Everything that arrives is tagged with the one it came from.
enum class Leg { maker, taker };

struct PairParams {
    std::string maker_product = "BTCUSDC";
    std::string taker_product = "KRW-BTC";
    std::string coin = "BTC";              // taker venue's asset for the coin
    std::string maker_quote_asset = "USDC";

    double unit_krw = 0.0;                 // one position unit; rounded to the maker's lot
    // Range of the perp position, in units, and the point it is traded around. Spot cannot
    // be sold short, so the perp never goes above zero.
    //   one-sided (-1, 0, 0):   starts flat, only ever short perp / long spot
    //   two-sided (-2, 0, -1):  holds one hedged unit of coins, trades one unit either way
    double min_units = -1.0;
    double max_units = 0.0;
    double center_units = 0.0;

    // Same meaning as in binance-research/xvbt: enter `x_bp` past the fair premium, leave
    // `e_bp` past it the other way (negative = beyond fair), fair = EWMA of the premium.
    double x_bp = 8.0;
    double e_bp = -6.0;
    double half_life_sec = 60.0;

    void parse_json(const nlohmann::json& pair);
};

struct CrossParams {
    std::vector<PairParams> pairs;

    // Taker fee as charged at the fill, and the part the venue gives back later. The
    // strategy is judged on the net of the two; the cash account is hit by the first.
    double taker_fee_bp = 25.0;
    double taker_rebate_bp = 25.0;
    // What the venue sets aside for the fee when it takes a buy. Bithumb holds its default
    // rate and charges the discounted one, so cash has to cover the higher of the two.
    double taker_reserve_fee_bp = 25.0;
    // Taker turnover the rebate covers in all (0 = no limit). Trading stops there, because
    // past it every hedge costs the full fee.
    double rebate_volume_cap_krw = 0.0;
    double maker_fee_bp = 0.0;             // dry run only; live uses the fee on each fill

    double requote_bp = 0.5;               // move a quote only when it is this far off
    long min_requote_ms = 100;             // per side

    void parse_json(const nlohmann::json& doc);
};

struct CrossConfig {
    std::string name = "0";
    std::string mode = "dry";              // dry: live prices, no order leaves the process
    std::string domain_type = "real";
    std::string maker_exchange = "binance";
    std::string taker_exchange = "bithumb";
    std::string maker_listener_address = "127.0.0.1";
    unsigned short maker_listener_port = 8888;
    std::string taker_listener_address = "127.0.0.1";
    unsigned short taker_listener_port = 8890;

    // --- Limits -----------------------------------------------------------------
    double max_daily_loss_krw = 0.0;       // net of the expected rebate; 0 = off
    double max_prepaid_fee_krw = 0.0;      // fees paid this month awaiting rebate; 0 = off
    double hedge_slippage_bp = 50.0;       // how far through the touch a hedge may trade
    long max_unhedged_ms = 3000;           // then stop quoting until hedged
    long hedge_unwind_ms = 10000;          // hedges refused for this long: undo on the maker
    long maker_stale_ms = 2000;            // no book update for this long: pull quotes
    long taker_stale_ms = 5000;
    int max_requests_per_10s = 100;        // of the 300 the venue allows the whole account
    // Take over a perp position or coins found on the accounts that this trader has no
    // record of. Off: refuse to start on them.
    bool adopt_position = false;
    bool flatten_on_shutdown = false;      // a hedged position is safe to leave on
    long shutdown_timeout_ms = 15000;

    // --- Dry run ----------------------------------------------------------------
    long paper_maker_order_ms = 30;        // order sent -> live at the venue
    long paper_maker_notice_ms = 30;       // fill -> we know
    long paper_taker_order_ms = 20;        // hedge sent -> executed
    double paper_krw = 1000000.0;

    // --- Files; `name` and `mode` become directory levels, so a dry run and a live one
    // never share a position record ---
    std::string state_path = "logs/cross/state.json";      // survives a restart
    std::string status_path = "logs/cross/status.json";    // for monitoring
    std::string fill_save_path = "logs/cross/fills";
    std::string hedge_save_path = "logs/cross/hedges";
    std::string log_path = "logs/cross/cross_trader.log";
    long timezone_minute_offset = 540;     // decides when a trading day and month begin

    bool is_live() const { return mode == "live"; }
    void parse_json(const nlohmann::json& doc);
};

// One maker fill, and one finished hedge order; written to csv.
struct FillRecord {
    int64_t ts = 0;
    std::string product;
    bool is_bid = false;
    double price = 0.0, qty = 0.0;
    double mu_bp = 0.0;                    // fair premium when it filled
    double perp = 0.0, coin = 0.0;         // positions after it
    bool is_maker = true;
    double fee = 0.0;
};
struct FillCsvSchema {
    static constexpr char const* header =
        "local_tstamp,product,side,price,qty,mu_bp,perp,coin,is_maker,fee";
    static constexpr char const* format = "{},{},{},{},{},{},{},{},{},{}";
};

struct HedgeRecord {
    int64_t ts = 0;
    std::string product;
    bool is_bid = false;
    double qty = 0.0, filled = 0.0, vwap = 0.0;
    double touch_at_fill = 0.0;            // taker touch when the maker fill was seen
    double maker_price = 0.0;              // average of the fills it covers
    double edge_bp = 0.0;                  // locked in against fair, before fees
    double slippage_bp = 0.0;              // vwap against touch_at_fill, positive = worse
    double decide_us = 0.0;                // fill seen -> hedge handed to the gateway
    double reply_ms = 0.0, done_ms = 0.0;  // from there to the reply / to the last fill
};
struct HedgeCsvSchema {
    static constexpr char const* header =
        "local_tstamp,product,side,qty,filled,vwap,touch_at_fill,maker_price,edge_bp,"
        "slippage_bp,decide_us,reply_ms,done_ms";
    static constexpr char const* format = "{},{},{},{},{},{},{},{},{},{},{},{},{}";
};

} // namespace Omni::Cross
