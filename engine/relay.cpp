#include "relay.hpp"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <sstream>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using SockLen = int;
namespace {
void initSockets() {
    static bool done = [] { WSADATA d{}; WSAStartup(MAKEWORD(2, 2), &d); return true; }();
    (void)done;
}
void closeSock(int s) { if (s >= 0) closesocket(SOCKET(s)); }
void setNonBlocking(int s) { u_long mode = 1; ioctlsocket(SOCKET(s), FIONBIO, &mode); }
bool wouldBlock() { int e = WSAGetLastError(); return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS; }
}
#else
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
using SockLen = socklen_t;
namespace {
void initSockets() {}
void closeSock(int s) { if (s >= 0) close(s); }
void setNonBlocking(int s) { int f = fcntl(s, F_GETFL, 0); if (f >= 0) fcntl(s, F_SETFL, f | O_NONBLOCK); }
bool wouldBlock() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS; }
}
#endif

namespace br::net {
namespace {
void putU8(std::vector<uint8_t>& b, uint8_t v) { b.push_back(v); }
void putU32(std::vector<uint8_t>& b, uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(uint8_t(v >> (8 * i))); }
void putStr(std::vector<uint8_t>& b, const std::string& s) {
    const uint16_t n = uint16_t(std::min<size_t>(s.size(), 64));
    b.push_back(uint8_t(n)); b.push_back(uint8_t(n >> 8));
    b.insert(b.end(), s.begin(), s.begin() + n);
}
struct Reader {
    const uint8_t* p{};
    size_t left{};
    bool ok{true};
    uint8_t u8() { if (!left) { ok = false; return 0; } --left; return *p++; }
    std::string str() {
        const uint8_t lo = u8(), hi = u8();
        const uint16_t n = uint16_t(lo | (hi << 8));
        if (!ok || left < n) { ok = false; return {}; }
        std::string s(reinterpret_cast<const char*>(p), n);
        p += n; left -= n;
        return s;
    }
};

uint32_t readU32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
           (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
uint64_t readU64(const uint8_t* p) {
    uint64_t value = 0;
    for (int i = 0; i < 8; ++i) value |= uint64_t(p[i]) << (8 * i);
    return value;
}
}

RelayServer::RelayServer(uint16_t port) {
    initSockets();
    int s = int(socket(AF_INET, SOCK_STREAM, 0));
    if (s < 0) { status_ = "Could not create relay socket"; return; }
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(s, 16) != 0) {
        closeSock(s);
        status_ = "Relay port is busy";
        return;
    }
    sockaddr_in bound{};
    SockLen boundLen = sizeof(bound);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&bound), &boundLen) == 0) port_ = ntohs(bound.sin_port);
    setNonBlocking(s);
    listenSock_ = s;
    status_ = "Relay listening on port " + std::to_string(port_);
}

RelayServer::~RelayServer() {
    for (auto& conn : conns_) closeSock(conn.sock);
    closeSock(listenSock_);
}

size_t RelayServer::connections() const {
    return size_t(std::count_if(conns_.begin(), conns_.end(), [](const Conn& c) { return c.sock >= 0; }));
}

RelayServer::Conn* RelayServer::find(int sock) {
    for (auto& conn : conns_) if (conn.sock == sock) return &conn;
    return nullptr;
}

void RelayServer::acceptAll() {
    while (listenSock_ >= 0) {
        int s = int(accept(listenSock_, nullptr, nullptr));
        if (s < 0) break;
        setNonBlocking(s);
        int yes = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&yes), sizeof(yes));
        conns_.push_back(Conn{s});
    }
}

void RelayServer::queue(Conn& conn, uint8_t type, const uint8_t* data, size_t len) {
    if (conn.sock < 0) return;
    std::vector<uint8_t> frame;
    frame.reserve(len + 5);
    putU32(frame, uint32_t(len + 1));
    frame.push_back(type);
    if (len) frame.insert(frame.end(), data, data + len);
    if (conn.websocket) ws::appendFrame(conn.tx, frame.data(), frame.size(), false);
    else conn.tx.insert(conn.tx.end(), frame.begin(), frame.end());
    flush(conn);
}

