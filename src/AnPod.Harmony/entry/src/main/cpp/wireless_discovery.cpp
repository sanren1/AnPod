#include "wireless_discovery.h"
#include "crypto.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <ifaddrs.h>
#include <net/if.h>
#include <poll.h>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>

#include "binding_store.h"
#include "wireless_listener.h"

namespace anpod {
namespace {
using Clock = std::chrono::steady_clock;
constexpr uint16_t kPort = 49772;
bool header(std::span<const uint8_t> bytes, uint8_t version, uint8_t kind) {
    return bytes.size() >= 24 && std::memcmp(bytes.data(), "ANPD", 4) == 0 && bytes[4] == version &&
           bytes[5] == kind && bytes[6] == 0 && bytes[7] == 0 &&
           std::any_of(bytes.begin() + 8, bytes.begin() + 24, [](uint8_t b) { return b != 0; });
}

struct Lan { uint32_t address, mask; };
std::vector<Lan> readNetworks() {
    ifaddrs* interfaces = nullptr;
    std::vector<Lan> result;
    if (getifaddrs(&interfaces) != 0) {
        ANPOD_WIRELESS_LOG("getifaddrs failed", errno);
        return result;
    }
    for (auto* it = interfaces; it; it = it->ifa_next) {
        if (!it->ifa_addr || !it->ifa_netmask || it->ifa_addr->sa_family != AF_INET ||
            !(it->ifa_flags & IFF_UP) || !(it->ifa_flags & IFF_BROADCAST)) continue;
        auto addr = reinterpret_cast<sockaddr_in*>(it->ifa_addr)->sin_addr.s_addr;
        auto ip = ntohl(addr);
        if (ip >> 24 != 10 && ip >> 20 != 0xac1 && ip >> 16 != 0xc0a8) continue;
        auto mask = reinterpret_cast<sockaddr_in*>(it->ifa_netmask)->sin_addr.s_addr;
        if (mask && ntohl(mask) <= 0xfffffffc) result.push_back({addr, mask});
    }
    freeifaddrs(interfaces);
    return result;
}

// Interfaces change rarely; one getifaddrs per second instead of one per datagram or accepted connection.
std::vector<Lan> networks() {
    static std::mutex mutex;
    static std::vector<Lan> cached;
    static Clock::time_point readAt{};
    std::lock_guard lock(mutex);
    if (readAt == Clock::time_point{} || Clock::now() - readAt >= std::chrono::seconds(1)) {
        cached = readNetworks();
        readAt = Clock::now();
    }
    return cached;
}

sockaddr_in endpoint(uint32_t address, uint16_t port) {
    sockaddr_in target{};
    target.sin_family = AF_INET;
    target.sin_addr.s_addr = address;
    target.sin_port = htons(port);
    return target;
}

bool sendPacket(int fd, std::span<const uint8_t> bytes, const sockaddr_in& dest) {
    return sendto(fd, bytes.data(), bytes.size(), 0, reinterpret_cast<const sockaddr*>(&dest), sizeof(dest)) ==
           static_cast<ssize_t>(bytes.size());
}
}  // namespace

bool onPrivateLan(uint32_t local, uint32_t peer) {
    auto lans = networks();
    return std::any_of(lans.begin(), lans.end(),
                       [&](Lan lan) { return lan.address == local && ((local ^ peer) & lan.mask) == 0; });
}

std::optional<std::array<uint8_t, 50>> authenticatedCandidate(const BindingMaterial& binding,
    std::span<const uint8_t> probe, uint16_t controlPort) {
    if (probe.size() != 50 || !header(probe, 3, 6) || probe[24] || probe[25] || !controlPort) return {};
    auto record = binding.encode();
    auto secret = std::span(record).last<32>();
    auto mac = [&](std::string_view label, bool withNonce, bool withPort) {
        Bytes input(label.begin(), label.end());
        if (withNonce) {
            input.insert(input.end(), probe.begin() + 8, probe.begin() + 24);
            input.insert(input.end(), probe.begin() + 26, probe.begin() + 34);
        }
        if (withPort) {
            input.push_back(static_cast<uint8_t>(controlPort >> 8));
            input.push_back(static_cast<uint8_t>(controlPort));
        }
        return hmacSha256(secret, input);
    };
    auto tag = mac("anpod-discovery-tag-v3", false, false);
    std::optional<std::array<uint8_t, 50>> response;
    if (constantTimeEqual(std::span(tag).first<8>(), probe.subspan(26, 8))) {
        auto expected = mac("anpod-probe-v3", true, false);
        if (constantTimeEqual(std::span(expected).first<16>(), probe.last<16>())) {
            auto& out = response.emplace();
            std::copy_n(probe.begin(), 34, out.begin());
            out[5] = 7;
            out[24] = static_cast<uint8_t>(controlPort >> 8);
            out[25] = static_cast<uint8_t>(controlPort);
            auto signature = mac("anpod-candidate-v3", true, true);
            std::copy_n(signature.begin(), 16, out.begin() + 34);
        }
    }
    secureZero(record.data(), record.size());
    return response;
}

std::optional<std::array<uint8_t, 26>> connectionOffer(std::span<const uint8_t> candidate,
    const Nonce16& intent, uint16_t controlPort) {
    if (candidate.size() != 26 || !header(candidate, 2, 4) ||
        ((candidate[24] << 8) | candidate[25]) != kPort ||
        !std::equal(intent.begin(), intent.end(), candidate.begin() + 8) || !controlPort) return {};
    std::array<uint8_t, 26> offer{};
    std::copy_n(candidate.begin(), 24, offer.begin());
    offer[5] = 5;
    offer[24] = static_cast<uint8_t>(controlPort >> 8);
    offer[25] = static_cast<uint8_t>(controlPort);
    return offer;
}

WirelessDiscovery::~WirelessDiscovery() { stop(); }

bool WirelessDiscovery::start(uint16_t controlPort) {
    stop();
    auto ids = BindingStore::list();
    if (!ids || ids->empty() || !controlPort) return false;
    std::vector<BindingMaterial> bindings;
    for (const auto& id : *ids) {
        std::optional<BindingMaterial> material;
        if (!BindingStore::find(id, material)) return false;
        if (material) bindings.push_back(*material);
    }
    if (bindings.empty()) return false;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        ANPOD_WIRELESS_LOG("discovery socket failed", errno);
        return false;
    }
    int enabled = 1;
    auto address = endpoint(INADDR_ANY, kPort);
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled)) < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &enabled, sizeof(enabled)) < 0 ||
        setsockopt(fd, IPPROTO_IP, IP_PKTINFO, &enabled, sizeof(enabled)) < 0 ||
        bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0) {
        ANPOD_WIRELESS_LOG("discovery bind failed", errno);
        close(fd);
        return false;
    }
    socket_ = fd;
    port_ = controlPort;
    size_t bindingCount = bindings.size();
    {
        std::lock_guard lock(bindingsMutex_);
        bindings_ = std::move(bindings);
    }
    running_ = true;
    worker_ = std::thread(&WirelessDiscovery::serve, this);
    ANPOD_WIRELESS_LOG("discovery started, bindings", bindingCount);
    return true;
}

