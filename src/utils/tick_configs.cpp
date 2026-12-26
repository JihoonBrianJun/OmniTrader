#include "tick_configs.hpp"

namespace Omni {

// Bithumb's KRW-market price increment, by price band (each band includes its lower
// edge). Bithumb does not publish this table in its API docs: it was inferred on
// 2026-12-23 from the price spacing in the live books of all 489 KRW markets, which
// between them cover every band. An order off this grid is rejected as invalid_price,
// so a burst of those means the venue has changed the schedule.
//
// KRW markets only; Bithumb's BTC and USDT markets step differently.
static double bithumb_krw_tick(double price) {
    if (price >= 1000000.0) return 1000.0;
    if (price >= 500000.0) return 500.0;
    if (price >= 100000.0) return 100.0;
    if (price >= 50000.0) return 50.0;
    if (price >= 10000.0) return 10.0;
    if (price >= 5000.0) return 5.0;
    if (price >= 100.0) return 1.0;
    if (price >= 10.0) return 0.01;
    if (price >= 1.0) return 0.001;
    return 0.0001;
}


// Per-exchange variable tick-size functions. Mirrors orderbook-backtest; returns
// nullptr (fixed min_tick_size) for an exchange with no price-dependent schedule.
TickFunc get_tick_func(const std::string& exchange) {
    if (exchange == "bithumb") return bithumb_krw_tick;
    return nullptr;
}

double get_min_tick(const std::string& /*exchange*/) {
    return 0.0;
}

} // namespace Omni
