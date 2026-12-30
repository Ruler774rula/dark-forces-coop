#include "net/udp_transport.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <utility>

namespace df::net {
namespace {
constexpr std::size_t kHeader = 13;
constexpr std::uint32_t kTransportMagic = 0x31504644; // DFP1
constexpr std::uint32_t kWindow = 64;
// Retries back off from 80 to 400 ms: a short Wi-Fi stall must not drop a player, and about
// 10 s of silence in total matches the session timeout (kPeerTimeoutMs).
constexpr std::uint64_t kRetryMs = 80, kMaxRetryMs = 400, kForgetMs = 20000;
constexpr unsigned kMaxRetries = 27;
enum class Frame : std::uint8_t { datagram, reliable, ack };

bool startWinsock() {
    // Winsock stays available until process exit, including across session restarts.
    static const bool started = [] {
        WSADATA data{};
        return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    return started;
}

sockaddr_in socketAddress(Endpoint endpoint) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(endpoint.ip);
    address.sin_port = htons(endpoint.port);
    return address;
}

class WindowsDatagram final : public IDatagramSocket {
public:
    ~WindowsDatagram() override { close(); }

    bool bind(std::uint16_t port, bool discovery) override {
        close();
        if (!startWinsock()) return false;
        socket_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (socket_ == INVALID_SOCKET) return false;
        const BOOL enabled = TRUE;
        const auto* flag = reinterpret_cast<const char*>(&enabled);
        const auto address = socketAddress({0, port});
        u_long nonblocking = 1;
        const bool configured = discovery ?
            setsockopt(socket_, SOL_SOCKET, SO_REUSEADDR, flag, sizeof(enabled)) == 0 &&
            setsockopt(socket_, SOL_SOCKET, SO_BROADCAST, flag, sizeof(enabled)) == 0 :
            setsockopt(socket_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, flag, sizeof(enabled)) == 0;
        if (!configured || ::bind(socket_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) ||
            ioctlsocket(socket_, FIONBIO, &nonblocking)) {
            close();
            return false;
        }
        BOOL reset = FALSE;
        DWORD returned{};
        WSAIoctl(socket_, SIO_UDP_CONNRESET, &reset, sizeof(reset), nullptr, 0, &returned, nullptr, nullptr);
        return true;
    }

    void close() override {
        if (socket_ != INVALID_SOCKET) closesocket(std::exchange(socket_, INVALID_SOCKET));
    }

