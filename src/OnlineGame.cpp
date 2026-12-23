#include "OnlineGame.h"

#include "ModeRules.h"

#include <algorithm>
#include <random>
#include <stdexcept>
#include <utility>

namespace StageFive {
using namespace std::chrono_literals;
using Kind = NetworkEvent::Kind;

namespace {
std::string Nickname()
{
    return "JELLY" + std::to_string(1000 + std::random_device{}() % 9000);
}
}

OnlineGame::OnlineGame(ClientSessionController& sessions, StageAsset::ContentSource content, StartServer startServer)
    : sessions(sessions), content(std::move(content)), startServer(std::move(startServer)), nickname(Nickname())
{
}

void OnlineGame::Disconnect(std::string reason)
{
    match.reset();
    transport.reset();
    hosted = {};
    hostedAddresses.clear();
    sessions.StopSession();
    server = 0;
    seen.clear();
    rooms.clear();
    modes.clear();
    localId.clear();
    room.clear();
    mode.clear();
    phase.clear();
    roomIndex = 0;
    ready = pending = false;
    panel.action.clear();
    nextPing = {};
    outstandingPing.reset();
    transit = {};
    notice = std::move(reason);
}

void OnlineGame::Send(const Json& message)
{
    if (!transport->Send(server, message.dump())) {
        throw OnlineError("ROOM SEND FAILED");
    }
}

void OnlineGame::Act(const std::string& action, TimePoint now)
{
    if (action == "open") {
        panel.active = true;
        sessions.StopSession();
        notice.clear();
    } else if (action == "back") {
        const bool exit = !transport;
        Disconnect({});
        panel.active = !exit;
    } else if (!transport) {
        if (action == "list" || (action == "host" && startServer)) {
            auto target = address;
            if (action == "host") {
                try {
                    hosted = startServer();
                } catch (const std::exception& error) {
                    notice = error.what();
                    return;
                }
                const auto port = ":" + std::to_string(hosted.port);
                for (const auto& lan : LanAddresses()) {
                    hostedAddresses += (hostedAddresses.empty() ? "" : "  ") + lan + port;
                }
                target = "127.0.0.1" + port;
            }
            try {
                transport = std::make_unique<RoomTransport>(target);
            } catch (const std::invalid_argument&) {
                notice = "CHECK LAN IP AND PORT";
                return;
            }
            transport->Request(Kind::Modes);
            transport->Request(Kind::Rooms);
            pending = true;
            notice = "CONNECTING";
        } else if (action == "name") {
            nickname = Nickname();
        } else if (action == "clear") {
            address.clear();
        } else if (action == "del" && !address.empty()) {
            address.pop_back();
        } else if (action.size() == 1 && address.size() < 21) {
            address += action;
        }
    } else if (!server && !pending) {
        if (action == "create") {
            transport->Request(Kind::Created);
            pending = true;
        } else if (action == "refresh") {
            transport->Request(Kind::Rooms);
            pending = true;
        } else if (action == "next" && !rooms.empty()) {
            roomIndex = (roomIndex + 1) % rooms.size();
        } else if (action == "join" && !rooms.empty()) {
            room = rooms.at(roomIndex);
            server = transport->ConnectServer();
            lastReply = now;
            notice = "JOINING";
        }
    } else if (!localId.empty() && !match) {
        if (phase == "waiting" && action == "ready") {
            Send({{"type", "ready_vote"}, {"ready", !ready}});
        } else if (phase == "voting" && std::find(modes.begin(), modes.end(), action) != modes.end()) {
            Send({{"type", "vote_mode"}, {"modeId", action}});
            mode = action;
        } else if (action == "hello") {
            Send({{"type", "chat"}, {"content", "HELLO!"}});
        }
    } else if (match && match->Finished() && action == "room") {
        match.reset();
        ready = false;
        notice.clear();
    }
}

void OnlineGame::Receive(const NetworkEvent& event, TimePoint now)
{
    const auto& data = event.data;
    if (event.kind == Kind::Failed) {
        throw OnlineError("ROOM REQUEST FAILED");
    }
    if (event.kind == Kind::Overloaded) {
        throw OnlineError("CONTROL QUEUE FULL");
    }
    if (event.kind == Kind::Closed && event.socket == server) {
        throw OnlineError(localId.empty() ? "JOIN FAILED" : "CONNECTION LOST");
    }
    if (event.kind == Kind::Modes) {
        for (const auto& item : data.at("modes")) {
            const std::string id = item.at("id");
            if (JellyCore::SupportedMode(id)) {
                modes.push_back(id);
            }
        }
    } else if (event.kind == Kind::Rooms || event.kind == Kind::Created) {
        pending = false;
        if (event.kind == Kind::Created) {
            roomIndex = rooms.size();
            rooms.push_back(data.at("room").at("id"));
        } else {
            rooms.clear();
            roomIndex = 0;
            for (const auto& item : data.at("rooms")) {
                if (item.value("joinable", false)) {
                    rooms.push_back(item.at("id"));
                }
            }
        }
        notice = rooms.empty() ? "NO OPEN ROOMS" : "";
        if (hosted.server) {
            Act("join", now);
        }
    } else if (event.socket != server) {
        if (match) {
            try {
                match->Handle(event, now);
            } catch (const Json::exception&) {
                transport->Close(event.socket);
            } catch (const std::invalid_argument&) {
                transport->Close(event.socket);
            }
        }
    } else if (event.kind == Kind::Open) {
        Send({{"type", "join"}, {"room", room}, {"nickname", nickname}, {"clientType", "game"},
            {"hostProtocol", 1}, {"mapVersion", "stage9"}, {"canHost", true}});
    } else if (event.kind == Kind::Message) {
        const std::string type = data.at("type");
        if (type == "error") {
            if (localId.empty() || match) {
                throw OnlineError("ROOM DENIED");
            }
            notice = "REQUEST DENIED";
        } else if (type == "pong") {
            const auto sent = data.at("clientTimeMs").get<std::int64_t>();
            if (outstandingPing && sent == *outstandingPing) {
                outstandingPing.reset();
                lastReply = std::max(lastReply, now - event.queued);
                const auto received = std::chrono::duration_cast<std::chrono::milliseconds>(lastReply.time_since_epoch()).count();
                transit = std::chrono::milliseconds(std::max<std::int64_t>(0, received - sent) / 2);
                if (match) {
                    match->SetTransit(transit);
                }
            }
        } else if (type == "welcome" || type == "phase_update" || type == "ready_update" || type == "vote_update") {
            if (data.contains("room") && data.at("room") != room) {
                return;
            }
            if (match && ((data.contains("matchId") && data.at("matchId") != match->Config().matchId) ||
                (data.contains("hostGeneration") && data.at("hostGeneration") != match->Generation()))) {
                return;
            }
            if (type == "welcome" && localId.empty()) {
                localId = data.at("playerId").get<std::string>();
                lastReply = now;
                notice.clear();
            }
            phase = data.value("phase", phase);
            if (data.contains("readyPlayerIds") && data.at("readyPlayerIds").is_array()) {
                const auto& ids = data.at("readyPlayerIds");
                ready = std::find(ids.begin(), ids.end(), localId) != ids.end();
            }
            if (data.contains("selectedModeId") && data.at("selectedModeId").is_string() && phase != "voting") {
                mode = data.at("selectedModeId").get<std::string>();
            }
            if (phase == "waiting") {
                mode.clear();
                if (match && type == "phase_update" && data.contains("phase") && !match->Finished() &&
                    !match->AwaitResult(now)) {
                    match.reset();
                    ready = false;
                    notice = "MATCH CANCELLED";
                }
            }
        } else if (type == "chat") {
            notice = data.value("sender", "") + " : " + data.value("content", "");
        } else if (type == "host_assigned" && !localId.empty() && (!match || match->Finished()) &&
            data.value("roomId", data.value("room", "")) == room) {
            const auto key = std::make_pair(data.at("matchId").get<std::string>(),
                data.at("hostGeneration").get<Counter>());
            if (!seen.insert(key).second) {
                return;
            }
            // The room can start its next match while this player still reads the last results.
            match.reset();
            try {
                match = std::make_unique<OnlineMatch>(*transport, server, sessions, content, data, localId, now, transit);
                notice.clear();
            } catch (const std::exception&) {
                transport->CloseDirect();
                sessions.StopSession();
                Send({{"type", "world_failed"}, {"matchId", key.first}, {"hostGeneration", key.second}});
                notice = "WORLD LOAD FAILED";
            }
        } else if (match) {
            if ((type == "host_revoked" || type == "match_aborted" || type == "route_denied") &&
                data.at("matchId") == match->Config().matchId && data.at("hostGeneration") == match->Generation()) {
                match.reset();
                notice = type == "route_denied" ? "ROUTE DENIED" :
                    type == "host_revoked" ? "HOST AUTHORITY LOST" : "MATCH ABORTED";
                ready = false;
            } else {
                match->Handle(event, now);
            }
        }
    }
}

void OnlineGame::Show()
{
    panel.playing = match && match->Playing();
    panel.loading = match && !panel.playing && !match->Finished();
    panel.buttons.clear();
    panel.hud.clear();
    panel.notice = notice;
    const auto button = [&](std::string action, std::string label, bool selected = false) {
        panel.buttons.push_back({std::move(action), std::move(label), selected});
    };
    if (!transport) {
        panel.title = "LAN SERVER";
        panel.detail = address;
        for (const char c : std::string("123456789.0:")) {
            button(std::string(1, c), std::string(1, c));
        }
        button("del", "DEL");
        button("clear", "CLEAR");
        button("name", nickname);
        button("list", "ROOMS", true);
        if (startServer) {
            button("host", "HOST");
        }
    } else if (localId.empty()) {
        panel.title = "SELECT ROOM";
        panel.detail = rooms.empty() ? address : rooms.at(roomIndex);
        if (!server && !pending) {
            if (!rooms.empty()) {
                button("join", "JOIN", true);
                button("next", "NEXT");
            }
            button("create", "CREATE");
            button("refresh", "REFRESH");
        }
    } else if (!match) {
        panel.title = room + "  /  " + phase;
        panel.detail = nickname + "  " + mode;
        if (phase == "waiting") {
            if (!hostedAddresses.empty()) {
                panel.detail = hostedAddresses;
            }
            button("ready", ready ? "CANCEL READY" : "READY", ready);
        } else if (phase == "voting") {
            for (const auto& id : modes) {
                button(id, id, mode == id);
            }
        }
        button("hello", "HELLO!");
    } else if (match->Finished()) {
        const auto& result = *match->Result();
        panel.title = "RESULTS";
        panel.detail = result.reason;
        for (const auto& entry : result.standings) {
            if (entry.playerId == localId) {
                panel.detail = "RANK " + std::to_string(entry.rank) + "  SCORE " + std::to_string(entry.score);
            }
        }
        button("room", "LOBBY", true);
    } else {
        panel.title = match->Status();
        panel.detail = match->Config().mode;
        if (panel.playing) {
            const auto& world = sessions.GetWorldView();
            const auto& player = world.player;
            panel.hud = panel.title + "  /  " + world.mode + "  /  SCORE " + std::to_string(player.status.score);
            if (player.clearRank) {
                panel.hud = "CLEAR RANK " + std::to_string(player.clearRank);
            } else if (!player.alive) {
                panel.hud = player.respawnAtMs > world.elapsedMs ? "RESPAWNING" : "ELIMINATED";
            } else if (player.shieldUntilMs > world.elapsedMs) {
                panel.hud += "  SHIELD";
            }
        }
    }
    button("back", transport ? "LEAVE" : "BACK");
}

void OnlineGame::Update(TimePoint now, const StageTwo::Input& input, bool assetsReady,
    const StageTwo::EventSink& report)
{
    if (!panel.active && panel.action.empty()) {
        return;
    }
    // Preparing the graphics blocks this thread. The server is not silent then, nobody listens to it.
    const auto blocked = now - std::exchange(lastUpdate, now);
    if (panel.loading && blocked > 1s) {
        lastReply += blocked;
    }
    try {
        if (!panel.action.empty()) {
            Act(std::exchange(panel.action, {}), now);
        }
        if (transport) {
            for (const auto& event : transport->Poll()) {
                Receive(event, now);
            }
            if (server && now - lastReply >= 6s) {
                throw OnlineError(localId.empty() ? "JOIN TIMEOUT" : "SERVER TIMEOUT");
            }
            if (!localId.empty() && now >= nextPing) {
                outstandingPing = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
                Send({{"type", "ping"}, {"clientTimeMs", *outstandingPing}});
                nextPing = now + 2s;
            }
            if (match && match->ResultExpired(now)) {
                match.reset();
                ready = false;
                notice = "RESULT UNAVAILABLE";
            } else if (match) {
                match->Update(now, input, assetsReady, report);
            }
        }
    } catch (const OnlineError& error) {
        Disconnect(error.what());
    } catch (const Json::exception&) {
        Disconnect("INVALID SERVER MESSAGE");
    } catch (const std::invalid_argument&) {
        Disconnect("INVALID GAME DATA");
    } catch (const std::exception&) {
        Disconnect("SESSION ERROR");
    }
    Show();
}

void OnlineGame::UpdateUnfocused(TimePoint now, bool assetsReady)
{
    if (panel.active) {
        // Keep the room heartbeat and host clock alive without consuming UI or game input.
        panel.action.clear();
        Update(now, {}, assetsReady, {});
    }
}

void OnlineGame::Background()
{
    if (server) {
        try {
            if (match) {
                match->Notify("app_background");
            } else {
                Send({{"type", "app_background"}});
            }
        } catch (const std::exception&) {
        }
        // The current server cannot restore a lease after suspension.
        Disconnect("SESSION INTERRUPTED");
        Show();
    }
}

void OnlineGame::LoadFailed()
{
    if (match) {
        try {
            match->Notify("world_failed");
            match.reset();
            notice = "WORLD LOAD FAILED";
        } catch (const std::exception&) {
            Disconnect("CONNECTION LOST");
        }
        Show();
    }
}
}
