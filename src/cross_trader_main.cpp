#include <filesystem>
#include <iostream>
#include <memory>

#include <quill/Backend.h>
#include <quill/LogMacros.h>

#include "config_handlers/json_config.hpp"
#include "cross_trader/cross_handler.hpp"
#include "loggers/logger.hpp"
#include "utils/shutdown.hpp"

// Cross-venue maker / taker. Needs two listeners running, one per venue:
//   build/listener config/cross/listener_binance.json
//   build/listener config/cross/listener_bithumb.json
//   build/cross_trader config/cross/trader_dry.json config/cross/strategy0.json
//
// JSON launch only: a list of pairs does not fit on a command line.


int main(int argc, char* argv[]) {
    Omni::Cross::CrossConfig config;
    Omni::Cross::CrossParams params;
    try {
        if (!Omni::Config::is_json_launch(argc, argv) || argc != 3) {
            throw std::runtime_error("usage: cross_trader <trader_config.json> <strategy.json>");
        }
        auto paths = Omni::Config::json_launch_paths(argc, argv);
        config.parse_json(Omni::Config::load_json_file(paths[0]));
        params.parse_json(Omni::Config::load_json_file(paths[1]));
    } catch (const std::exception& e) {
        std::cerr << "Config error: " << e.what() << std::endl;
        return 1;
    }

    // Before anything connects, so that a signal during start-up is not lost.
    Omni::install_shutdown_handler();
    quill::Backend::start(quill::BackendOptions{});
    std::filesystem::create_directories(std::filesystem::path(config.log_path).parent_path());
    std::filesystem::create_directories(config.fill_save_path);
    std::filesystem::create_directories(config.hedge_save_path);
    auto logger_obj = std::make_unique<Omni::Logger::LoggerObj>("cross_trader", config.log_path);
    auto* logger = logger_obj->create_or_get_logger();

    std::unique_ptr<Omni::Cross::CrossHandler> handler;
    try {
        handler = std::make_unique<Omni::Cross::CrossHandler>(config, params, logger);
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << std::endl;
        return 1;
    }
    std::cerr << "[cross_trader] " << (config.is_live() ? "LIVE" : "dry run") << ", "
              << params.pairs.size() << " pair(s); status in " << config.status_path << std::endl;

    while (!Omni::shutdown_requested()) {
        try {
            handler->run();
        } catch (const std::exception& e) {
            LOG_WARNING(logger, "Exception while trading: {}", e.what());
        }
    }

    bool is_clean = false;
    try {
        is_clean = handler->shutdown();
    } catch (const std::exception& e) {
        LOG_ERROR(logger, "Exception during shutdown: {}", e.what());
    }
    std::cerr << (is_clean
        ? "[cross_trader] stopped: no orders left, nothing unhedged"
        : "[cross_trader] stopped UNCLEANLY; check both venues") << std::endl;
    return is_clean ? 0 : 2;
}
