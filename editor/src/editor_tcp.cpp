// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_tcp_names.h"
#include "editor_tcp_protocol.h"
#include <atomic>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace editor::tcp {
namespace {
#ifdef _WIN32
using Socket = SOCKET;
using Poll = WSAPOLLFD;
constexpr Socket invalid = INVALID_SOCKET;
int lastError() {
    return WSAGetLastError();
}
bool retry(int e) {
    return e == WSAEWOULDBLOCK || e == WSAEINTR;
}
void closeSocket(Socket s) {
    closesocket(s);
}
bool nonblocking(Socket s) {
    u_long mode = 1;
    return ioctlsocket(s, FIONBIO, &mode) == 0;
}
int wait(Poll* fds, unsigned count, int ms) {
    return WSAPoll(fds, count, ms);
}
constexpr int sendFlags = 0;
#else
using Socket = int;
using Poll = pollfd;
constexpr Socket invalid = -1;
int lastError() {
    return errno;
}
bool retry(int e) {
    return e == EWOULDBLOCK || e == EAGAIN || e == EINTR;
}
void closeSocket(Socket s) {
    close(s);
}
bool nonblocking(Socket s) {
    const int flags = fcntl(s, F_GETFL);
    return flags >= 0 && fcntl(s, F_SETFD, FD_CLOEXEC) == 0 &&
           fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
}
int wait(Poll* fds, unsigned count, int ms) {
    return poll(fds, count, ms);
}
constexpr int sendFlags = MSG_NOSIGNAL;
#endif
struct Peer {
    Socket socket = invalid;
    Client io;
    void close(Bridge& bridge) {
        if (socket == invalid)
            return;
        bridge.disconnect(io.session, io.ticket);
        closeSocket(socket);
        socket = invalid;
        io = {};
    }
};
} // namespace

struct Endpoint::Server {
    Bridge bridge;
    std::string token;
    std::atomic<bool> stopRequested{}, fatal{};
    Socket listener = invalid;
    std::array<Peer, 4> peers{};
    uint16_t port = 0;
    uint64_t nextSession = uint64_t(Clock::now().time_since_epoch().count()) % givenNames.size();
    std::thread worker;
#ifdef _WIN32
    bool winsock = false;
#endif
    ~Server() {
        stopRequested.store(true);
        if (worker.joinable())
            worker.join();
        if (listener != invalid)
            closeSocket(listener);
#ifdef _WIN32
        if (winsock)
            WSACleanup();
#endif
    }

