#include "net/map_transfer.h"

#include "common/logger.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <list>
#include <memory>

namespace df::net {
namespace {
constexpr std::array<char, 4> kRequest{'D', 'F', 'M', '1'};
constexpr std::size_t kRequestSize = 36, kChunk = 32 * 1024, kMaxClients = kMaxPlayers;
constexpr DWORD kTimeoutMs = 5000;

bool startWinsock() {
    static const bool started = [] {
        WSADATA data{};
        return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    return started;
}

struct Socket {
    SOCKET handle{INVALID_SOCKET};
    Socket() = default;
    explicit Socket(SOCKET s) : handle(s) {}
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    ~Socket() { close(); }
    void close() {
        if (handle != INVALID_SOCKET) closesocket(std::exchange(handle, INVALID_SOCKET));
    }
    explicit operator bool() const { return handle != INVALID_SOCKET; }
};

void setTimeouts(SOCKET s) {
    const DWORD timeout = kTimeoutMs;
    const auto* value = reinterpret_cast<const char*>(&timeout);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, value, sizeof(timeout));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, value, sizeof(timeout));
}

bool sendAll(SOCKET s, const char* data, std::size_t size) {
    while (size) {
        const int sent = ::send(s, data, static_cast<int>(std::min(size, kChunk)), 0);
        if (sent <= 0) return false;
        data += sent;
        size -= static_cast<std::size_t>(sent);
    }
    return true;
}

bool receiveAll(SOCKET s, char* data, std::size_t size) {
    while (size) {
        const int got = recv(s, data, static_cast<int>(std::min(size, kChunk)), 0);
        if (got <= 0) return false;
        data += got;
        size -= static_cast<std::size_t>(got);
    }
    return true;
}

void serve(std::stop_token stop, SOCKET client, const CoopSession& session, MapLibrary& library) {
    std::array<char, kRequestSize> request{};
    if (!receiveAll(client, request.data(), request.size()) ||
        std::memcmp(request.data(), kRequest.data(), kRequest.size()) != 0) return;
    Sha256 hash{};
    std::memcpy(hash.data(), request.data() + kRequest.size(), hash.size());

    const auto view = session.view();
    const auto& offered = view.lobby.map;
    std::ifstream file;
    if (view.mode == SessionMode::hosting && offered.custom() && offered.hash == hash) {
        if (const auto path = library.find(offered)) file.open(*path, std::ios::binary);
    }
    const std::uint32_t size = file.is_open() ? offered.size : 0;
    std::array<char, 4> header{};
    for (int i = 0; i < 4; ++i) header[i] = static_cast<char>(size >> (8 * i));
    if (!sendAll(client, header.data(), header.size()) || !size) return;

    std::vector<char> buffer(kChunk);
    std::uint32_t left = size;
    while (left && !stop.stop_requested()) {
        const auto count = std::min<std::uint32_t>(left, static_cast<std::uint32_t>(buffer.size()));
        if (!file.read(buffer.data(), count) || !sendAll(client, buffer.data(), count)) return;
        left -= count;
    }
    if (!left) Logger::instance().write(LogLevel::info, "Sent map " + offered.name);
    shutdown(client, SD_SEND);
}
} // namespace

MapServer::MapServer(const CoopSession& session, MapLibrary& library) : session_(session), library_(library) {
    thread_ = std::jthread([this](std::stop_token stop) { run(stop); });
}

MapServer::~MapServer() = default;

void MapServer::run(std::stop_token stop) {
    if (!startWinsock()) return;
    struct Client {
        std::shared_ptr<std::atomic<bool>> done;
        std::jthread thread;
    };
    Socket listener;
    std::uint16_t port{};
    std::list<Client> clients;
    while (!stop.stop_requested()) {
        const auto view = session_.view();
        const bool wanted = view.mode == SessionMode::hosting && view.lobby.map.custom();
        if (listener && (!wanted || view.gamePort != port)) listener.close();
        if (wanted && !listener) {
            port = view.gamePort;
            listener.handle = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            const BOOL exclusive = TRUE;
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_port = htons(port);
            if (listener && (setsockopt(listener.handle, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                    reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) ||
                bind(listener.handle, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) ||
                listen(listener.handle, static_cast<int>(kMaxClients)))) {
                listener.close();
            }
        }
        std::erase_if(clients, [](const Client& client) { return client.done->load(); });
        if (!listener) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            continue;
        }
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(listener.handle, &readable);
        timeval wait{0, 200000};
        if (select(0, &readable, nullptr, nullptr, &wait) <= 0) continue;
        const SOCKET accepted = accept(listener.handle, nullptr, nullptr);
        if (accepted == INVALID_SOCKET) continue;
        if (clients.size() >= kMaxClients) {
            closesocket(accepted);
            continue;
        }
        setTimeouts(accepted);
        auto done = std::make_shared<std::atomic<bool>>(false);
        clients.push_back({done, std::jthread([this, accepted, done](std::stop_token token) {
            const Socket client(accepted);
            serve(token, client.handle, session_, library_);
            done->store(true);
        })});
    }
}

