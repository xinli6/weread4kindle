#include "core/log.hpp"
#include "ui/app.hpp"
#include <csignal>

namespace {
wr::App* g_app = nullptr;

void handle_signal(int) {
    if (g_app) g_app->request_quit();
}
} // namespace

int main() {
    wr::set_log_level(wr::LogLevel::Info);
    wr::App app;
    g_app = &app;
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);
    return app.run();
}