    bool launch(const Config& config, std::string& error) {
        auto fail = [&](const char* op, int code) {
            error = std::string(op) + " (" + std::to_string(code) + ")";
            return false;
        };
        token = config.token;
#ifdef _WIN32
        WSADATA data{};
        if (int rc = WSAStartup(MAKEWORD(2, 2), &data))
            return fail("WSAStartup", rc);
        winsock = true;
        listener =
            WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT);
#else
        listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
#endif
        if (listener == invalid)
            return fail("socket", lastError());
#ifdef _WIN32
        const int yes = 1;
        if (setsockopt(listener,
                       SOL_SOCKET,
                       SO_EXCLUSIVEADDRUSE,
                       reinterpret_cast<const char*>(&yes),
                       sizeof(yes)))
            return fail("SO_EXCLUSIVEADDRUSE", lastError());
#endif
        if (!nonblocking(listener))
            return fail("nonblocking", lastError());
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(*config.port);
        const auto addr = reinterpret_cast<sockaddr*>(&address);
        if (bind(listener, addr, sizeof(address)))
            return fail("bind", lastError());
        if (listen(listener, 4))
            return fail("listen", lastError());
#ifdef _WIN32
        int size = sizeof(address);
#else
        socklen_t size = sizeof(address);
#endif
        if (getsockname(listener, addr, &size))
            return fail("getsockname", lastError());
        port = ntohs(address.sin_port);
        try {
            worker = std::thread([this] {
                try {
                    run();
                } catch (...) {
                    fatal = true;
                }
                for (auto& peer : peers)
                    peer.close(bridge);
                closeSocket(listener);
                listener = invalid;
            });
        } catch (const std::system_error& e) {
            return fail("thread", e.code().value());
        }
        return true;
    }

    uint64_t allocateSession(const Peer* slot, std::optional<uint64_t> hint = {}) {
        std::array<uint64_t, std::tuple_size_v<decltype(peers)>> connected{};
        for (size_t j = 0; j < peers.size(); ++j)
            if (&peers[j] != slot)
                connected[j] = peers[j].io.session;
        if (hint) {
            const auto count = givenNames.size();
            nextSession += (*hint % count + count - nextSession % count) % count;
        }
        nextSession = nextNamedSession(nextSession, connected);
        return nextSession;
    }

    void acceptPeers() {
        for (int i = 0; i < 4; ++i) {
            Socket s = accept(listener, nullptr, nullptr);
            if (s == invalid) {
                // A connection can vanish between poll and accept.
                const int code = lastError();
#ifdef _WIN32
                const bool aborted = code == WSAECONNRESET;
#else
                const bool aborted = code == ECONNABORTED;
#endif
                if (!aborted && !retry(code))
                    fatal = true;
                return;
            }
            Peer* slot = nullptr;
            for (auto& p : peers)
                if (p.socket == invalid) {
                    slot = &p;
                    break;
                }
            if (!slot || !nonblocking(s)) {
                closeSocket(s);
                continue;
            }
            slot->socket = s;
            slot->io.session = allocateSession(slot);
            slot->io.preferName = [this, slot](uint64_t hint) {
                return allocateSession(slot, hint);
            };
            slot->io.activity = Clock::now();
        }
    }

    bool pump(Peer& peer, short events, Time now) {
        auto& io = peer.io;
        if ((events & (POLLERR | POLLHUP | POLLNVAL)) || io.expired(now))
            return false;
        if (events & POLLOUT) {
            const auto sent =
                send(peer.socket, io.output.data() + io.offset, int(io.end - io.offset), sendFlags);
            if (sent > 0)
                io.sent(size_t(sent), now);
            else if (!sent || !retry(lastError()))
                return false;
        }
        unsigned lines = 8;
        if (!io.parse(bridge, token, now, lines))
            return false;
        if ((events & POLLIN) && lines && io.canRead()) {
            const auto n =
                recv(peer.socket, io.input.data() + io.used, int(io.input.size() - io.used), 0);
            if (n <= 0)
                return n < 0 && retry(lastError());
            io.used += size_t(n);
            io.activity = now;
            return io.parse(bridge, token, now, lines);
        }
        return true;
    }

    void run() {
        unsigned first = 0;
        while (!stopRequested && !fatal) {
            std::array<Poll, 5> fds{};
            std::array<Peer*, 4> active{};
            fds[0] = {listener, POLLIN, 0};
            unsigned count = 0;
            int timeout = 50;
            for (unsigned k = 0; k < peers.size(); ++k) {
                auto& p = peers[(k + first) % peers.size()];
                if (p.socket == invalid)
                    continue;
                if (p.io.ticket && timeout > 4)
                    timeout = 4;
                if (p.io.ready())
                    timeout = 0;
                short mask = p.io.canRead() ? POLLIN : 0;
                if (p.io.end > p.io.offset)
                    mask |= POLLOUT;
                active[count] = &p;
                fds[++count] = {p.socket, mask, 0};
            }
            ++first;
            if (wait(fds.data(), count + 1, timeout) < 0) {
                if (!retry(lastError()))
                    fatal = true;
                continue;
            }
            if (stopRequested)
                break;
            if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                fatal = true;
                break;
            }
            for (unsigned i = 0; i < count; ++i)
                if (!pump(*active[i], fds[i + 1].revents, Clock::now()))
                    active[i]->close(bridge);
            if (fds[0].revents & POLLIN)
                acceptPeers();
        }
    }
};

Endpoint::Endpoint() = default;
Endpoint::~Endpoint() = default;
void Endpoint::stop() {
    server.reset();
}
bool Endpoint::start(const Config& config, std::string& error) {
    if (server || !config.port) {
        error = "invalid endpoint configuration";
        return false;
    }
    auto next = std::make_unique<Server>();
    if (!next->launch(config, error))
        return false;
    server = std::move(next);
    return true;
}
bool Endpoint::failed() const {
    return server && server->fatal;
}
uint16_t Endpoint::port() const {
    return server ? server->port : 0;
}
uint64_t Endpoint::owner() const {
    return server ? server->bridge.owner() : 0;
}
bool Endpoint::clipCurrent() const {
    return server && !server->fatal && server->bridge.clipCurrent();
}
std::optional<Action> Endpoint::take(bool interrupt) {
    if (!server || server->token.empty())
        return {};
    return server->bridge.take(Clock::now(), interrupt);
}
void Endpoint::publish(Status status,
                       std::optional<Result> result,
                       std::optional<Result> clipResult) {
    if (server)
        server->bridge.publish(status, std::move(result), Clock::now(), std::move(clipResult));
}
} // namespace editor::tcp