void RelayServer::queueRaw(Conn& conn, const uint8_t* data, size_t len) {
    if (conn.sock < 0 || !len) return;
    if (conn.websocket) ws::appendFrame(conn.tx, data, len, false);
    else conn.tx.insert(conn.tx.end(), data, data + len);
    flush(conn);
}

void RelayServer::flush(Conn& conn) {
    if (conn.sock < 0) return;
    size_t sent = 0;
    while (sent < conn.tx.size()) {
        int n = int(send(conn.sock, reinterpret_cast<const char*>(conn.tx.data() + sent), int(conn.tx.size() - sent), 0));
        if (n <= 0) { if (wouldBlock()) break; conn.closing = true; break; }
        sent += size_t(n);
    }
    if (sent) conn.tx.erase(conn.tx.begin(), conn.tx.begin() + std::ptrdiff_t(sent));
    if (conn.closing && conn.tx.empty()) drop(conn);
}

void RelayServer::drop(Conn& conn) {
    if (conn.sock < 0) return;
    const int deadSock = conn.sock;
    conn.sock = -1;
    conn.rx.clear();
    if (conn.role == 1) {
        auto it = rooms_.find(conn.room);
        std::vector<int> clients;
        if (it != rooms_.end()) {
            std::fprintf(stderr, "relay_room_close id=%llu\n",
                         static_cast<unsigned long long>(it->second.diagnosticId));
            for (const auto& [index, sock] : it->second.clients) clients.push_back(sock);
            rooms_.erase(it);
        }
        conn.role = 0;
        for (int sock : clients) if (auto* peer = find(sock)) peer->closing = true;
    } else if (conn.role == 2) {
        auto it = rooms_.find(conn.room);
        if (it != rooms_.end()) {
            std::fprintf(stderr, "relay_peer_leave id=%llu peer=%d\n",
                         static_cast<unsigned long long>(it->second.diagnosticId), conn.index);
            it->second.clients.erase(conn.index);
            it->second.peerHashes.erase(conn.index);
            it->second.hostGameRx.erase(conn.index);
            std::erase_if(it->second.loggedMismatches,
                          [&conn](const auto& mismatch) { return mismatch.first == conn.index; });
            if (auto* hostConn = find(it->second.hostSock)) {
                const uint8_t index = uint8_t(conn.index);
                queue(*hostConn, RELAY_LEAVE, &index, 1);
            }
        }
        conn.role = 0;
    }
    closeSock(deadSock);
}

void RelayServer::drainWebSocket(Conn& conn) {
    for (auto& [op,payload] : conn.ws.control) {
        std::vector<uint8_t> frame;
        frame.push_back(op==0x9 ? 0x8A : 0x88);
        const size_t n=std::min<size_t>(payload.size(),125);
        frame.push_back(uint8_t(n));
        frame.insert(frame.end(),payload.begin(),payload.begin()+std::ptrdiff_t(n));
        conn.tx.insert(conn.tx.end(),frame.begin(),frame.end());
    }
    conn.ws.control.clear();
    if (conn.ws.closed) conn.closing=true;
    for (auto& message : conn.ws.messages)
        conn.rx.insert(conn.rx.end(),message.begin(),message.end());
    conn.ws.messages.clear();
}

