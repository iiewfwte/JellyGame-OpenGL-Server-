#include "OnlineGame.h"
#include "GameAudio.h"
#include "GameUi.h"

#include <ixwebsocket/IXHttpServer.h>
#include <ixwebsocket/IXNetSystem.h>

#include <algorithm>
#include <chrono>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

namespace {
using namespace StageFive;
using namespace JellyCore;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using StageAsset::ContentSource;

void Check(bool condition, const std::string& message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void CheckUi(const ContentSource& content, const Json& play)
{
    const auto manifest = content.ReadJson("presentation.json");
    Audio audio(content, manifest.at("clips"), true);
    for (bool touch : {false, true}) {
        ClientSessionController sessions(play);
        OnlineGame game(sessions, content);
        Ui ui(manifest, audio, {}, UserFiles{}, touch);
        const auto sync = [&] {
            game.Update(Clock::now(), {}, true, {});
            // The UI must own the glyph metrics after the supplied JSON is released.
            ui.SyncOnline(game.panel, Json(play.at("font")));
        };
        const auto click = [&](glm::vec2 point) {
            ui.Update({point, true, false, false, true}, 0.016, false);
            ui.Update({point, false, false, false, false}, 0.016, false);
            sync();
        };
        sync();
        ui.SetCaptureView("menu");
        click({0.84f, 0.5f});
        Check(ui.GetScreen() == Screen::Online && !ui.HasWorld(), "Online menu did not open");
        const auto sprites = ui.Draw({}, false, glm::mat4(1), {}, glm::vec2(1));
        Check(std::any_of(sprites.begin(), sprites.end(), [](const auto& sprite) {
            return sprite.primitive == StageTen::Primitive::Glyph && sprite.uvRect.z > 0 && sprite.uvRect.z < 1;
        }), "No font atlas sprites");
        game.panel.playing = true;
        game.panel.hud = "GUEST RELAY  /  CLASSIC  /  SCORE 0";
        ui.SyncOnline(game.panel, play.at("font"));
        StageTwo::Status status;
        status.targetType = static_cast<StageTwo::ColorType>(0);
        status.targetLevel = 4;
        const auto hud = ui.Draw(status, false, glm::mat4(1), {}, glm::vec2(1));
        const auto bar = std::find_if(hud.begin(), hud.end(), [](const auto& sprite) {
            return sprite.hudAnchor == StageTen::HudAnchor::Top && sprite.file.empty() &&
                sprite.tint.a > 0.5f && sprite.tint.a < 1 && sprite.tint.r < 0.1f;
        });
        Check(bar != hud.end() && std::any_of(bar, hud.end(), [](const auto& sprite) {
            return sprite.primitive == StageTen::Primitive::Glyph && sprite.hudAnchor == StageTen::HudAnchor::Top;
        }), "Online HUD missing its background or text");
        sync();
        click({0.38f, 0.2f});
        Check(game.panel.detail.empty(), "Address clear button failed");
        click({0.22f, 0.57f});
        Check(game.panel.detail == "1", "Keypad failed");
        click({0.12f, 0.87f});
        Check(ui.GetScreen() == Screen::Menu && !game.panel.active, "Menu return failed");
        click({0.24f, 0.72f});
        Check(ui.GetScreen() == Screen::Prologue, "Offline entry broken");
    }
}

struct Message {
    std::weak_ptr<ix::WebSocket> socket;
    Json data;
};

class MockRoom {
public:
    MockRoom(const std::string& certificate, const std::string& key, const std::string& mode)
        : mode(mode)
    {
#ifdef IXWEBSOCKET_USE_TLS
        ix::SocketTLSOptions options;
        options.tls = true;
        options.certFile = certificate;
        options.keyFile = key;
        // This mock server does not request client certificates. The app verifies its server.
        options.caFile = "NONE";
        server.setTLSOptions(options);
#endif
        server.setOnConnectionCallback([](const ix::HttpRequestPtr& request, auto) {
            Json body;
            if (request->uri == "/api/modes") {
                body = Json::parse(R"({"modes":[{"id":"classic"},{"id":"eat_battle"},{"id":"survival"},{"id":"color_paint"},{"id":"unsupported"}]})");
            } else if (request->uri == "/api/rooms" && request->method == "POST") {
                body = Json::parse(R"({"room":{"id":"created"}})");
            } else if (request->uri == "/api/rooms") {
                body = Json::parse(R"({"rooms":[{"id":"busy","joinable":false},{"id":"test","joinable":true}]})");
            }
            return std::make_shared<ix::HttpResponse>(200, "OK", ix::HttpErrorCode::Ok,
                ix::WebSocketHttpHeaders{{"Content-Type", "application/json"}}, body.dump());
        });
        static_cast<ix::WebSocketServer&>(server).setOnConnectionCallback([this](std::weak_ptr<ix::WebSocket> weak, auto) {
            auto socket = weak.lock();
            socket->setOnMessageCallback([weak, this](const ix::WebSocketMessagePtr& event) {
                if (event->type == ix::WebSocketMessageType::Message) {
                    std::lock_guard<std::mutex> lock(mutex);
                    messages.push_back({weak, Json::parse(event->str, nullptr, false)});
                }
            });
        });
        Check(server.listenAndStart(), "Cannot bind mock room");
    }

    ~MockRoom() { server.stop(); }

    void Send(const std::string& id, const Json& data)
    {
        const auto client = clients.at(id).lock();
        Check(client && client->sendText(data.dump()).success, "Mock send failed for " + id +
            " / " + data.at("type").get<std::string>());
    }

    void Both(const Json& data)
    {
        Send("host", data);
        Send("guest", data);
    }

    void Pump()
    {
        std::vector<Message> batch;
        {
            std::lock_guard<std::mutex> lock(mutex);
            batch.swap(messages);
        }
        for (auto& message : batch) {
            auto& data = message.data;
            const std::string type = data.at("type");
            const auto socket = message.socket.lock();
            if (type == "join") {
                Check(data.at("room") == "test" && data.at("hostProtocol") == 1, "Wrong join request");
                const std::string id = clients.empty() ? "host" : "guest";
                clients[id] = socket;
                Send(id, {{"type", "welcome"}, {"room", "test"}, {"playerId", id}, {"phase", "waiting"}});
                continue;
            }
            const std::string id = clients.at("host").lock() == socket ? "host" : "guest";
            if (type == "ping") {
                // A background notification can close the socket before this heartbeat is drained.
                if (socket) {
                    const Json pong{{"type", "pong"}, {"clientTimeMs", data.at("clientTimeMs")}, {"serverTimeMs", 1000}};
                    socket->sendText(pong.dump());
                }
            } else if (type == "ready_vote") {
                Check(data.at("ready") == true, "Unexpected vote");
                Send(id, {{"type", "ready_update"}, {"phase", "voting"}, {"readyPlayerIds", Json::array({id})}});
            } else if (type == "vote_mode") {
                Check(data.at("modeId") == mode, "Wrong vote");
                voted.insert(id);
            } else if (type == "host_endpoint") {
                Check(id == "host" && data.at("available") == true, "Listener unavailable");
                endpoint = data.at("address").get<std::string>();
            } else if (type == "direct_ready") {
                direct.insert(id);
            } else if (type == "world_ready") {
                Check(data.at("mapVersion") == "stage9" && data.at("rulesVersion") == mode + "-1" &&
                    data.at("assetsReady") && data.at("routesReady"), "Missing readiness metadata");
                loaded.insert(id);
            } else if (type == "world_snapshot" || type == "game_event" || type == "snapshot_chunk") {
                Check(id == "host" && !data.contains("routeVersion"), "Duplicate relay fan-out");
                if (type == "world_snapshot") {
                    ++snapshots;
                    // Emulate a browser that only receives the common relay stream.
                    if (web && web->ReceiveSnapshot(ReadSnapshot(data))) {
                        web->SampleInput({-1, 0}, snapshots == 1);
                        if (const auto frame = web->BuildInput()) {
                            auto input = Encode(*frame);
                            input.update({{"senderId", "web"}, {"hostGeneration", 1}, {"routeVersion", 1}});
                            Send("host", input);
                        }
                    }
                }
                if (relayed && !(mode == "color_paint" && data.contains("result"))) {
                    data["routeVersion"] = 2;
                    Send("guest", data);
                }
            } else if (type == "player_input") {
                Check(id == "guest" && data.at("routeVersion") == 2, "Unexpected relay input");
                if (hostDropped) {
                    continue;
                }
                data["senderId"] = "guest";
                Send("host", data);
                ++inputs;
            } else if (type == "route_request") {
                const int expected = data.at("matchId") == "next" ? 0 : 1;
                Check(data.at("playerId") == "guest" && data.at("routeVersion") == expected, "Wrong affected player");
                ++requests;
            } else if (type == "match_result") {
                Check(id == "host", "Guest submitted result");
                result = ReadResult(data);
                ++results;
                if (mode == "color_paint") {
                    // The final snapshot was intentionally dropped. A stale generation
                    // is followed by two copies of the server's confirmed standings.
                    auto stale = data;
                    stale["hostGeneration"] = 99;
                    Send("guest", stale);
                    Send("guest", data);
                    Send("guest", data);
                }
            } else if (type == "app_background") {
                background = true;
            }
        }
    }

    std::string Address() { return "127.0.0.1:" + std::to_string(server.getPort()); }
    void DropHost()
    {
        hostDropped = true;
        if (auto socket = clients.at("host").lock()) {
            socket->close();
        }
    }
    std::set<std::string> voted, direct, loaded;
    std::string endpoint;
    int requests = 0, snapshots = 0, inputs = 0, results = 0;
    bool relayed = false, background = false;
    std::optional<MatchResult> result;
    std::optional<GuestSession> web;

    const PlayerState& WebPlayer() const
    {
        const auto& players = web->GetSnapshot()->players;
        const auto it = std::find_if(players.begin(), players.end(), [](const auto& p) { return p.id == "web"; });
        Check(it != players.end(), "Web player removed");
        return *it;
    }

private:
    const std::string mode;
    bool hostDropped = false;
    std::mutex mutex;
    std::vector<Message> messages;
    std::map<std::string, std::weak_ptr<ix::WebSocket>> clients;
    ix::HttpServer server{0, "127.0.0.1"};
};

void Round(const ContentSource& content, const Json& scene, Json config, const std::string& certificate,
    const std::string& key)
{
    const auto mode = config.at("mode").get<std::string>();
    MockRoom room(certificate, key, mode);
    ClientSessionController host(scene), guest(scene);
    OnlineGame a(host, content), b(guest, content);
    auto now = Clock::now();
    StageTwo::Input input;
    bool graphics = false, unfocused = false;
    const auto step = [&] {
        room.Pump();
        if (unfocused) {
            a.UpdateUnfocused(now, true);
        } else {
            a.Update(now, {}, true, {});
        }
        b.Update(now, input, graphics, {});
        input.jump = false;
        std::this_thread::sleep_for(2ms);
    };
    const auto until = [&](auto condition, const char* description) {
        const auto deadline = Clock::now() + 3s;
        while (!condition() && Clock::now() < deadline) {
            step();
        }
        Check(condition(), std::string(description) + " / " + a.panel.title + " " + a.panel.notice +
            " / " + b.panel.title + " " + b.panel.notice);
    };
    for (auto* app : {&a, &b}) {
        for (const auto* action : {"open", "clear"}) {
            app->panel.action = action;
            step();
        }
        for (const char digit : room.Address()) {
            app->panel.action = digit;
            step();
        }
        app->panel.action = "list";
        until([&] { return app->panel.detail == "test"; }, "No room list");
        app->panel.action = "create";
        until([&] { return app->panel.detail == "created"; }, "Room creation failed");
        app->panel.action = "next";
        step();
        app->panel.action = "join";
        until([&] { return app->panel.title == "test  /  waiting"; }, "Room join failed");
        app->panel.action = "ready";
        until([&] { return app->panel.title == "test  /  voting"; }, "No voting phase");
        Check(app->panel.buttons.size() == 6, "Unsupported mode offered");
        app->panel.action = mode;
        step();
    }
    until([&] { return room.voted.size() == 2; }, "Votes missing");
    config["limitSeconds"] = 1.0;
    room.web.emplace(config.at("matchId").get<std::string>(), "web");
    const Json common{{"matchId", config.at("matchId")}, {"hostGeneration", 1}};
    auto assignment = common;
    assignment.update({{"type", "host_assigned"}, {"roomId", "test"}, {"hostId", "host"}, {"config", config},
        {"players", Json::parse(R"([{"id":"host","name":"H"},{"id":"guest","name":"G"},{"id":"web","name":"W"}])")}});
    room.Both(assignment);
    until([&] { return !room.endpoint.empty(); }, "Endpoint not registered");
    auto route = common;
    route.update({{"type", "route_commit"}, {"routeVersion", 1}, {"route", "Relay"}, {"playerId", "web"}});
    room.Send("host", route);
    auto ticket = common;
    ticket.update({{"type", "direct_ticket"}, {"ticket", "test-only"}, {"playerId", "guest"},
        {"serverTimeMs", 1000}, {"expiresAtMs", 5000}});
    room.Send("host", ticket);
    ticket.update({{"type", "direct_offer"}, {"address", room.endpoint}});
    room.Send("guest", ticket);
    until([&] { return room.direct.size() == 2; }, "Two direct reports missing");
    Check(room.loaded.empty(), "Ready before commit");
    route.update({{"playerId", "guest"}, {"route", "Direct"}});
    room.Both(route);
    until([&] { return room.loaded.count("host"); }, "Host not ready");
    Check(!room.loaded.count("guest"), "Ready before GPU assets");
    // Preparing the graphics can block a phone for longer than the server timeout.
    now += 7s;
    step();
    Check(a.panel.loading && b.panel.loading, "Own loading time taken for a lost server / " + b.panel.notice);
    graphics = true;
    until([&] { return room.loaded.size() == 2; }, "Guest not ready");

    auto start = common;
    start.update({{"type", "match_start"}, {"serverTimeMs", 2000}, {"startAtMs", 2100}});
    room.Both(start);
    for (int i = 0; i < 20; ++i) {
        step();
    }
    Check(!host.Snapshot(), "Early simulation");
    now += 100ms;
    until([&] { return b.panel.playing && room.snapshots; }, "No direct state");
    input.axes = {1, 0};
    input.jump = true;
    for (int i = 0; i < 12; ++i) {
        now += 20ms;
        step();
    }
    until([&] { return guest.GetWorldView().player.lastJumpId == 1 && room.snapshots >= 5; }, "Direct input missing");
    const auto before = guest.GetWorldView().player.lastSequence;
    const auto webBefore = room.WebPlayer().lastSequence;
    Check(webBefore && room.WebPlayer().lastJumpId == 1, "Relay-only input missing");
    Check(room.snapshots == 5 && !room.inputs && before > 0, "Send rate or path incorrect");

    // The guest closes its direct socket. Host must independently request recovery.
    route.update({{"routeVersion", 2}, {"route", "Relay"}});
    room.Send("guest", route);
    until([&] { return room.requests == 1; }, "Disconnect not observed");
    room.relayed = true;
    room.Send("host", route);
    room.Both(route);
    auto oldInput = Encode(PlayerInput{config.at("matchId").get<std::string>(), 5000, 10, {1, 0}, true});
    oldInput.update({{"senderId", "guest"}, {"hostGeneration", 1}, {"routeVersion", 1}});
    room.Send("host", oldInput);
    oldInput.update({{"hostGeneration", 99}, {"routeVersion", 2}});
    room.Send("host", oldInput);
    // A bad relayed frame must not terminate the shared room connection.
    oldInput.update({{"hostGeneration", 1}, {"sequence", "invalid"}});
    room.Send("host", oldInput);
    auto malformed = common;
    malformed.update({{"type", "world_snapshot"}, {"routeVersion", 2}, {"tick", "invalid"}});
    room.Send("guest", malformed);
    input.axes = {0, 1};
    unfocused = true;
    for (int i = 0; i < 37; ++i) {
        now += 20ms;
        step();
    }
    // The lobby channel may beat the final game state to the guest.
    room.Send("guest", {{"type", "phase_update"}, {"phase", "waiting"}, {"room", "test"}});
    now += 20ms;
    step();
    until([&] { return room.result && b.panel.title == "RESULTS"; }, "Missing final result");
    unfocused = false;
    if (mode == "color_paint") {
        const auto& standings = room.result->standings;
        const auto it = std::find_if(standings.begin(), standings.end(), [](const auto& entry) {
            return entry.playerId == "guest";
        });
        Check(it != standings.end() && !guest.Snapshot()->result && b.panel.detail ==
            "RANK " + std::to_string(it->rank) + "  SCORE " + std::to_string(it->score), "Result fallback missing");
    } else {
        Check(guest.Snapshot()->result && Encode(*room.result) == Encode(*guest.Snapshot()->result),
            "Snapshot and server result differ");
    }
    Check(room.inputs && room.requests == 1 && room.results == 1 && room.snapshots >= 20 && room.snapshots <= 22 &&
        guest.GetWorldView().player.lastSequence > before && guest.GetWorldView().player.lastJumpId == 1 &&
        guest.GetWorldView().others.size() == 2 && guest.GetWorldView().player.lastSequence < 5000,
        "Relay changed identity, sequence, jump, snapshot count or result");
    Check(room.web->IsEnded() && Encode(*room.web->GetResult()) == Encode(*room.result) &&
        room.WebPlayer().lastSequence > webBefore && room.WebPlayer().lastJumpId == 1,
        "Guest recovery affected the relay-only web participant");
    room.web.reset();
    const auto stats = a.Stats();
    Check(stats.directSent && stats.serverSent && stats.received && !stats.discarded, "Missing network measurements");
    std::cout << mode << " ticks=" << room.result->tick << " states=" << room.snapshots
        << " directBytes=" << stats.directSent << " serverBytes=" << stats.serverSent
        << " receivedBytes=" << stats.received << " peakQueued=" << stats.peakQueued
        << " maxWaitUs=" << stats.longestWait.count() << '\n';
    a.panel.action = b.panel.action = "room";
    step();
    Check(!host.Snapshot() && !guest.Snapshot(), "Match not released");
    room.Both(assignment);
    for (int i = 0; i < 10; ++i) {
        step();
    }
    Check(!a.panel.loading && !b.panel.loading, "Replayed assignment");

    // A second round starts on relay. A delayed revocation from the first must be ignored.
    room.loaded.clear();
    room.endpoint.clear();
    assignment["config"]["matchId"] = assignment["matchId"] = "next";
    assignment["hostGeneration"] = 2;
    room.Both(assignment);
    until([&] { return !room.endpoint.empty(); }, "Next match failed");
    ticket.update({{"matchId", "next"}, {"hostGeneration", 2}, {"address", "0.0.0.0:5000"}});
    room.Send("guest", ticket);
    until([&] { return room.requests == 2; }, "Initial route refusal ignored");
    route.update({{"matchId", "next"}, {"hostGeneration", 2}});
    room.Both(route);
    route["playerId"] = "web";
    room.Send("host", route);
    until([&] { return room.loaded.size() == 2; }, "Next relay not ready");
    start.update({{"matchId", "next"}, {"hostGeneration", 2}, {"startAtMs", 2000}});
    room.Both(start);
    until([&] { return a.panel.playing && b.panel.playing; }, "Next relay failed");
    if (mode == "survival") {
        room.DropHost();
        until([&] { return !host.Snapshot(); }, "Host continued after server loss");
        Check(a.panel.notice == "CONNECTION LOST" && room.results == 1, "Unauthorized result after disconnect");
        return;
    }
    if (mode == "eat_battle") {
        b.Background();
        until([&] { return room.background; }, "Missing in-game background notice");
        Check(!guest.Snapshot() && !b.panel.playing, "Background guest retained a world");
        auto leave = route;
        leave["type"] = "player_left";
        room.Send("host", leave);
        leave["playerId"] = "guest";
        room.Send("host", leave);
        room.Send("host", leave);
        until([&] { return host.GetWorldView().others.empty(); }, "Concurrent departures leaked players");
        return;
    }
    if (mode == "color_paint") {
        room.Send("guest", {{"type", "phase_update"}, {"room", "test"}, {"phase", "waiting"}});
        until([&] { return b.panel.title == "WAITING FOR RESULT"; }, "No result wait");
        now += 3100ms;
        b.Update(now, {}, true, {});
        Check(!guest.Snapshot() && b.panel.notice == "RESULT UNAVAILABLE", "Waiting for a lost result indefinitely");
        room.Send("guest", {{"type", "pong"}, {"clientTimeMs", 0}});
        now += 6100ms;
        b.Update(now, {}, true, {});
        Check(b.panel.notice == "SERVER TIMEOUT", "A stale pong extended server authority");
        return;
    }
    auto expired = Encode(PlayerInput{"next", 5000, 10, {1, 0}, true});
    expired.update({{"senderId", "guest"}, {"hostGeneration", 2}, {"routeVersion", 2}});
    const auto expected = a.Stats().received + expired.dump().size();
    room.Send("host", expired);
    const auto deadline = Clock::now() + 3s;
    while (a.Stats().received < expected && Clock::now() < deadline) {
        std::this_thread::sleep_for(2ms);
    }
    Check(a.Stats().received >= expected, "Expired input did not arrive");
    // Simulate a stalled consumer while the network worker remains active.
    std::this_thread::sleep_for(320ms);
    auto revoke = common;
    revoke["type"] = "host_revoked";
    room.Both(revoke);
    room.Both({{"type", "phase_update"}, {"room", "test"}, {"phase", "waiting"},
        {"matchId", common.at("matchId")}, {"hostGeneration", 1}});
    now += 100ms;
    until([&] { return guest.Snapshot() && guest.Snapshot()->tick >= 5; }, "Stale revocation stopped host");
    Check(guest.GetWorldView().player.lastSequence < 5000 && a.Stats().longestWait >= 300ms,
        "Queued movement or jump replayed after expiry");
    revoke.update({{"matchId", "next"}, {"hostGeneration", 2}});
    room.Both(revoke);
    until([&] { return !host.Snapshot() && !guest.Snapshot(); }, "Revocation ignored");
    now += 1200ms;
    step();
    Check(room.results == 1 && a.panel.notice == "HOST AUTHORITY LOST", "Revoked host published a result");
    b.Background();
    until([&] { return room.background; }, "Missing background notice");
    Check(b.panel.notice == "SESSION INTERRUPTED", "Guest automatically resumed");
    room.DropHost();
    until([&] { return a.panel.notice == "CONNECTION LOST"; }, "Server loss not reported");
    Check(room.results == 1 && !host.Snapshot(), "Server loss produced a second result");
}

}

int main(int argc, char** argv)
{
    try {
        Check((argc == 3 || argc == 5) && ix::initNetSystem(), "Expected content and fixtures");
        const ContentSource content{std::filesystem::u8path(argv[1])};
        const auto play = content.ReadJson("play.json");
        CheckUi(content, play);
        const auto config = StageAsset::ReadJson(std::filesystem::u8path(argv[2]) / "protocol.json").at("config");
        for (const std::string mode : {"classic", "survival", "color_paint", "eat_battle"}) {
            auto settings = config;
            settings.update({{"mode", mode}, {"rulesVersion", mode + "-1"}, {"matchId", mode + "-test"}});
            Round(content, play, settings, argc == 5 ? argv[3] : "", argc == 5 ? argv[4] : "");
        }
        ix::uninitNetSystem();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