MapDownloader::~MapDownloader() = default;

bool MapDownloader::start(Endpoint host, MapRef map) {
    {
        std::scoped_lock lock(mutex_);
        if (status_.state == State::downloading) return false;
        if (!map.custom() || !validMapName(map.name) || !map.size || map.size > kMaxMapSize) return false;
        status_ = {State::downloading, map, 0, {}};
    }
    thread_ = std::jthread([this, host, map = std::move(map)](std::stop_token stop) { run(stop, host, map); });
    return true;
}

MapDownloader::Status MapDownloader::status() const {
    std::scoped_lock lock(mutex_);
    return status_;
}

void MapDownloader::finish(State state, std::string error) {
    std::scoped_lock lock(mutex_);
    if (state == State::done) Logger::instance().write(LogLevel::info, "Downloaded map " + status_.map.name);
    else Logger::instance().write(LogLevel::warning, "Map download failed: " + error);
    status_.state = state;
    status_.error = std::move(error);
}

void MapDownloader::run(std::stop_token stop, Endpoint host, MapRef map) {
    if (!startWinsock()) return finish(State::failed, "Sin red");
    const Socket connection(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(host.ip);
    address.sin_port = htons(host.port);
    // Non-blocking connect: a silent firewall must not stall for the OS default.
    u_long nonblocking = 1;
    if (!connection || ioctlsocket(connection.handle, FIONBIO, &nonblocking)) return finish(State::failed, "Sin red");
    connect(connection.handle, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    fd_set writable, failed;
    FD_ZERO(&writable);
    FD_ZERO(&failed);
    FD_SET(connection.handle, &writable);
    FD_SET(connection.handle, &failed);
    timeval wait{kTimeoutMs / 1000, 0};
    if (select(0, nullptr, &writable, &failed, &wait) <= 0 || !FD_ISSET(connection.handle, &writable)) {
        return finish(State::failed, "No se pudo conectar con el anfitrión (puerto TCP)");
    }
    nonblocking = 0;
    ioctlsocket(connection.handle, FIONBIO, &nonblocking);
    setTimeouts(connection.handle);

    std::array<char, kRequestSize> request{};
    std::memcpy(request.data(), kRequest.data(), kRequest.size());
    std::memcpy(request.data() + kRequest.size(), map.hash.data(), map.hash.size());
    std::array<unsigned char, 4> header{};
    if (!sendAll(connection.handle, request.data(), request.size()) ||
        !receiveAll(connection.handle, reinterpret_cast<char*>(header.data()), header.size())) {
        return finish(State::failed, "El anfitrión no respondió");
    }
    std::uint32_t size{};
    for (int i = 0; i < 4; ++i) size |= std::uint32_t(header[i]) << (8 * i);
    if (size != map.size) return finish(State::failed, "El anfitrión ya no ofrece este mapa");

    std::error_code error;
    std::filesystem::create_directories(library_.downloadDirectory(), error);
    const auto partial = library_.downloadDirectory() / (toHex(map.hash).substr(0, 16) + ".part");
    {
        std::ofstream file(partial, std::ios::binary | std::ios::trunc);
        if (!file) return finish(State::failed, "No se pudo escribir en la carpeta df_maps");
        std::vector<char> buffer(kChunk);
        std::uint32_t received{};
        while (received < size) {
            const auto count = std::min<std::uint32_t>(size - received, static_cast<std::uint32_t>(buffer.size()));
            const int got = stop.stop_requested() ? -1 : recv(connection.handle, buffer.data(), static_cast<int>(count), 0);
            if (got <= 0 || !file.write(buffer.data(), got)) {
                file.close();
                std::filesystem::remove(partial, error);
                return finish(State::failed, "Descarga interrumpida");
            }
            received += static_cast<std::uint32_t>(got);
            std::scoped_lock lock(mutex_);
            status_.received = received;
        }
    }
    if (!library_.install(partial, map)) return finish(State::failed, "El archivo recibido no es válido");
    finish(State::done, {});
}
} // namespace df::net