bool RelayServer::handleHttp(Conn& conn) {
    static constexpr char terminator[]="\r\n\r\n";
    auto end=std::search(conn.rx.begin(),conn.rx.end(),terminator,terminator+4);
    if (end==conn.rx.end()) return false;
    const size_t headerSize=size_t(end-conn.rx.begin())+4;
    std::string header(conn.rx.begin(),conn.rx.begin()+std::ptrdiff_t(headerSize));
    conn.rx.erase(conn.rx.begin(),conn.rx.begin()+std::ptrdiff_t(headerSize));
    auto lower=[](std::string text) {
        for (char& ch:text) ch=char(std::tolower(static_cast<unsigned char>(ch)));
        return text;
    };
    auto trim=[](std::string text) {
        const auto first=text.find_first_not_of(" \t\r\n");
        if (first==std::string::npos) return std::string{};
        const auto last=text.find_last_not_of(" \t\r\n");
        return text.substr(first,last-first+1);
    };
    std::string method,path;
    { std::istringstream first(header); first>>method>>path; }
    auto headerValue=[&](const std::string& wanted) {
        std::istringstream lines(header);
        std::string line;
        while (std::getline(lines,line)) {
            if (!line.empty() && line.back()=='\r') line.pop_back();
            const auto colon=line.find(':');
            if (colon==std::string::npos) continue;
            if (lower(line.substr(0,colon))==lower(wanted)) return trim(line.substr(colon+1));
        }
        return std::string{};
    };
    const std::string upgrade=lower(headerValue("Upgrade"));
    const std::string key=headerValue("Sec-WebSocket-Key");
    std::string response;
    if (upgrade.find("websocket")!=std::string::npos && !key.empty()) {
        response="HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                 "Sec-WebSocket-Accept: "+ws::acceptKey(key)+"\r\n\r\n";
        conn.websocket=true;
        if (!conn.rx.empty()) {
            std::vector<uint8_t> leftover;
            leftover.swap(conn.rx);
            conn.ws.feed(leftover.data(),leftover.size());
            drainWebSocket(conn);
        }
    } else if (method=="GET" && (path=="/" || path=="/health")) {
        response="HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
        conn.closing=true;
    } else {
        response="HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        conn.closing=true;
    }
    conn.tx.insert(conn.tx.end(),response.begin(),response.end());
    return true;
}

void RelayServer::readConn(Conn& conn) {
    uint8_t buffer[4096];
    while (conn.sock >= 0) {
        int n = int(recv(conn.sock, reinterpret_cast<char*>(buffer), sizeof(buffer), 0));
        if (n > 0) { conn.rx.insert(conn.rx.end(), buffer, buffer + n); continue; }
        if (n == 0 || !wouldBlock()) { drop(conn); return; }
        break;
    }
    // WebSocket transport (Render) or an HTTP health probe.
    if (conn.websocket) {
        std::vector<uint8_t> incoming;
        incoming.swap(conn.rx);
        conn.ws.feed(incoming.data(),incoming.size());
        drainWebSocket(conn);
    } else if (conn.rx.size()>=4 && std::memcmp(conn.rx.data(),"GET ",4)==0) {
        if (!handleHttp(conn)) return;
    }
    // A joined client's bytes are game traffic, not relay framing.
    if (conn.role == 2 && conn.raw) {
        if (!conn.rx.empty()) {
            auto it = rooms_.find(conn.room);
            if (it != rooms_.end()) {
                observeGameTraffic(it->second, conn.index, conn.gameRx,
                                   conn.rx.data(), conn.rx.size(), false);
                if (auto* hostConn = find(it->second.hostSock)) {
                    std::vector<uint8_t> out;
                    out.push_back(uint8_t(conn.index));
                    out.insert(out.end(), conn.rx.begin(), conn.rx.end());
                    queue(*hostConn, RELAY_DATA, out.data(), out.size());
                }
            }
            conn.rx.clear();
        }
        return;
    }
    while (conn.sock >= 0 && conn.rx.size() >= 4) {
        const uint32_t body = uint32_t(conn.rx[0]) | (uint32_t(conn.rx[1]) << 8) |
                              (uint32_t(conn.rx[2]) << 16) | (uint32_t(conn.rx[3]) << 24);
        if (body == 0 || body > (1u << 20)) { conn.closing = true; return; }
        if (conn.rx.size() < 4 + body) break;
        const uint8_t type = conn.rx[4];
        std::vector<uint8_t> payload(conn.rx.begin() + 5, conn.rx.begin() + 4 + body);
        conn.rx.erase(conn.rx.begin(), conn.rx.begin() + 4 + body);
        handleFrame(conn, type, payload.data(), payload.size());
        // JOIN switches the client to raw mode in the middle of this buffer;
        // the rest is game traffic, not another relay frame.
        if (conn.role == 2 && conn.raw) {
            if (!conn.rx.empty()) {
                auto it = rooms_.find(conn.room);
                if (it != rooms_.end()) {
                    observeGameTraffic(it->second, conn.index, conn.gameRx,
                                       conn.rx.data(), conn.rx.size(), false);
                    if (auto* hostConn = find(it->second.hostSock)) {
                        std::vector<uint8_t> out;
                        out.push_back(uint8_t(conn.index));
                        out.insert(out.end(), conn.rx.begin(), conn.rx.end());
                        queue(*hostConn, RELAY_DATA, out.data(), out.size());
                    }
                }
                conn.rx.clear();
            }
            return;
        }
    }
}