void WirelessDiscovery::sendIntentProbeLocked() {
    std::array<uint8_t, 24> probe{'A', 'N', 'P', 'D', 2, 3};
    std::copy(intent_.begin(), intent_.end(), probe.begin() + 8);
    for (auto lan : networks()) {
        if (sendPacket(socket_, probe, endpoint(lan.address | ~lan.mask, kPort))) {
            if (std::find(searchAddresses_.begin(), searchAddresses_.end(), lan.address) == searchAddresses_.end()) {
                searchAddresses_.push_back(lan.address);
            }
        } else {
            ANPOD_WIRELESS_LOG("intent probe send failed", errno);
        }
    }
}

bool WirelessDiscovery::request(const Id16& selectedHost, const Nonce16& intent) {
    if (!running_ || intent == Nonce16{}) return false;
    {
        std::lock_guard lock(bindingsMutex_);
        if (std::none_of(bindings_.begin(), bindings_.end(),
                         [&](const auto& binding) { return binding.hostId() == selectedHost; })) {
            return false;
        }
    }
    std::lock_guard lock(intentMutex_);
    expires_ = {};
    nextProbeRetry_ = {};
    offered_.clear();
    searchAddresses_.clear();
    intent_ = intent;
    sendIntentProbeLocked();
    ANPOD_WIRELESS_LOG("intent probe sent, networks", searchAddresses_.size());
    if (!searchAddresses_.empty()) {
        auto now = Clock::now();
        expires_ = now + std::chrono::seconds(10);
        nextProbeRetry_ = now + std::chrono::milliseconds(1200);
    } else {
        intent_ = {};
    }
    return !searchAddresses_.empty();
}

