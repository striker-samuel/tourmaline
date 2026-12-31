// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// One bounded request per connection. A fixed pool bounds in-flight frames
// and lets other workspaces progress during slow transfers. No TCP listener and no user paths.
#include "rpc.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <iostream>
#include <stdexcept>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <sddl.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace tour::authoring::ipc {
namespace {
using Clock = std::chrono::steady_clock;
using Deadline = Clock::time_point;
constexpr uint32_t MaxFrame = 48u << 20;
void check(bool condition, const char* why) {
    if (!condition)
        throw std::runtime_error(why);
}
int remaining(Deadline until) {
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(until - Clock::now()).count();
    check(ms > 0, "Level service timeout");
    return static_cast<int>(ms);
}
void validateName(const std::string& name) {
    check(!name.empty() && name.size() <= 48 &&
              name.find_first_not_of(
                  "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") ==
                  std::string::npos,
          "Invalid service name");
}

#ifdef _WIN32
struct Channel {
    HANDLE value;
    explicit Channel(HANDLE h) : value(h) {
        check(h && h != INVALID_HANDLE_VALUE, "Cannot open Level service handle");
    }
    Channel(const Channel&) = delete;
    ~Channel() {
        CloseHandle(value);
    }
};
struct Allocation {
    void* ptr{};
    ~Allocation() {
        if (ptr)
            LocalFree(ptr);
    }
};
std::wstring owner(HANDLE process) {
    HANDLE token{};
    check(OpenProcessToken(process, TOKEN_QUERY, &token) != 0, "Cannot verify service user");
    Channel t(token);
    DWORD bytes{};
    GetTokenInformation(token, TokenUser, nullptr, 0, &bytes);
    std::vector<unsigned char> data(bytes);
    check(bytes && GetTokenInformation(token, TokenUser, data.data(), bytes, &bytes),
          "Cannot read user identity");
    LPWSTR sid{};
    check(ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(data.data())->User.Sid, &sid) != 0,
          "Cannot resolve user");
    Allocation memory{sid};
    return sid;
}
std::wstring address(const std::string& name) {
    validateName(name);
    return L"\\\\.\\pipe\\Tourmaline.Levels." + std::wstring(name.begin(), name.end());
}
struct Operation {
    OVERLAPPED io{};
    Channel event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    Operation() {
        io.hEvent = event.value;
    }
    DWORD finish(HANDLE h, DWORD timeout) {
        DWORD count{};
        if (WaitForSingleObject(io.hEvent, timeout) != WAIT_OBJECT_0) {
            CancelIoEx(h, &io);
            GetOverlappedResult(h, &io, &count, TRUE);
            throw std::runtime_error("Level service timed out");
        }
        check(GetOverlappedResult(h, &io, &count, FALSE) != 0, "Service disconnected");
        return count;
    }
};
void transfer(Channel& c, bool sending, void* raw, size_t left, Deadline until) {
    auto* data = static_cast<char*>(raw);
    while (left) {
        DWORD size = static_cast<DWORD>(std::min<size_t>(left, 256u << 10));
        auto timeout = remaining(until);
        Operation op;
        auto ok = sending ? WriteFile(c.value, data, size, nullptr, &op.io)
                          : ReadFile(c.value, data, size, nullptr, &op.io);
        check(ok || GetLastError() == ERROR_IO_PENDING, "Level service disconnected");
        const auto n = op.finish(c.value, timeout);
        check(n != 0, "Empty pipe transfer");
        data += n;
        left -= n;
    }
}
#else
struct Channel {
    int value;
    explicit Channel(int h) : value(h) {
        check(h >= 0, "Cannot open local Level service");
    }
    Channel(const Channel&) = delete;
    ~Channel() {
        close(value);
    }
};
sockaddr_un address(const std::string& name) {
    validateName(name);
    const auto dir = "/tmp/tourmaline-ledger-" + std::to_string(geteuid());
    check(!mkdir(dir.c_str(), 0700) || errno == EEXIST, "Cannot create service directory");
    struct stat s{};
    check(!lstat(dir.c_str(), &s) && S_ISDIR(s.st_mode) && s.st_uid == geteuid() &&
              !(s.st_mode & 077),
          "Unsafe Level service directory");
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    auto path = dir + "/" + name + ".sock";
    check(path.size() < sizeof(a.sun_path), "Service name too long");
    std::memcpy(a.sun_path, path.c_str(), path.size() + 1);
    return a;
}
void transfer(Channel& c, bool sending, void* raw, size_t left, Deadline until) {
    auto* data = static_cast<char*>(raw);
    while (left) {
        pollfd fd{c.value, short(sending ? POLLOUT : POLLIN), 0};
        auto rc = poll(&fd, 1, remaining(until));
        if (rc < 0 && errno == EINTR)
            continue;
        check(rc > 0, "Level service timed out");
        auto n = sending ? send(c.value, data, left, MSG_DONTWAIT | MSG_NOSIGNAL)
                         : recv(c.value, data, left, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EINTR))
            continue;
        check(n > 0, "Level service disconnected");
        data += n;
        left -= size_t(n);
    }
}
#endif

