// Standalone relay for online play. Render (or any host) sets PORT; the relay
// speaks both raw TCP and WebSocket on that one port.
#include "relay.hpp"
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <thread>

int main() {
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif
    uint16_t port = br::net::kRelayPort;
    if (const char* env = std::getenv("PORT")) {
        const int value = std::atoi(env);
        if (value > 0 && value < 65536) port = uint16_t(value);
    }
    br::net::RelayServer server(port);
    if (server.port() == 0) return 1;
    for (;;) {
        server.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
}