void RelayServer::handleFrame(Conn& conn, uint8_t type, const uint8_t* data, size_t len) {
    Reader r{data, len};
    if (type == RELAY_REGISTER) {
        const auto room = validRelayRoom(r.str());
        std::string hostName = r.str();
        const std::string password = r.str();
        const int maxPlayers = std::clamp(int(r.u8()), 2, 8);
        if (!r.ok || room.empty() || (rooms_.contains(room) && rooms_[room].hostSock >= 0)) {
            static const char message[] = "Room unavailable";
            conn.closing = true;
            queue(conn, RELAY_ERROR, reinterpret_cast<const uint8_t*>(message), sizeof(message) - 1);
            return;
        }
        if (hostName.empty()) hostName = "Host";
        conn.role = 1; conn.room = room;
        auto& registered = rooms_[room];
        registered.hostSock = conn.sock;
        registered.diagnosticId = nextDiagnosticId_++;
        registered.hostName = hostName;
        registered.password = password;
        registered.maxPlayers = maxPlayers;
        std::fprintf(stderr, "relay_room_open id=%llu\n",
                     static_cast<unsigned long long>(registered.diagnosticId));
        queue(conn, RELAY_REGISTERED, reinterpret_cast<const uint8_t*>(room.data()), room.size());
        status_ = "Relay room " + room;
    } else if (type == RELAY_JOIN) {
        const auto room = r.str();
        const std::string password = r.str();
        auto it = rooms_.find(room);
        if (it == rooms_.end() || it->second.hostSock < 0) { conn.closing = true; return; }
        if (!it->second.password.empty() && it->second.password != password) { conn.closing = true; return; }
        // Client indices travel to the host as a single byte, so the counter
        // must stay in 1..255 and reuse freed indices instead of growing.
        int index = it->second.nextIndex;
        for (int tries = 0; tries < 255 && it->second.clients.contains(index); ++tries)
            index = index % 255 + 1;
        it->second.nextIndex = index % 255 + 1;
        it->second.clients[index] = conn.sock;
        conn.role = 2; conn.room = room; conn.index = index;
        std::fprintf(stderr, "relay_peer_join id=%llu peer=%d\n",
                     static_cast<unsigned long long>(it->second.diagnosticId), index);
        // From here the client connection is a transparent stream of the
        // host's game bytes; no framed control is sent to it.
        conn.raw = true;
    } else if (type == RELAY_STATUS) {
        if (conn.role != 1) return;
        auto it = rooms_.find(conn.room);
        if (it == rooms_.end()) return;
        const uint8_t status = len >= 1 ? data[0] : 0;
        const uint8_t normalized = status <= 2 ? status : 0;
        if (it->second.status != normalized) {
            it->second.status = normalized;
            std::fprintf(stderr, "relay_match_status id=%llu status=%u\n",
                         static_cast<unsigned long long>(it->second.diagnosticId),
                         unsigned(normalized));
        }
    } else if (type == RELAY_LIST) {
        std::vector<std::pair<const std::string*, const Room*>> active;
        for (const auto& [name, room] : rooms_)
            if (room.hostSock >= 0) active.push_back({&name, &room});
        const int count = int(std::min<size_t>(255, active.size()));
        std::vector<uint8_t> out;
        out.push_back(uint8_t(count));
        for (int i = 0; i < count; ++i) {
            const auto& entry = active[size_t(i)];
            const auto& room = *entry.second;
            putStr(out, *entry.first);
            putStr(out, room.hostName);
            out.push_back(room.password.empty() ? 0 : 1);
            out.push_back(uint8_t(std::min<int>(8, 1 + int(room.clients.size()))));
            out.push_back(uint8_t(room.maxPlayers));
        }
        // Trailing status bytes: new clients read them, old clients stop after
        // the room entries and ignore the rest.
        for (int i = 0; i < count; ++i) out.push_back(active[size_t(i)].second->status);
        queue(conn, RELAY_ROOMS, out.data(), out.size());
    } else if (type == RELAY_DATA) {
        if (conn.role == 1) {
            if (len < 2) return;
            const uint8_t target = data[0];
            auto it = rooms_.find(conn.room);
            if (it == rooms_.end()) return;
            observeGameTraffic(it->second, target, it->second.hostGameRx[target],
                               data + 1, len - 1, true);
            auto client = it->second.clients.find(target);
            if (client == it->second.clients.end()) return;
            if (auto* peer = find(client->second)) queueRaw(*peer, data + 1, len - 1);
        } else if (conn.role == 2) {
            auto it = rooms_.find(conn.room);
            if (it == rooms_.end() || it->second.hostSock < 0) return;
            if (auto* hostConn = find(it->second.hostSock)) {
                std::vector<uint8_t> out;
                out.push_back(uint8_t(conn.index));
                out.insert(out.end(), data, data + len);
                queue(*hostConn, RELAY_DATA, out.data(), out.size());
            }
        }
    }
}