void sendFrame(Channel& c, const std::string& frame) {
    check(!frame.empty() && frame.size() <= MaxFrame, "Service message exceeds 48 MiB");
    auto size = uint32_t(frame.size());
    std::array<unsigned char, 4> prefix{};
    for (int i = 0; i < 4; i++)
        prefix[i] = static_cast<unsigned char>(size >> (8 * i));
    auto until = Clock::now() + std::chrono::seconds(10);
    transfer(c, true, prefix.data(), prefix.size(), until);
    transfer(c, true, const_cast<char*>(frame.data()), frame.size(), until);
}
std::string receive(Channel& c, int seconds) {
    auto until = Clock::now() + std::chrono::seconds(seconds);
    std::array<unsigned char, 4> prefix{};
    transfer(c, false, prefix.data(), prefix.size(), until);
    uint32_t count = 0;
    for (int i = 0; i < 4; i++)
        count |= uint32_t(prefix[i]) << (8 * i);
    check(count && count <= MaxFrame, "Bad service length");
    std::string bytes(count, '\0');
    transfer(c, false, bytes.data(), bytes.size(), until);
    return bytes;
}
void handle(Channel& c, const Handler& handler) {
    try {
        sendFrame(c, handler(receive(c, 10)));
#ifdef _WIN32
        // Do not discard buffered data on DisconnectNamedPipe. A bounded
        // completion ack avoids waiting indefinitely in FlushFileBuffers.
        char ack{};
        transfer(c, false, &ack, 1, Clock::now() + std::chrono::seconds(2));
#endif
    } catch (const std::exception&) { // A cancelled or malformed frame affects only this client.
    }
}

// One waiting channel at most. Keep excess requests in the OS backlog.
// Destroy workers first so stop-aware waits finish before the handler dies.
class Workers {
    const Handler& handler;
    std::mutex mutex;
    std::condition_variable_any ready;
    std::condition_variable available;
    std::unique_ptr<Channel> pending;
    std::vector<std::jthread> threads;

    void run(std::stop_token stop) {
        for (;;) {
            std::unique_lock lock(mutex);
            if (!ready.wait(lock, stop, [&] { return pending != nullptr; }))
                return;
            auto peer = std::move(pending);
            lock.unlock();
            available.notify_one();
            handle(*peer, handler);
#ifdef _WIN32
            DisconnectNamedPipe(peer->value);
#endif
        }
    }

  public:
    Workers(unsigned count, const Handler& callback) : handler(callback) {
        for (unsigned i = 0; i < count; ++i)
            threads.emplace_back([this](std::stop_token stop) { run(stop); });
    }

