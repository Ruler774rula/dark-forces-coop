#pragma once
#include "common/map_library.h"
#include "net/session.h"

#include <atomic>
#include <thread>

// Custom map transfer over TCP, on the same port number as the game's UDP traffic.
// Request:  "DFM1" + 32 byte SHA-256.
// Response: u32 little-endian size (0 = refused) followed by the file.
namespace df::net {

// While the session hosts a lobby with a custom map selected, serves that one file.
// The request carries only a hash, so a peer can never name a path.
class MapServer {
public:
    MapServer(const CoopSession& session, MapLibrary& library);
    ~MapServer();
    MapServer(const MapServer&) = delete;
    MapServer& operator=(const MapServer&) = delete;

private:
    void run(std::stop_token stop);
    std::jthread thread_;
    const CoopSession& session_;
    MapLibrary& library_;
};

class MapDownloader {
public:
    enum class State { idle, downloading, done, failed };
    struct Status {
        State state{State::idle};
        MapRef map;
        std::uint32_t received{};
        std::string error;
    };
    explicit MapDownloader(MapLibrary& library) : library_(library) {}
    ~MapDownloader();
    MapDownloader(const MapDownloader&) = delete;
    MapDownloader& operator=(const MapDownloader&) = delete;

    bool start(Endpoint host, MapRef map);
    [[nodiscard]] Status status() const;

private:
    void run(std::stop_token stop, Endpoint host, MapRef map);
    void finish(State state, std::string error);
    MapLibrary& library_;
    mutable std::mutex mutex_;
    Status status_;
    std::jthread thread_;
};
} // namespace df::net
