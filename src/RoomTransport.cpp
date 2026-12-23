#include "RoomTransport.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#endif

#include <ixwebsocket/IXHttpClient.h>
#include <ixwebsocket/IXNetSystem.h>
#include <ixwebsocket/IXWebSocketServer.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <map>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace StageFive {
namespace {
using Kind = NetworkEvent::Kind;
using StageAsset::Json;

struct NetworkLifetime {
    NetworkLifetime()
    {
        if (!ix::initNetSystem()) {
            throw std::runtime_error("Socket initialization failed");
        }
    }
    ~NetworkLifetime() { ix::uninitNetSystem(); }
};

bool PrivateAddress(std::uint32_t ip)
{
    return (ip >> 24) == 10 || (ip >> 20) == 0xac1 || (ip >> 16) == 0xc0a8;
}

constexpr std::uint32_t loopback = 0x7f000001;

// Accept a numeric endpoint only. No user info, path, arbitrary DNS target or redirect.
std::uint32_t Address(const std::string& endpoint)
{
    const auto split = endpoint.find(':');
    if (split == std::string::npos || split > 15 || endpoint.find('\0') != std::string::npos) {
        return 0;
    }
    int port = 0;
    const auto end = endpoint.data() + endpoint.size();
    const auto parsed = std::from_chars(endpoint.data() + split + 1, end, port);
    in_addr addr{};
    if (parsed.ec != std::errc{} || parsed.ptr != end || port < 1 || port > 65535 ||
        inet_pton(AF_INET, endpoint.substr(0, split).c_str(), &addr) != 1) {
        return 0;
    }
    const auto ip = ntohl(addr.s_addr);
    return PrivateAddress(ip) || ip == loopback ? ip : 0;
}

struct Interface {
    std::uint32_t ip = 0, mask = 0;

    bool Contains(std::uint32_t peer) const
    {
        if (ip == loopback) {
            return peer == loopback;
        }
        return PrivateAddress(ip) && PrivateAddress(peer) && mask &&
            (ip & mask) == (peer & mask) && (peer & ~mask) && (peer | mask) != 0xffffffffu;
    }
};

// Ethernet and Wi-Fi only. VPN and tunnel adapters do not lead to the local network.
std::vector<Interface> Interfaces()
{
    std::vector<Interface> result;
#ifdef _WIN32
    ULONG size = 0;
    GetAdaptersAddresses(AF_INET, 0, nullptr, nullptr, &size);
    std::vector<unsigned char> bytes(size);
    auto* first = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(bytes.data());
    if (GetAdaptersAddresses(AF_INET, 0, nullptr, first, &size) == NO_ERROR) {
        for (auto* item = first; item; item = item->Next) {
            if (item->OperStatus != IfOperStatusUp || (item->IfType != IF_TYPE_ETHERNET_CSMACD &&
                item->IfType != IF_TYPE_IEEE80211)) {
                continue;
            }
            for (auto* a = item->FirstUnicastAddress; a; a = a->Next) {
                const auto length = a->OnLinkPrefixLength;
                if (length == 0 || length > 32 || a->Address.lpSockaddr->sa_family != AF_INET) {
                    continue;
                }
                const auto ip = reinterpret_cast<sockaddr_in*>(a->Address.lpSockaddr)->sin_addr.s_addr;
                result.push_back({ntohl(ip), 0xffffffffu << (32 - length)});
            }
        }
    }
#else
    ifaddrs* first = nullptr;
    if (getifaddrs(&first) == 0) {
        const std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> addresses(first, freeifaddrs);
        for (auto* item = first; item; item = item->ifa_next) {
            if (!item->ifa_addr || !item->ifa_netmask || item->ifa_addr->sa_family != AF_INET ||
                !(item->ifa_flags & IFF_UP) || (item->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT))) {
                continue;
            }
            const std::string name = item->ifa_name;
            if (name.rfind("eth", 0) && name.rfind("en", 0) && name.rfind("wl", 0)) {
                continue;
            }
            result.push_back({ntohl(reinterpret_cast<sockaddr_in*>(item->ifa_addr)->sin_addr.s_addr),
                ntohl(reinterpret_cast<sockaddr_in*>(item->ifa_netmask)->sin_addr.s_addr)});
        }
    }
#endif
    return result;
}

Interface FindInterface(std::uint32_t server)
{
    if (server == loopback) {
        return {loopback, 0xffffffffu};
    }
    for (const auto& lan : Interfaces()) {
        if (lan.Contains(server)) {
            return lan;
        }
    }
    return {};
}

std::string Text(std::uint32_t ip)
{
    in_addr address{};
    address.s_addr = htonl(ip);
    char text[INET_ADDRSTRLEN]{};
    return inet_ntop(AF_INET, &address, text, sizeof(text)) ? text : "";
}

Json ParseFrame(const std::string& text)
{
    return text.size() <= maxMessageBytes ? ParseNetworkObject(text) : Json{};
}