    void submit(std::unique_ptr<Channel> peer) {
        std::unique_lock lock(mutex);
        available.wait(lock, [&] { return !pending; });
        pending = std::move(peer);
        lock.unlock();
        ready.notify_one();
    }
};
} // namespace
void Listen(const std::string& name, const Handler& handler) {
    auto a = address(name);
    constexpr unsigned count = 50;
#ifdef _WIN32
    auto acl = L"D:P(A;;GA;;;" + owner(GetCurrentProcess()) + L")";
    Allocation descriptor;
    check(ConvertStringSecurityDescriptorToSecurityDescriptorW(
              acl.c_str(), SDDL_REVISION_1, &descriptor.ptr, nullptr) != 0,
          "Cannot secure Level pipe");
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), descriptor.ptr, FALSE};
    auto openPipe = [&](DWORD flags) {
        return std::make_unique<Channel>(CreateNamedPipeW(
            a.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | flags,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            count + 3, // workers, pending client, accepted client and next listener
            65536,
            65536,
            1000,
            &security));
    };
    auto pipe = openPipe(FILE_FLAG_FIRST_PIPE_INSTANCE);
#else
    auto lockPath = std::string(a.sun_path) + ".lock";
    Channel lock(open(lockPath.c_str(), O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600));
    check(!flock(lock.value, LOCK_EX | LOCK_NB), "Level service already running");
    Channel listener(socket(AF_UNIX, SOCK_STREAM, 0));
    struct stat prior{};
    if (!lstat(a.sun_path, &prior))
        check(S_ISSOCK(prior.st_mode) && prior.st_uid == geteuid() && !unlink(a.sun_path),
              "Endpoint already occupied");
    check(!bind(listener.value, reinterpret_cast<sockaddr*>(&a), sizeof(a)) &&
              !listen(listener.value, count),
          "Cannot listen on Level endpoint");
#endif
    Workers workers(count, handler);
    std::cout << "ready" << std::endl;
    for (;;) {
#ifdef _WIN32
        Operation op;
        if (!ConnectNamedPipe(pipe->value, &op.io)) {
            auto state = GetLastError();
            if (state == ERROR_IO_PENDING)
                op.finish(pipe->value, INFINITE);
            else if (state == ERROR_NO_DATA) {
                DisconnectNamedPipe(pipe->value);
                continue;
            } else
                check(state == ERROR_PIPE_CONNECTED, "Level pipe accept failed");
        }
        // Keep an instance alive continuously, including between clients.
        auto next = openPipe(0);
        workers.submit(std::move(pipe));
        pipe = std::move(next);
#else
        auto h = accept(listener.value, nullptr, nullptr);
        if (h < 0 && errno == EINTR)
            continue;
        workers.submit(std::make_unique<Channel>(h));
#endif
    }
}
std::string Call(const std::string& name, const std::string& request) {
    auto a = address(name);
#ifdef _WIN32
    HANDLE h{};
    auto until = Clock::now() + std::chrono::seconds(15);
    while (true) {
        h = CreateFileW(a.c_str(),
                        GENERIC_READ | GENERIC_WRITE,
                        0,
                        nullptr,
                        OPEN_EXISTING,
                        FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                        nullptr);
        if (h != INVALID_HANDLE_VALUE)
            break;
        check(GetLastError() == ERROR_PIPE_BUSY && WaitNamedPipeW(a.c_str(), remaining(until)),
              "Level service unavailable");
    }
    Channel peer(h);
    ULONG pid{};
    check(GetNamedPipeServerProcessId(h, &pid) != 0, "Unknown service user");
    Channel process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    check(owner(process.value) == owner(GetCurrentProcess()), "Foreign service user");
#else
    Channel peer(socket(AF_UNIX, SOCK_STREAM, 0));
    check(!connect(peer.value, reinterpret_cast<sockaddr*>(&a), sizeof(a)),
          "Level service unavailable");
#endif
    sendFrame(peer, request);
    auto response = receive(peer, 30);
#ifdef _WIN32
    char ack = 1;
    transfer(peer, true, &ack, 1, Clock::now() + std::chrono::seconds(2));
#endif
    return response;
}
} // namespace tour::authoring::ipc
