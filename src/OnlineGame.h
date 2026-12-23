#pragma once

#include "OnlinePanel.h"
#include "OnlineMatch.h"

#include <functional>

namespace StageFive {
// A room server that runs inside this app. Releasing it stops the server.
struct HostedServer {
    std::shared_ptr<void> server;
    int port = 0;
};
// Throws if the server cannot start.
using StartServer = std::function<HostedServer()>;

class OnlineGame {
public:
    // Without startServer the app can only join the servers of others.
    OnlineGame(ClientSessionController& sessions, StageAsset::ContentSource content, StartServer startServer = {});
    void Update(TimePoint now, const StageTwo::Input& input, bool assetsReady, const StageTwo::EventSink& report);
    void UpdateUnfocused(TimePoint now, bool assetsReady);
    void Background();
    void LoadFailed();
    TransportStats Stats() const { return transport ? transport->Stats() : TransportStats{}; }
    OnlinePanel panel;

private:
    using Json = StageAsset::Json;
    void Act(const std::string& action, TimePoint now);
    void Receive(const NetworkEvent& event, TimePoint now);
    void Show();
    void Send(const Json& message);
    void Disconnect(std::string reason);

    ClientSessionController& sessions;
    StageAsset::ContentSource content;
    StartServer startServer;
    HostedServer hosted;
    std::string hostedAddresses;
    std::unique_ptr<RoomTransport> transport;
    SocketId server = 0;
    std::unique_ptr<OnlineMatch> match;
    std::string address = "127.0.0.1:5000", nickname, room, localId, phase, mode, notice;
    std::vector<std::string> rooms, modes;
    std::set<std::pair<std::string, Counter>> seen;
    std::size_t roomIndex = 0;
    bool ready = false, pending = false;
    TimePoint nextPing{}, lastReply{}, lastUpdate{};
    std::optional<std::int64_t> outstandingPing;
    std::chrono::milliseconds transit{};
};
}
