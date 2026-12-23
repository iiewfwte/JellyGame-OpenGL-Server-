#pragma once

#include "ContentSource.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace StageFive {
using SocketId = std::uint64_t;
inline constexpr std::size_t maxMessageBytes = 65536;
StageAsset::Json ParseNetworkObject(const std::string& text);
// Addresses of this device that others on its network can enter in the app.
std::vector<std::string> LanAddresses();

struct NetworkEvent {
    enum class Kind { Open, Message, Closed, Rooms, Modes, Created, Failed, Overloaded };
    Kind kind;
    SocketId socket = 0;
    StageAsset::Json data;
    std::chrono::steady_clock::time_point received = std::chrono::steady_clock::now();
    std::chrono::steady_clock::duration queued{};
};

struct TransportStats {
    std::size_t peakQueued = 0, discarded = 0;
    std::chrono::microseconds longestWait{};
    std::uint64_t directSent = 0, serverSent = 0, received = 0;
};

// The transport serializes access under its callback mutex. Keep the remaining
// messages in arrival order even when a slow frame forces us to shed updates.
class NetworkInbox {
public:
    void Push(NetworkEvent event, SocketId server);
    std::vector<NetworkEvent> Drain(std::chrono::steady_clock::time_point now);
    TransportStats stats;
private:
    std::vector<NetworkEvent> events;
    bool overloaded = false;
};

// Socket IDs are process-local and never taken from a received player ID.
class RoomTransport {
public:
    explicit RoomTransport(const std::string& address);
    ~RoomTransport();
    void Request(NetworkEvent::Kind kind);
    SocketId ConnectServer();
    std::optional<std::string> Listen();
    SocketId ConnectDirect(const std::string& address);
    void CloseDirect();
    void Close(SocketId socket);
    bool Send(SocketId socket, const std::string& text);
    std::vector<NetworkEvent> Poll();
    TransportStats Stats() const;

private:
    class State;
    std::unique_ptr<State> state;
};
}
