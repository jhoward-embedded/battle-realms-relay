#pragma once
// Minimal TCP relay for online play: a host registers a room, clients join it,
// and the relay forwards framed messages between them. Room codes are shared
// secrets; the relay never sees the game's lobby state directly.
#include <cctype>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "websocket.hpp"

namespace br::net {
inline constexpr uint16_t kRelayPort = 27962;
// A room code is a short shared secret: letters, digits, '-' and '_'.
inline std::string validRelayRoom(std::string room) {
    if (room.empty() || room.size() > 32) return {};
    for (char ch : room)
        if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '-' && ch != '_') return {};
    return room;
}
// Relay framing. Host <-> relay is always framed; a joined client switches to
// a transparent byte stream after RELAY_JOINED.
enum RelayMsg : uint8_t {
    RELAY_REGISTER = 1,
    RELAY_REGISTERED = 2,
    RELAY_JOIN = 3,
    RELAY_JOINED = 4,
    RELAY_ERROR = 5,
    RELAY_DATA = 6,
    RELAY_LEAVE = 7,
    RELAY_LIST = 8,
    RELAY_ROOMS = 9,
    RELAY_STATUS = 10,   // host -> relay: 1 byte room status (0 lobby, 1 loading, 2 in match)
};
class RelayServer {
public:
    explicit RelayServer(uint16_t port = kRelayPort);
    ~RelayServer();
    RelayServer(const RelayServer&) = delete;
    RelayServer& operator=(const RelayServer&) = delete;
    uint16_t port() const { return port_; }
    // Non-blocking: accept, read and forward whatever is pending.
    void poll();
    size_t rooms() const { return rooms_.size(); }
    size_t connections() const;
    const std::string& status() const { return status_; }
private:
    struct Conn {
        int sock{-1};
        int role{0};            // 0 none, 1 host, 2 client
        std::string room;
        int index{0};
        std::vector<uint8_t> rx, tx;
        bool raw{};   // client switched to a transparent byte stream after JOINED
        bool closing{};
        bool websocket{};
        ws::Parser ws;
    };
    struct Room {
        int hostSock{-1};
        int nextIndex{1};
        std::string hostName;
        std::string password;
        int maxPlayers{8};
        uint8_t status{0};          // 0 lobby, 1 loading, 2 in match
        std::map<int,int> clients;  // client index -> socket
    };
    int listenSock_{-1};
    uint16_t port_{};
    std::string status_;
    std::vector<Conn> conns_;
    std::map<std::string, Room> rooms_;

    Conn* find(int sock);
    void acceptAll();
    void readConn(Conn& conn);
    void handleFrame(Conn& conn, uint8_t type, const uint8_t* data, size_t len);
    void queue(Conn& conn, uint8_t type, const uint8_t* data = nullptr, size_t len = 0);
    void queueRaw(Conn& conn, const uint8_t* data, size_t len);
    void drainWebSocket(Conn& conn);
    bool handleHttp(Conn& conn);
    void flush(Conn& conn);
    void drop(Conn& conn);
};
}