void RelayServer::observeGameTraffic(Room& room, int peer, std::vector<uint8_t>& buffer,
                                     const uint8_t* data, size_t len, bool fromHost) {
    buffer.insert(buffer.end(), data, data + len);
    while (buffer.size() >= 4) {
        const uint32_t body = readU32(buffer.data());
        if (body == 0 || body > (1u << 20)) {
            buffer.clear();
            return;
        }
        if (buffer.size() < 4 + body) return;
        observeGamePacket(room, peer, buffer[4], buffer.data() + 5, size_t(body - 1), fromHost);
        buffer.erase(buffer.begin(), buffer.begin() + std::ptrdiff_t(4 + body));
    }
}

void RelayServer::observeGamePacket(Room& room, int peer, uint8_t type, const uint8_t* data,
                                    size_t len, bool fromHost) {
    constexpr uint8_t msgTurnClient = 6;
    constexpr uint8_t msgTurnAuthoritative = 7;
    constexpr size_t minTurnPayload = 14;
    if (len < minTurnPayload) return;

    const uint32_t turn = readU32(data);
    const uint64_t hash = readU64(data + 4);
    if (fromHost) {
        if (type != msgTurnAuthoritative) return;
        room.hostHashes[turn] = hash;
        if (turn < 16) {
            std::fprintf(stderr,
                         "relay_turn id=%llu side=host peer=%d turn=%u hash=%016llx\n",
                         static_cast<unsigned long long>(room.diagnosticId), peer, turn,
                         static_cast<unsigned long long>(hash));
        }
    } else {
        if (type != msgTurnClient) return;
        room.peerHashes[peer][turn] = hash;
        if (turn < 16) {
            std::fprintf(stderr,
                         "relay_turn id=%llu side=peer peer=%d turn=%u hash=%016llx\n",
                         static_cast<unsigned long long>(room.diagnosticId), peer, turn,
                         static_cast<unsigned long long>(hash));
        }
    }

    auto hostHash = room.hostHashes.find(turn);
    auto peerHashes = room.peerHashes.find(peer);
    if (hostHash != room.hostHashes.end() && peerHashes != room.peerHashes.end()) {
        auto peerHash = peerHashes->second.find(turn);
        if (peerHash != peerHashes->second.end() && hostHash->second != peerHash->second &&
            room.loggedMismatches.emplace(peer, turn).second) {
            std::fprintf(stderr,
                         "relay_desync id=%llu peer=%d turn=%u host_hash=%016llx peer_hash=%016llx\n",
                         static_cast<unsigned long long>(room.diagnosticId), peer, turn,
                         static_cast<unsigned long long>(hostHash->second),
                         static_cast<unsigned long long>(peerHash->second));
        }
    }

    auto pruneHashes = [](auto& hashes) {
        while (hashes.size() > 32) hashes.erase(hashes.begin());
    };
    pruneHashes(room.hostHashes);
    for (auto& [index, hashes] : room.peerHashes) {
        (void)index;
        pruneHashes(hashes);
    }
    while (room.loggedMismatches.size() > 512) room.loggedMismatches.erase(room.loggedMismatches.begin());
}

void RelayServer::poll() {
    acceptAll();
    for (size_t i = 0; i < conns_.size(); ++i) {
        auto& conn = conns_[i];
        if (conn.sock < 0) continue;
        readConn(conn);
        flush(conn);
    }
    std::erase_if(conns_, [](const Conn& conn) { return conn.sock < 0 && conn.tx.empty(); });
}
}