int Priority(const NetworkEvent& event, SocketId server)
{
    const bool control = event.socket == server || !event.socket;
    if (event.kind != Kind::Message) {
        return control ? 3 : 2;
    }
    const auto& type = event.data.at("type");
    if (type == "player_input") {
        return event.data.contains("jumpPressed") && event.data.at("jumpPressed") == true ? 1 : 0;
    }
    if (type == "world_snapshot") {
        return event.data.contains("result") ? 2 : 0;
    }
    if (type == "chat" || type == "players_snapshot") {
        return 0;
    }
    if (type == "game_event" || type == "snapshot_chunk") {
        return 1;
    }
    if (!control) {
        return type == "direct_hello" || type == "direct_ack" ? 2 : 0;
    }
    if (type == "pong" || type == "vote_update" || type == "ready_update") {
        return 2;
    }
    return type == "welcome" || type == "error" || type == "phase_update" || type == "host_assigned" ||
        type == "host_revoked" || type == "match_aborted" || type == "route_denied" || type == "player_left" ||
        type == "route_commit" || type == "direct_ticket" || type == "direct_offer" || type == "match_start" ||
        type == "match_result" ? 3 : 0;
}
}

void NetworkInbox::Push(NetworkEvent event, SocketId server)
{
    constexpr std::size_t capacity = 256;
    if (events.size() == capacity) {
        const auto incoming = Priority(event, server);
        auto victim = events.end();
        int lowest = 3;
        for (auto it = events.begin(); it != events.end(); ++it) {
            const auto priority = Priority(*it, server);
            if (priority < lowest) {
                lowest = priority;
                victim = it;
                if (!lowest) {
                    break;
                }
            }
        }
        ++stats.discarded;
        if (incoming < lowest) {
            return;
        }
        if (victim == events.end()) {
            // Never keep simulating after losing a server authority message.
            overloaded = true;
            return;
        }
        events.erase(victim);
    }
    events.push_back(std::move(event));
    stats.peakQueued = std::max(stats.peakQueued, events.size());
}

std::vector<NetworkEvent> NetworkInbox::Drain(std::chrono::steady_clock::time_point now)
{
    if (std::exchange(overloaded, false)) {
        events.clear();
        return {{Kind::Overloaded}};
    }
    for (auto& event : events) {
        event.queued = now - std::min(now, event.received);
        stats.longestWait = std::max(stats.longestWait,
            std::chrono::duration_cast<std::chrono::microseconds>(event.queued));
    }
    return std::exchange(events, {});
}

Json ParseNetworkObject(const std::string& text)
{
    try {
        auto data = Json::parse(text, [](int depth, auto, auto&) {
            if (depth > 32) {
                throw std::length_error("Excessive network message depth");
            }
            return true;
        }, false);
        return data.is_object() ? std::move(data) : Json{};
    } catch (const std::length_error&) {
        return {};
    }
}

std::vector<std::string> LanAddresses()
{
    std::vector<std::string> result;
    for (const auto& lan : Interfaces()) {
        const auto text = Text(lan.ip);
        if (PrivateAddress(lan.ip) && !text.empty()) {
            result.push_back(text);
        }
    }
    return result;
}

class RoomTransport::State {
public:
    explicit State(const std::string& endpoint) : address(endpoint), lan(FindInterface(Address(endpoint)))
    {
        if (!Address(endpoint)) {
            throw std::invalid_argument("Invalid LAN server address");
        }
    }

    void Push(NetworkEvent event, std::size_t bytes = 0)
    {
        std::lock_guard<std::mutex> lock(mutex);
        inbox.stats.received += bytes;
        inbox.Push(std::move(event), serverId);
    }

    SocketId Register(const std::shared_ptr<ix::WebSocket>& socket)
    {
        const auto id = ++lastId;
        const std::weak_ptr<ix::WebSocket> weak = socket;
        socket->setOnMessageCallback([this, id, weak](const ix::WebSocketMessagePtr& message) {
            switch (message->type) {
            case ix::WebSocketMessageType::Open: {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    sockets[id] = weak;
                }
                Push({Kind::Open, id});
                break;
            }
            case ix::WebSocketMessageType::Message: {
                if (!message->binary) {
                    const auto received = std::chrono::steady_clock::now();
                    auto data = ParseFrame(message->str);
                    if (data.is_object() && data.contains("type") && data.at("type").is_string()) {
                        Push({Kind::Message, id, std::move(data), received}, message->str.size());
                    }
                }
                break;
            }
            case ix::WebSocketMessageType::Close:
            case ix::WebSocketMessageType::Error:
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    sockets.erase(id);
                }
                Push({Kind::Closed, id});
                break;
            default:
                break;
            }
        });
        return id;
    }

    SocketId Connect(std::shared_ptr<ix::WebSocket>& socket, const std::string& url)
    {
        socket = std::make_shared<ix::WebSocket>();
        socket->setUrl(url);
        socket->disableAutomaticReconnection();
        socket->disablePerMessageDeflate();
        socket->setMaxMessageSize(maxMessageBytes);
        socket->setHandshakeTimeout(3);
        socket->setPingInterval(2);
        const auto id = Register(socket);
        if (socket == server) {
            std::lock_guard<std::mutex> lock(mutex);
            serverId = id;
        }
        socket->start();
        return id;
    }

    std::shared_ptr<ix::WebSocket> Find(SocketId id)
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto it = sockets.find(id);
        return it == sockets.end() ? nullptr : it->second.lock();
    }

    NetworkLifetime network;
    const std::string address;
    const Interface lan;
    std::atomic<SocketId> lastId{0};
    std::mutex mutex;
    std::map<SocketId, std::weak_ptr<ix::WebSocket>> sockets;
    SocketId serverId = 0;
    NetworkInbox inbox;
    // Stop workers before destroying the queues captured by their callbacks.
    std::shared_ptr<ix::WebSocket> server, direct;
    std::unique_ptr<ix::WebSocketServer> listener;
    ix::HttpClient http{true};
};

