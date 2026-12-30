#pragma once

#include "net/protocol.h"

#include <compare>
#include <deque>
#include <map>
#include <memory>

namespace df::net {
// IPv4 address and UDP port in host byte order.
struct Endpoint {
    std::uint32_t ip{};
    std::uint16_t port{};
    auto operator<=>(const Endpoint&) const = default;
};
std::optional<Endpoint> resolveEndpoint(std::string_view host, std::uint16_t port);
std::string toString(Endpoint endpoint);

struct Datagram {
    Endpoint from;
    std::vector<std::uint8_t> bytes;
};
class IDatagramSocket {
public:
    virtual ~IDatagramSocket() = default;
    virtual bool bind(std::uint16_t port, bool discovery) = 0;
    virtual void close() = 0;
    virtual bool send(Endpoint to, std::span<const std::uint8_t> bytes) = 0;
    virtual std::optional<Datagram> receive() = 0;
};

std::unique_ptr<IDatagramSocket> makeUdpSocket();

struct TransportStats {
    std::uint64_t sent{}, received{}, bytesSent{}, bytesReceived{}, retransmissions{}, dropped{};
};
struct ReceivedPacket { Endpoint from; Packet packet; };

class UdpTransport {
public:
    explicit UdpTransport(std::unique_ptr<IDatagramSocket> socket = makeUdpSocket());
    bool open(std::uint16_t port);
    void close();
    bool send(Endpoint to, const Packet& packet, std::uint64_t now);
    std::vector<ReceivedPacket> poll(std::uint64_t now);
    std::vector<Endpoint> takeFailures();
    void retire(Endpoint address, std::uint64_t now);
    const TransportStats& stats() const { return stats_; }

private:
    struct Pending {
        std::vector<std::uint8_t> bytes;
        std::uint64_t sentAt{};
        unsigned retries{};
    };
    struct Peer {
        std::uint32_t stream{}, incomingStream{}, nextOut{1}, nextIn{1};
        std::uint64_t seen{}, retireAt{};
        std::map<std::uint32_t, Pending> pending;
        std::map<std::uint32_t, Packet> buffered;
        std::deque<std::vector<std::uint8_t>> queued;
    };

    Peer* getPeer(Endpoint address, std::uint64_t now);
    bool write(Endpoint to, std::span<const std::uint8_t> bytes);
    void flush(Endpoint to, Peer& peer, std::uint64_t now);
    void fail(Endpoint address);

    std::unique_ptr<IDatagramSocket> socket_;
    std::map<Endpoint, Peer> peers_;
    std::vector<Endpoint> failures_;
    TransportStats stats_;
};
} // namespace df::net