void WirelessDiscovery::cancelRequest() {
    std::lock_guard lock(intentMutex_);
    expires_ = {};
    nextProbeRetry_ = {};
    intent_ = {};
    offered_.clear();
    searchAddresses_.clear();
}

void WirelessDiscovery::removeBinding(const Id16& hostId) {
    std::lock_guard lock(bindingsMutex_);
    bindings_.erase(std::remove_if(bindings_.begin(), bindings_.end(),
                                   [&](const BindingMaterial& b) { return b.hostId() == hostId; }),
                    bindings_.end());
}

void WirelessDiscovery::serve() {
    pollfd input{socket_, POLLIN, 0};
    auto nextAuth = Clock::time_point{};
    while (running_) {
        {
            std::lock_guard lock(intentMutex_);
            auto now = Clock::now();
            if (expires_ != Clock::time_point{} && offered_.empty() && now < expires_ &&
                nextProbeRetry_ != Clock::time_point{} && now >= nextProbeRetry_) {
                sendIntentProbeLocked();
                nextProbeRetry_ = now + std::chrono::milliseconds(1200);
            }
        }
        int ready = poll(&input, 1, 100);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0 || (input.revents & (POLLNVAL | POLLERR | POLLHUP))) {
            ANPOD_WIRELESS_LOG("discovery poll failed", ready < 0 ? errno : input.revents);
            break;
        }
        if (!ready) continue;
        std::array<uint8_t, 64> buffer{};
        sockaddr_in peer{};
        alignas(cmsghdr) char ancillary[CMSG_SPACE(sizeof(in_pktinfo))]{};
        iovec payload{buffer.data(), buffer.size()};
        msghdr message{};
        message.msg_name = &peer;
        message.msg_namelen = sizeof(peer);
        message.msg_iov = &payload;
        message.msg_iovlen = 1;
        message.msg_control = ancillary;
        message.msg_controllen = sizeof(ancillary);
        auto size = recvmsg(socket_, &message, 0);
        if (size != 26 && size != 50) continue;
        auto* info = CMSG_FIRSTHDR(&message);
        if (!info || info->cmsg_level != IPPROTO_IP || info->cmsg_type != IP_PKTINFO ||
            info->cmsg_len < CMSG_LEN(sizeof(in_pktinfo))) {
            ANPOD_WIRELESS_LOG("datagram without pktinfo", size);
            continue;
        }
        in_pktinfo incoming{};
        std::memcpy(&incoming, CMSG_DATA(info), sizeof(incoming));
        auto local = incoming.ipi_spec_dst.s_addr;
        auto packet = std::span(buffer).first(static_cast<size_t>(size));
        if (!onPrivateLan(local, peer.sin_addr.s_addr)) {
            ANPOD_WIRELESS_LOG("datagram off the local subnet", size);
            continue;
        }
        if (size == 50 && Clock::now() >= nextAuth) {
            std::lock_guard lock(bindingsMutex_);
            for (const auto& binding : bindings_) {
                auto response = authenticatedCandidate(binding, packet, port_);
                if (!response) continue;
                ANPOD_WIRELESS_LOG("presence answered", sendPacket(socket_, *response, peer) ? 0 : errno);
                nextAuth = Clock::now() + std::chrono::milliseconds(200);
                break;
            }
        } else if (size == 26) {
            std::lock_guard lock(intentMutex_);
            if (Clock::now() >= expires_ || offered_.size() >= 16 ||
                std::find(searchAddresses_.begin(), searchAddresses_.end(), local) == searchAddresses_.end() ||
                std::find(offered_.begin(), offered_.end(), peer.sin_addr.s_addr) != offered_.end()) continue;
            auto offer = connectionOffer(packet, intent_, port_);
            if (offer && sendPacket(socket_, *offer, endpoint(peer.sin_addr.s_addr, kPort))) {
                offered_.push_back(peer.sin_addr.s_addr);
                ANPOD_WIRELESS_LOG("offer sent", offered_.size());
            }
        }
    }
    running_ = false;
}

void WirelessDiscovery::stop() {
    running_ = false;
    if (worker_.joinable()) worker_.join();
    if (socket_ >= 0) close(socket_);
    socket_ = -1;
    {
        std::lock_guard lock(bindingsMutex_);
        bindings_.clear();
    }
    {
        std::lock_guard lock(intentMutex_);
        expires_ = {};
        nextProbeRetry_ = {};
        intent_ = {};
        offered_.clear();
        searchAddresses_.clear();
    }
}
}  // namespace anpod