    bool send(Endpoint to, std::span<const std::uint8_t> bytes) override {
        const auto address = socketAddress(to);
        const int length = static_cast<int>(bytes.size());
        return sendto(socket_, reinterpret_cast<const char*>(bytes.data()), length, 0,
            reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == length;
    }

    std::optional<Datagram> receive() override {
        std::array<std::uint8_t, kMaxPacket + kHeader> bytes{};
        sockaddr_in from{};
        int fromLength = sizeof(from);
        const int length = recvfrom(socket_, reinterpret_cast<char*>(bytes.data()),
            static_cast<int>(bytes.size()), 0, reinterpret_cast<sockaddr*>(&from), &fromLength);
        if (length <= 0) return std::nullopt;
        return Datagram{{ntohl(from.sin_addr.s_addr), ntohs(from.sin_port)},
                        {bytes.begin(), bytes.begin() + length}};
    }

private:
    SOCKET socket_{INVALID_SOCKET};
};

void put32(std::vector<std::uint8_t>& bytes, std::uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) bytes.push_back(static_cast<std::uint8_t>(value >> shift));
}

std::uint32_t get32(std::span<const std::uint8_t> bytes) {
    return std::uint32_t(bytes[0]) | std::uint32_t(bytes[1]) << 8 |
        std::uint32_t(bytes[2]) << 16 | std::uint32_t(bytes[3]) << 24;
}

std::vector<std::uint8_t> frame(Frame kind, std::uint32_t stream, std::uint32_t seq,
                                std::span<const std::uint8_t> payload = {}) {
    std::vector<std::uint8_t> bytes;
    bytes.reserve(kHeader + payload.size());
    put32(bytes, kTransportMagic);
    bytes.push_back(static_cast<std::uint8_t>(kind));
    put32(bytes, stream);
    put32(bytes, seq);
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

std::uint32_t nextStream() {
    static std::atomic_uint32_t stream{static_cast<std::uint32_t>(
        std::chrono::steady_clock::now().time_since_epoch().count())};
    auto next = ++stream;
    if (next == 0) next = ++stream;
    return next;
}
} // namespace

std::optional<Endpoint> resolveEndpoint(std::string_view host, std::uint16_t port) {
    if (!startWinsock() || !port || host.empty() || host.find('\0') != std::string_view::npos) return std::nullopt;
    const std::string name(host);
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* result{};
    if (getaddrinfo(name.c_str(), nullptr, &hints, &result)) return std::nullopt;
    const auto* address = reinterpret_cast<const sockaddr_in*>(result->ai_addr);
    const Endpoint endpoint{ntohl(address->sin_addr.s_addr), port};
    freeaddrinfo(result);
    return endpoint;
}

std::string toString(Endpoint endpoint) {
    const auto address = socketAddress(endpoint);
    char ip[INET_ADDRSTRLEN]{};
    if (!inet_ntop(AF_INET, &address.sin_addr, ip, sizeof(ip))) return {};
    return std::string(ip) + ":" + std::to_string(endpoint.port);
}

std::unique_ptr<IDatagramSocket> makeUdpSocket() { return std::make_unique<WindowsDatagram>(); }

UdpTransport::UdpTransport(std::unique_ptr<IDatagramSocket> socket) : socket_(std::move(socket)) {}

bool UdpTransport::open(std::uint16_t port) {
    close();
    stats_ = {};
    return socket_->bind(port, false);
}

void UdpTransport::close() {
    peers_.clear();
    failures_.clear();
    socket_->close();
}

UdpTransport::Peer* UdpTransport::getPeer(Endpoint address, std::uint64_t now) {
    auto entry = peers_.find(address);
    if (entry != peers_.end()) return &entry->second;
    if (peers_.size() >= 64) {
        const auto reusable = std::find_if(peers_.begin(), peers_.end(), [](const auto& entry) {
            const auto& peer = entry.second;
            return peer.retireAt && peer.pending.empty() && peer.queued.empty();
        });
        if (reusable == peers_.end()) return nullptr;
        peers_.erase(reusable);
    }
    auto& peer = peers_[address];
    peer.stream = nextStream();
    peer.seen = now;
    return &peer;
}

bool UdpTransport::write(Endpoint to, std::span<const std::uint8_t> bytes) {
    if (!socket_->send(to, bytes)) return false;
    ++stats_.sent;
    stats_.bytesSent += bytes.size();
    return true;
}

void UdpTransport::fail(Endpoint address) {
    if (std::find(failures_.begin(), failures_.end(), address) == failures_.end()) failures_.push_back(address);
}

void UdpTransport::flush(Endpoint to, Peer& peer, std::uint64_t now) {
    while (!peer.queued.empty()) {
        // Keep the entire outstanding sequence range inside the receiver's window.
        if (!peer.pending.empty() && peer.nextOut - peer.pending.begin()->first >= kWindow) break;
        const auto seq = peer.nextOut++;
        auto bytes = frame(Frame::reliable, peer.stream, seq, peer.queued.front());
        peer.queued.pop_front();
        write(to, bytes);
        peer.pending.emplace(seq, Pending{std::move(bytes), now, 0});
    }
}

bool UdpTransport::send(Endpoint to, const Packet& packet, std::uint64_t now) {
    auto payload = encode(packet);
    if (payload.empty()) return false;
    if (!reliable(packet.message)) return write(to, frame(Frame::datagram, 0, 0, payload));
    auto* peer = getPeer(to, now);
    if (!peer || peer->queued.size() >= 512) {
        fail(to);
        return false;
    }
    peer->queued.push_back(std::move(payload));
    flush(to, *peer, now);
    return true;
}

std::vector<ReceivedPacket> UdpTransport::poll(std::uint64_t now) {
    std::vector<ReceivedPacket> packets;
    for (unsigned count = 0; count < 512; ++count) {
        auto datagram = socket_->receive();
        if (!datagram) break;
        ++stats_.received;
        stats_.bytesReceived += datagram->bytes.size();
        const auto bytes = std::span(datagram->bytes);
        if (bytes.size() < kHeader || get32(bytes) != kTransportMagic) continue;
        const auto kind = static_cast<Frame>(bytes[4]);
        const auto stream = get32(bytes.subspan(5));
        const auto seq = get32(bytes.subspan(9));
        if (kind == Frame::ack) {
            const auto entry = peers_.find(datagram->from);
            if (bytes.size() == kHeader && entry != peers_.end() && entry->second.stream == stream) {
                entry->second.seen = now;
                entry->second.pending.erase(seq);
                flush(datagram->from, entry->second, now);
            }
            continue;
        }
        if (kind != Frame::datagram && kind != Frame::reliable) continue;
        auto packet = decode(bytes.subspan(kHeader));
        if (!packet || reliable(packet->message) != (kind == Frame::reliable)) continue;

        if (kind == Frame::datagram) {
            if (const auto entry = peers_.find(datagram->from); entry != peers_.end()) entry->second.seen = now;
            packets.push_back({datagram->from, std::move(*packet)});
            continue;
        }

        if (stream == 0) continue;
        const auto existing = peers_.find(datagram->from);
        const bool startsJoin = seq == 1 && std::holds_alternative<JoinRequest>(packet->message);
        if (existing == peers_.end()) {
            if (!startsJoin) continue;
        } else if (existing->second.retireAt && startsJoin && existing->second.incomingStream != stream) {
            peers_.erase(existing);
        }
        auto* peer = getPeer(datagram->from, now);
        if (!peer || (peer->incomingStream != 0 && peer->incomingStream != stream)) continue;
        const auto distance = seq - peer->nextIn;
        const bool alreadyDelivered = newer(peer->nextIn, seq);
        if (!alreadyDelivered && distance >= kWindow) continue;
        peer->incomingStream = stream;
        peer->seen = now;
        write(datagram->from, frame(Frame::ack, stream, seq));
        if (alreadyDelivered) continue;
        peer->buffered.try_emplace(seq, std::move(*packet));
        for (;;) {
            auto next = peer->buffered.extract(peer->nextIn);
            if (next.empty()) break;
            ++peer->nextIn;
            packets.push_back({datagram->from, std::move(next.mapped())});
        }
    }

    for (auto entry = peers_.begin(); entry != peers_.end();) {
        auto& [address, peer] = *entry;
        bool exhausted{};
        for (auto& [seq, pending] : peer.pending) {
            (void)seq;
            if (now - pending.sentAt < std::min(kRetryMs << std::min(pending.retries, 3u), kMaxRetryMs)) continue;
            if (pending.retries == kMaxRetries) {
                ++stats_.dropped;
                exhausted = true;
                break;
            }
            write(address, pending.bytes);
            ++stats_.retransmissions;
            ++pending.retries;
            pending.sentAt = now;
        }
        if (exhausted || (peer.retireAt && now >= peer.retireAt) || now - peer.seen >= kForgetMs) {
            if (exhausted) fail(address);
            entry = peers_.erase(entry);
        } else {
            ++entry;
        }
    }
    return packets;
}

void UdpTransport::retire(Endpoint address, std::uint64_t now) {
    if (const auto entry = peers_.find(address); entry != peers_.end()) entry->second.retireAt = now + 2000;
}

std::vector<Endpoint> UdpTransport::takeFailures() { return std::exchange(failures_, {}); }
} // namespace df::net
