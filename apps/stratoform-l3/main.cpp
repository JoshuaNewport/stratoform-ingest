#include <iostream>
#include <fstream>
#include <string>
#include <memory>
#include <csignal>
#include <cstring>
#include <unistd.h>
#include <atomic>
#include <thread>

#include "sci/l3/BackgroundFrameFetcher.h"
#include "sci/l3/FrameStorageManager.h"
#include "sci/l3/admin/AdminServer.h"
#include "sci/l3/TerminalUI.h"
#include "sci/aws/Sdk.h"
#include "sci/l3/RdaReader.h"
#include "sci/l3/RdaWriter.h"
#include "sci/core/DataRoot.h"
#include "sci/core/Env.h"
#include "sci/core/Retention.h"

namespace sci::l3 {

static std::atomic<bool> shutdown_requested(false);

void signal_handler(int signum) {
    std::cout << "\n🛑 Received signal " << signum << ", shutting down..." << std::endl;
    shutdown_requested = true;
}

} // namespace sci::l3

int main(int argc, char* argv[]) {
    using namespace sci::l3;

    bool use_http = true;
    bool use_quiet = true;
    int cmd_threads = -1;
    std::string cmd_data_dir;
    std::string cmd_mrms_data_dir;
    int port = 13481;
    std::string admin_bind = "127.0.0.1";
    uint8_t storage_bits = 8;
    bool cmd_bits_given = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--no-http") {
            use_http = false;
        } else if (arg == "--verbose") {
            use_quiet = false;
        } else if (arg == "--threads" && i + 1 < argc) {
            cmd_threads = std::stoi(argv[++i]);
        } else if (arg == "--data-dir" && i + 1 < argc) {
            cmd_data_dir = argv[++i];
        } else if (arg == "--mrms-data-dir" && i + 1 < argc) {
            cmd_mrms_data_dir = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            port = std::stoi(argv[++i]);
        } else if (arg == "--admin-bind" && i + 1 < argc) {
            admin_bind = argv[++i];
        } else if (arg == "--bits" && i + 1 < argc) {
            storage_bits = static_cast<uint8_t>(std::stoi(argv[++i]));
            cmd_bits_given = true;
        } else if (arg == "--model-dir" && i + 1 < argc) {
            ++i;  // The dual-pol classifier was removed; flag kept for old scripts.
            std::cerr << "--model-dir is ignored: the classifier was removed" << std::endl;
        } else if (arg == "--model-code" && i + 1 < argc) {
            ++i;
        } else if (arg == "--help") {
            std::cout << "Usage: " << argv[0] << " [options]\n"
                      << "Options:\n"
                      << "  --no-http              Disable HTTP admin server\n"
                      << "  --port N               Port for HTTP admin server (default: 13481)\n"
                      << "  --admin-bind ADDR      Address the admin server binds (default: 127.0.0.1)\n"
                      << "  --threads N            Number of worker threads\n"
                      << "  --data-dir PATH        Directory where Level III data will be stored\n"
                      << "                         (default: $SC_DATA_ROOT/l3; without SC_DATA_ROOT,\n"
                      << "                          /srv/stratoform/data if writable, else ~/.local/share/stratoform-ingest)\n"
                      << "  --mrms-data-dir PATH   MRMS data directory read for single-site precip type\n"
                      << "                         (default: $SC_DATA_ROOT/mrms)\n"
                      << "  --bits N               Storage bit depth (8 or 16, default: 8)\n"
                      << "  --verbose              Enable detailed logging output\n"
                      << "  --help                 Show this help message\n";
            return 0;
        }
    }

    if (storage_bits != 8 && storage_bits != 16) {
        std::cerr << "Error: bits must be 8 or 16" << std::endl;
        return 1;
    }

    std::cout << "🚀 Level III Data Pipeline Service Starting" << std::endl;

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    try {
        // AWS SDK lifetime (shared sci::aws library); outlives every client.
        sci::aws::SdkGuard aws_sdk;

        const std::string level3_data_path = sci::core::resolve_data_dir("l3", cmd_data_dir).string();
        const std::string mrms_data_path = sci::core::resolve_data_dir("mrms", cmd_mrms_data_dir).string();
        std::string owner_error;
        if (!sci::core::claim_data_root(level3_data_path, "l3", &owner_error)) {
            std::cerr << "❌ Refusing to start: " << owner_error << std::endl;
            return 1;
        }

        std::cout << "📁 Data directory: " << level3_data_path << " ("
                  << sci::core::data_dir_source(cmd_data_dir) << ")" << std::endl;
        std::cout << "📁 MRMS input (read-only): " << mrms_data_path << std::endl;
        std::cout.flush();

        auto storage_manager = std::make_shared<FrameStorageManager>(level3_data_path);
        std::cout << "✅ Storage manager created successfully" << std::endl;
        
        std::cout.flush();

        // Command line and environment win over level3_config.json: each value
        // set here is named in overridden_keys so the file neither replaces it
        // nor stores it.
        FrameFetcherConfig fetcher_config;
        auto& overridden = fetcher_config.overridden_keys;
        if (cmd_threads > 0) {
            fetcher_config.thread_pool_size = cmd_threads;
            overridden.insert("thread_pool_size");
        }
        fetcher_config.storage_bits = storage_bits;
        if (cmd_bits_given) overridden.insert("storage_bits");
        if (sci::core::max_frame_age_hours_from_env()) overridden.insert("max_frame_age_hours");
        fetcher_config.mrms_data_dir = mrms_data_path;

        const char* env_queue = sci::core::getenv_compat("SC_L3_SQS_QUEUE_URL", "NEXRAD_SQS_QUEUE_URL");
        if (env_queue && std::strlen(env_queue) > 0) {
            fetcher_config.use_sqs = true;
            fetcher_config.sqs_queue_url = env_queue;
            overridden.insert("use_sqs");
            overridden.insert("sqs_queue_url");
            const char* env_region = sci::core::getenv_compat("SC_L3_AWS_REGION", "NEXRAD_AWS_REGION");
            if (env_region && std::strlen(env_region) > 0) {
                fetcher_config.aws_region = env_region;
                overridden.insert("aws_region");
            }
        }

        const char* env_stations = sci::core::getenv_compat("SC_L3_MONITORED_STATIONS", "NEXRAD_MONITORED_STATIONS");
        if (env_stations) {
            std::string stations_str(env_stations);
            fetcher_config.monitored_stations.clear();
            size_t start = 0;
            size_t end = stations_str.find(',');
            while (end != std::string::npos) {
                fetcher_config.monitored_stations.insert(stations_str.substr(start, end - start));
                start = end + 1;
                end = stations_str.find(',', start);
            }
            fetcher_config.monitored_stations.insert(stations_str.substr(start));
            overridden.insert("monitored_stations");
        }

        std::cout << "📊 Creating BackgroundFrameFetcher (initializing S3 client)..." << std::endl;
        std::cout.flush();
        auto frame_fetcher = std::make_shared<BackgroundFrameFetcher>(storage_manager, fetcher_config);
        std::cout << "✅ BackgroundFrameFetcher created with S3 client ready" << std::endl;

        // After level3_config.json was applied, so this is the mode in effect.
        const FrameFetcherConfig effective = frame_fetcher->get_config();
        std::cout << (effective.use_sqs ? "📨 Polling mode: SQS (push notifications)"
                                        : "🔍 Polling mode: S3 discovery (ListObjectsV2)") << std::endl;
        if (effective.use_sqs) {
            std::cout << "   Queue: " << effective.sqs_queue_url << std::endl;
        }
        std::cout << "📡 Stations: " << effective.monitored_stations.size()
                  << (effective.overridden_keys.count("monitored_stations")
                          ? " (from SC_L3_MONITORED_STATIONS)" : " (from level3_config.json)")
                  << std::endl;
        std::cout.flush();

        std::shared_ptr<AdminServer> admin_server;
        if (use_http) {
            std::cout << "🌐 Starting Admin Server on " << admin_bind << ":" << port << "..." << std::endl;
            std::cout.flush();
            admin_server = std::make_shared<AdminServer>(frame_fetcher, storage_manager, port, admin_bind);
            std::cout << "✅ AdminServer instance created" << std::endl;
            std::cout.flush();
            admin_server->start();
            std::cout << "✅ AdminServer started" << std::endl;
            std::cout.flush();
        }

        std::cout << "🔄 Starting data fetcher..." << std::endl;
        std::cout.flush();
        frame_fetcher->start();
        std::cout << "\n✅ Level III data pipeline running. Press Ctrl+C to stop." << std::endl;
        std::cout << std::string(70, '=') << std::endl;
        std::cout.flush();

        // The status panel redraws every 500 ms; written to a log file it is
        // only noise (hundreds of KB a minute), so draw it on a terminal only.
        const bool terminal_ui_enabled = isatty(STDOUT_FILENO);
        auto terminal_ui = std::make_shared<TerminalUI>(frame_fetcher);

        while (!shutdown_requested) {
            if (terminal_ui_enabled) terminal_ui->render();
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }

        std::cout << "\n🛑 Shutting down Level III pipeline..." << std::endl;

        if (admin_server) {
            admin_server->shutdown_all();
        }

        std::cout << "✅ Level III Data Pipeline Service stopped cleanly" << std::endl;

    } catch (const std::exception& e) {
        std::cerr << "❌ Fatal error: " << e.what() << std::endl;
        return 1;
    }

    return 0;
}
