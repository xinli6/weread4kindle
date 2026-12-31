#pragma once
#include "core/config.hpp"
#include "weread/dict_service.hpp"
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace wr {

struct DictWifiStatus {
    bool running = false;
    int port = 0;
    std::string url;
    std::string message;
    int imported_count = 0;
    uint64_t revision = 0;
};

// Lightweight embedded LAN HTTP server for uploading StarDict .zip dictionaries
// or pasting direct .zip URLs from a phone/PC browser directly onto Kindle.
// Streams uploads in 64KB chunks directly to disk (< 128KB RAM even for 200MB dicts).
class DictWifiServer {
public:
    DictWifiServer(DictService& dict, const AppConfig& cfg);
    ~DictWifiServer();

    bool start(int preferred_port = 8088, bool bg_mode = false);
    void stop();
    DictWifiStatus status() const;

private:
    void server_loop();
    void handle_client(int client_fd);
    void set_status_msg(const std::string& msg, bool bump_imported = false);
    static std::string detect_lan_ip();

    DictService& dict_;
    const AppConfig& cfg_;

    int listen_fd_ = -1;
    std::atomic<bool> stop_flag_{false};
    bool bg_mode_ = false;
    std::thread worker_;

    mutable std::mutex mu_;
    DictWifiStatus st_;
};

} // namespace wr
