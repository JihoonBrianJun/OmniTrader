#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

namespace Omni::Cross {

// Running totals of one pair since its record began. Taker amounts are in KRW, maker
// amounts in the maker's quote currency.
struct Totals {
    double cash_taker = 0.0;       // KRW in minus out, before fees
    double cash_maker = 0.0;       // the same for the perp: -signed qty x price
    double fee_taker = 0.0;        // KRW, as charged
    double rebate = 0.0;           // KRW of that expected back
    double fee_maker = 0.0;
    double funding = 0.0;          // positive when received
    double volume_taker = 0.0;     // KRW
    double volume_maker = 0.0;
    double edge = 0.0;             // KRW locked in against fair by the hedges, before fees
    double slippage = 0.0;         // KRW the hedges lost against the touch at the fill
    int64_t fills = 0;
    int64_t hedges = 0;
};

// What one pair holds and what it has made.
//
// The perp and the coins are marked at their own mids and the perp's dollars converted at
// `fx`, the KRW per dollar implied by the pair when the day began. Holding `fx` still for
// the day keeps a move in the Korean premium where it belongs, in the value of the coins.
struct PairLedger {
    double perp = 0.0;             // signed coins, <= 0
    double coin = 0.0;             // coins bought by this trader
    double base_coin = 0.0;        // coins on the account that are not ours to touch
    double fx = 0.0;
    Totals total;
    Totals day_start;
    double day_start_net = 0.0;
    double day_start_cash = 0.0;

    // P&L since the record began, KRW, net of the expected rebate.
    double net_pnl(double maker_mid, double taker_mid) const;
    // The same as if no rebate were coming: what the accounts show today.
    double cash_pnl(double maker_mid, double taker_mid) const {
        return net_pnl(maker_mid, taker_mid) - total.rebate;
    }
    void start_day(double new_fx, double maker_mid, double taker_mid);
};

struct MonthTotals {
    double volume = 0.0;           // taker turnover, KRW
    double fee = 0.0;
    double rebate = 0.0;
};

struct DaySummary {
    std::string date;
    double net = 0.0, cash = 0.0, fee = 0.0, rebate = 0.0, funding = 0.0, volume = 0.0;
    int64_t fills = 0;
};

// Everything that has to survive a restart.
struct PersistentState {
    std::map<std::string, PairLedger> pairs;       // by maker product
    std::map<std::string, MonthTotals> months;     // "2026-12"
    std::vector<DaySummary> days;                  // finished days, oldest first
    double rebated_volume = 0.0;                   // taker turnover counted against the cap
    std::string date;                              // the current trading day

    // False (and *this untouched) if there is no file. Throws if it cannot be read: going
    // on without the position record would be worse than not starting.
    bool load(const std::string& path);
    void save(const std::string& path) const;
};

// Write a file so that a reader sees the old content or the new, never half of it.
void write_atomically(const std::string& path, const std::string& content);

// Local calendar date of an epoch-ns time, "YYYY-MM-DD".
std::string local_date(int64_t ts_ns, long timezone_minute_offset);

} // namespace Omni::Cross