RoomTransport::RoomTransport(const std::string& address) : state(std::make_unique<State>(address))
{
}

RoomTransport::~RoomTransport()
{
    CloseDirect();
    if (state->server) {
        state->server->stop();
    }
}

void RoomTransport::Request(Kind kind)
{
    const bool create = kind == Kind::Created;
#ifdef IXWEBSOCKET_USE_TLS
    const std::string scheme = "https://";
#else
    const std::string scheme = "http://";
#endif
    auto args = state->http.createRequest(scheme + state->address +
        (kind == Kind::Modes ? "/api/modes" : "/api/rooms"), create ? "POST" : "GET");
    args->connectTimeout = args->transferTimeout = 3;
    args->followRedirects = false;
    args->compress = false;
    if (create) {
        args->extraHeaders["Content-Type"] = "application/json";
        args->body = "{}";
    }
    if (!state->http.performRequest(args, [s = state.get(), kind](const ix::HttpResponsePtr& response) {
        auto body = response->statusCode == 200 ? ParseFrame(response->body) : Json{};
        const bool ok = body.is_object();
        s->Push({ok ? kind : Kind::Failed, 0, std::move(body)});
    })) {
        state->Push({Kind::Failed});
    }
}

SocketId RoomTransport::ConnectServer()
{
#ifdef IXWEBSOCKET_USE_TLS
    const std::string scheme = "wss://";
#else
    const std::string scheme = "ws://";
#endif
    return state->Connect(state->server, scheme + state->address + "/ws/jelly");
}

std::optional<std::string> RoomTransport::Listen()
{
    if (!state->lan.ip || state->listener) {
        return {};
    }
    const auto address = Text(state->lan.ip);
    if (address.empty()) {
        return {};
    }
    auto listener = std::make_unique<ix::WebSocketServer>(0, address, 16, 32, 3, AF_INET, 2, 1);
    listener->disablePerMessageDeflate();
    listener->setMaxMessageSize(maxMessageBytes);
    listener->setOnConnectionCallback([s = state.get()](std::weak_ptr<ix::WebSocket> weak, auto connection) {
        if (auto socket = weak.lock()) {
            if (s->lan.Contains(Address(connection->getRemoteIp() + ":1"))) {
                s->Register(socket);
            } else {
                socket->setOnMessageCallback([weak](const auto&) {
                    if (auto rejected = weak.lock()) {
                        rejected->close();
                    }
                });
            }
        }
    });
    if (!listener->listenAndStart()) {
        return {};
    }
    state->listener = std::move(listener);
    return address + ":" + std::to_string(state->listener->getPort());
}

SocketId RoomTransport::ConnectDirect(const std::string& address)
{
    if (state->direct || !state->lan.Contains(Address(address))) {
        return 0;
    }
    return state->Connect(state->direct, "ws://" + address + "/jelly-direct");
}

void RoomTransport::CloseDirect()
{
    if (state->direct) {
        state->direct->stop();
        state->direct.reset();
    }
    if (state->listener) {
        state->listener->stop();
        state->listener.reset();
    }
}

void RoomTransport::Close(SocketId id)
{
    if (const auto socket = state->Find(id)) {
        socket->close();
    }
}

bool RoomTransport::Send(SocketId id, const std::string& text)
{
    const auto socket = state->Find(id);
    if (!socket || text.size() > maxMessageBytes ||
        socket->bufferedAmount() >= 2 * 1024 * 1024 || !socket->sendText(text).success) {
        return false;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    auto& stats = state->inbox.stats;
    (id == state->serverId ? stats.serverSent : stats.directSent) += text.size();
    return true;
}

std::vector<NetworkEvent> RoomTransport::Poll()
{
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->inbox.Drain(std::chrono::steady_clock::now());
}

TransportStats RoomTransport::Stats() const
{
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->inbox.stats;
}
}
