#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <fmt/core.h>

#include "cross_trader/ledger.hpp"


namespace Omni::Cross {

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
    Totals, cash_taker, cash_maker, fee_taker, rebate, fee_maker, funding, volume_taker,
    volume_maker, edge, slippage, fills, hedges
)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
    PairLedger, perp, coin, base_coin, fx, total, day_start, day_start_net, day_start_cash
)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(MonthTotals, volume, fee, rebate)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
    DaySummary, date, net, cash, fee, rebate, funding, volume, fills
)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
    PersistentState, pairs, months, days, rebated_volume, date
)

static constexpr size_t MAX_DAYS = 120;


double PairLedger::net_pnl(double maker_mid, double taker_mid) const {
    double maker = total.cash_maker + perp * maker_mid - total.fee_maker + total.funding;
    double taker = total.cash_taker + coin * taker_mid - total.fee_taker + total.rebate;
    return taker + maker * fx;
}


void PairLedger::start_day(double new_fx, double maker_mid, double taker_mid) {
    fx = new_fx;
    day_start = total;
    day_start_net = net_pnl(maker_mid, taker_mid);
    day_start_cash = cash_pnl(maker_mid, taker_mid);
}


void write_atomically(const std::string& path, const std::string& content) {
    std::filesystem::path target(path);
    if (target.has_parent_path()) std::filesystem::create_directories(target.parent_path());
    auto temp = path + ".tmp";
    {
        std::ofstream out(temp, std::ios::trunc);
        out << content;
        out.flush();
        if (!out) throw std::runtime_error("cannot write " + temp);
    }
    std::filesystem::rename(temp, target);
}


bool PersistentState::load(const std::string& path) {
    if (!std::filesystem::exists(path)) return false;
    std::ifstream in(path);
    try {
        *this = nlohmann::json::parse(in).get<PersistentState>();
    } catch (const std::exception& e) {
        throw std::runtime_error(fmt::format("position record {} is unreadable: {}", path, e.what()));
    }
    return true;
}


void PersistentState::save(const std::string& path) const {
    auto copy = *this;
    if (copy.days.size() > MAX_DAYS) {
        copy.days.erase(copy.days.begin(), copy.days.end() - MAX_DAYS);
    }
    write_atomically(path, nlohmann::json(copy).dump(1));
}


std::string local_date(int64_t ts_ns, long timezone_minute_offset) {
    using namespace std::chrono;
    auto local = sys_time<nanoseconds>{nanoseconds{ts_ns}} + minutes{timezone_minute_offset};
    year_month_day ymd{floor<days>(local)};
    return fmt::format(
        "{:04d}-{:02d}-{:02d}", static_cast<int>(ymd.year()),
        static_cast<unsigned>(ymd.month()), static_cast<unsigned>(ymd.day())
    );
}

} // namespace Omni::Cross
