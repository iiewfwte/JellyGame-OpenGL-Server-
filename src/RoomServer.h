#pragma once

#include "RoomRules.h"

#include "ContentSource.h"

#include <functional>
#include <memory>

namespace JellyServer {
struct ServerSettings {
    // 0.0.0.0 accepts connections from other devices. Port 0 picks a free one.
    std::string host = "0.0.0.0";
    int port = 5000;
    RoomSettings room;
    // Replaces the time limit of every mode, for tests.
    std::optional<double> matchSeconds;
    std::chrono::milliseconds joinLimit{5000}, idleLimit{10000};
};

// The whole game server: HTTP and WebSocket on one port, the room and its matches. It runs on its
// own threads and has no console or window, so a console program or a game app can own one.
class RoomServer {
public:
    // Called from the server thread, one line at a time.
    using Log = std::function<void(const std::string&)>;

    // Throws if the content cannot be read or the port is taken.
    RoomServer(StageAsset::ContentSource content, ServerSettings settings, Log log = {});
    // Ends a running match for the clients, then closes their connections.
    ~RoomServer();

    int Port() const;
    // False after an internal error. The server no longer handles rooms then.
    bool Running() const;

private:
    class State;
    std::unique_ptr<State> state;
};
}
