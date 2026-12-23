#include "OnlineGame.h"
#include "RoomServer.h"

#include <ixwebsocket/IXHttpClient.h>
#include <ixwebsocket/IXNetSystem.h>
#include <ixwebsocket/IXWebSocket.h>

#include <algorithm>
#include <iostream>
#include <mutex>
#include <set>

namespace {
using namespace JellyServer;
using namespace std::chrono_literals;
using StageAsset::ContentSource;
using StageAsset::Json;
using Clock = std::chrono::steady_clock;

void Check(bool condition, const std::string& message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template <typename Condition>
void Wait(const Condition& condition, const std::string& description, std::chrono::milliseconds limit = 5s)
{
    const auto deadline = Clock::now() + limit;
    while (!condition()) {
        Check(Clock::now() < deadline, "Timed out: " + description);
        std::this_thread::sleep_for(2ms);
    }
}

ServerSettings Settings()
{
    ServerSettings settings;
    settings.host = "127.0.0.1";
    settings.port = 0;
    settings.room.id = "server-1";
    settings.room.modes = {"classic"};
    settings.room.readyDelay = 50ms;
    settings.room.votingTime = 3s;
    settings.room.votingFastFinish = 50ms;
    settings.room.countdownTime = 300ms;
    settings.room.resultTime = 300ms;
    settings.matchSeconds = 2;
    return settings;
}

// The app's own online code, without a window.
struct App {
    App(const ContentSource& content, const Json& play) : sessions(play), game(sessions, content) {}

    void Step(StageTwo::Input input = {})
    {
        game.Update(Clock::now(), input, true, {});
    }

    void Press(const std::string& action)
    {
        const auto& buttons = game.panel.buttons;
        Check(std::any_of(buttons.begin(), buttons.end(), [&](const auto& button) { return button.action == action; }),
            "Button " + action + " missing on " + game.panel.title + " " + game.panel.notice);
        game.panel.action = action;
        Step();
    }

    void EnterRoom(int port)
    {
        game.panel.action = "open";
        Step();
        Press("clear");
        const auto address = "127.0.0.1:" + std::to_string(port);
        for (const char digit : address) {
            Press(std::string(1, digit));
        }
        Press("list");
        Until([&] { return game.panel.detail == "server-1"; }, "room list");
        Press("join");
        Until([&] { return game.panel.title == "server-1  /  waiting"; }, "join");
    }

    template <typename Condition>
    void Until(const Condition& condition, const std::string& description)
    {
        Wait([&] {
            Step();
            return condition();
        }, description + " / " + game.panel.title);
    }

    StageFive::ClientSessionController sessions;
    StageFive::OnlineGame game;
};

// Two apps finish a match in one room and play again without leaving it.
void TwoApps(const ContentSource& content, const Json& play)
{
    RoomServer server(content, Settings());
    App a(content, play), b(content, play);
    StageTwo::Input left, right;
    left.axes = {-1, 0};
    right.axes = {1, 0};
    const auto step = [&] {
        a.Step(left);
        b.Step(right);
        left.jump = right.jump = false;
    };
    const auto until = [&](const auto& condition, const std::string& description) {
        Wait([&] {
            step();
            return condition();
        }, description + " / " + a.game.panel.title + " " + a.game.panel.notice + " / " + b.game.panel.title +
            " " + b.game.panel.notice);
    };
    const auto both = [&](const auto& condition) {
        return condition(a) && condition(b);
    };
    a.EnterRoom(server.Port());
    b.EnterRoom(server.Port());
    std::string firstMatch;
    for (int round = 0; round < 2; ++round) {
        a.Press("ready");
        b.Press("ready");
        until([&] { return both([](App& app) { return app.game.panel.title == "server-1  /  voting"; }); }, "voting");
        a.Press("classic");
        b.Press("classic");
        until([&] { return both([](App& app) { return app.game.panel.playing; }); }, "match start");
        Check(both([](App& app) { return app.game.panel.title.rfind("HOST", 0) != 0; }) &&
            !a.game.Stats().directSent && !b.game.Stats().directSent, "An app judged the match");
        const auto matchId = a.sessions.Snapshot()->matchId;
        Check(matchId == b.sessions.Snapshot()->matchId && matchId != firstMatch, "Wrong match");
        firstMatch = matchId;
        const auto start = a.sessions.GetWorldView().player.position;
        left.jump = true;
        std::set<JellyCore::Counter> ticks;
        auto last = Clock::now();
        auto gap = 0ms;
        until([&] {
            if (!both([](App& app) { return app.game.panel.playing; })) {
                return true;
            }
            if (ticks.insert(a.sessions.Snapshot()->tick).second) {
                const auto now = Clock::now();
                gap = std::max(gap, std::chrono::duration_cast<std::chrono::milliseconds>(now - last));
                last = now;
            }
            const auto& view = a.sessions.GetWorldView();
            const auto& other = b.sessions.GetWorldView();
            return view.elapsedMs > 1000 && view.player.lastJumpId == 1 && other.player.lastSequence > 10 &&
                glm::distance(view.player.position, start) > 0.5f && view.others.size() == 1;
        }, "both apps moving in one world");
        Check(both([](App& app) { return app.game.panel.playing; }), "Match ended before anyone moved");
        // What one app shows for the other player is where the other app shows itself.
        until([&] {
            const auto* mine = a.sessions.Snapshot();
            const auto* theirs = b.sessions.Snapshot();
            return mine->tick == theirs->tick && Encode(*mine) == Encode(*theirs);
        }, "the same world on both apps");
        until([&] { return both([](App& app) { return app.game.panel.title == "RESULTS"; }); }, "results");
        Check(Encode(*a.sessions.Snapshot()->result) == Encode(*b.sessions.Snapshot()->result) &&
            a.sessions.Snapshot()->result->standings.size() == 2, "Different results");
        std::cout << matchId << ": " << a.game.panel.detail << " / " << b.game.panel.detail << ", longest state gap "
                  << gap.count() << " ms\n";
        a.Press("room");
        b.Press("room");
        until([&] { return both([](App& app) { return app.game.panel.title == "server-1  /  waiting"; }); }, "lobby");
    }
}

// A client that speaks the protocol directly.
class Raw {
public:
    explicit Raw(int port, const std::string& path = "/ws/jelly")
    {
        socket.setUrl("ws://127.0.0.1:" + std::to_string(port) + path);
        socket.disableAutomaticReconnection();
        socket.setOnMessageCallback([this](const ix::WebSocketMessagePtr& message) {
            std::lock_guard<std::mutex> lock(mutex);
            if (message->type == ix::WebSocketMessageType::Open) {
                open = true;
            } else if (message->type == ix::WebSocketMessageType::Message) {
                messages.push_back(Json::parse(message->str));
            } else if (message->type == ix::WebSocketMessageType::Close ||
                message->type == ix::WebSocketMessageType::Error) {
                closed = true;
            }
        });
        socket.start();
        Wait([&] { return Get(open) || Get(closed); }, "connection");
    }
    ~Raw() { socket.stop(); }

    void Send(const Json& message) { socket.sendText(message.dump()); }
    void Text(const std::string& text) { socket.sendText(text); }

    void Join(const std::string& name = "RAW", const std::string& room = "server-1")
    {
        Send({{"type", "join"}, {"room", room}, {"nickname", name}, {"hostProtocol", 1}, {"mapVersion", "stage9"}});
    }

    std::string Welcome()
    {
        Join();
        return Next("welcome").at("playerId");
    }

    // Takes messages up to and including the first one of this type.
    Json Next(const std::string& type)
    {
        Json result;
        Wait([&] {
            std::lock_guard<std::mutex> lock(mutex);
            while (!messages.empty()) {
                result = std::move(messages.front());
                messages.erase(messages.begin());
                if (result.at("type") == type) {
                    return true;
                }
            }
            return false;
        }, type);
        return result;
    }

    void Phase(const std::string& phase)
    {
        while (Next("phase_update").at("phase") != phase) {
        }
    }

    bool Closed() { return Get(closed); }
    ix::WebSocket socket;

private:
    bool Get(const bool& value)
    {
        std::lock_guard<std::mutex> lock(mutex);
        return value;
    }

    std::mutex mutex;
    std::vector<Json> messages;
    bool open = false, closed = false;
};

Json Assign(Raw& a, Raw& b)
{
    for (auto* client : {&a, &b}) {
        client->Send({{"type", "ready_vote"}, {"ready", true}});
    }
    for (auto* client : {&a, &b}) {
        client->Phase("voting");
        client->Send({{"type", "vote_mode"}, {"modeId", "classic"}});
    }
    a.Next("host_assigned");
    return b.Next("host_assigned");
}

Json ForMatch(const Json& assignment, const std::string& type)
{
    return {{"type", type}, {"matchId", assignment.at("matchId")}, {"hostGeneration", assignment.at("hostGeneration")}};
}

void Refusals(const ContentSource& content)
{
    auto settings = Settings();
    settings.joinLimit = 500ms;
    settings.idleLimit = 1500ms;
    RoomServer server(content, settings);
    const auto port = server.Port();
    ix::HttpClient http;
    const auto address = "http://127.0.0.1:" + std::to_string(port);
    const auto get = [&](const std::string& path) {
        return http.get(address + path, http.createRequest());
    };
    Check(Json::parse(get("/api/modes")->body) == Json::parse(R"({"modes":[{"id":"classic"}]})"), "Wrong modes");
    auto rooms = Json::parse(get("/api/rooms")->body).at("rooms");
    Check(rooms.size() == 1 && rooms[0].at("id") == "server-1" && rooms[0].at("joinable") == true, "Wrong rooms");
    Check(get("/")->statusCode == 404 && get("/..%2fplay.json")->statusCode == 404, "Unknown path served");

    bool refused = false;
    auto same = settings;
    same.port = port;
    try {
        RoomServer second(content, same);
    } catch (const std::runtime_error&) {
        refused = true;
    }
    Check(refused, "Two servers share a port");

    Raw wrongPath(port, "/other");
    Wait([&] { return wrongPath.Closed(); }, "wrong path closed");
    Raw silent(port);
    Raw unknownRoom(port);
    unknownRoom.Join("RAW", "missing");
    Check(unknownRoom.Next("error").at("code") == "room_not_found", "Joined a missing room");
    Wait([&] { return unknownRoom.Closed() && silent.Closed(); }, "refused clients closed");

    // Broken messages change nothing.
    Raw a(port);
    a.Text("{");
    a.Text("[]");
    a.Send({{"type", "ready_vote"}, {"ready", true}});
    const auto first = a.Welcome();
    for (const auto& text : {R"({"type":"ready_vote","ready":"yes"})", R"({"type":"vote_mode"})", R"({"type":7})",
             R"({"type":"player_input"})", R"({"type":"unknown"})", R"({"type":"chat","content":[]})"}) {
        a.Text(text);
    }
    a.Send({{"type", "ping"}, {"clientTimeMs", 7}});
    Check(a.Next("pong").at("clientTimeMs") == 7, "Wrong pong");
    a.Send({{"type", "chat"}, {"content", u8"\uc548\ub155"}});
    const auto chat = a.Next("chat");
    Check(chat.at("sender") == "RAW" && chat.at("content") == u8"\uc548\ub155" && chat.at("playerId") == first, "Wrong chat");

    // Four players fit. One that stops sending is removed.
    std::vector<std::unique_ptr<Raw>> others;
    for (int i = 0; i < 3; ++i) {
        others.push_back(std::make_unique<Raw>(port));
        Check(others.back()->Welcome() != first, "Repeated player ID");
    }
    Raw fifth(port);
    fifth.Join();
    Check(fifth.Next("error").at("code") == "room_full", "Fifth player joined");
    Wait([&] {
        a.Send({{"type", "ping"}, {"clientTimeMs", 1}});
        std::this_thread::sleep_for(20ms);
        rooms = Json::parse(get("/api/rooms")->body).at("rooms");
        return rooms[0].at("gamePlayers") == 1;
    }, "silent players removed");
    Check(!a.Closed(), "Active player removed");
}

// The majority can start the next match while someone still reads the last results.
void NextMatchFromResults(const ContentSource& content, const Json& play)
{
    auto settings = Settings();
    settings.matchSeconds = 0.5;
    RoomServer server(content, settings);
    App app(content, play);
    app.EnterRoom(server.Port());
    Raw a(server.Port()), b(server.Port());
    a.Welcome();
    b.Welcome();
    for (int round = 0; round < 2; ++round) {
        const auto assignment = Assign(a, b);
        a.Send(ForMatch(assignment, "world_ready"));
        b.Send(ForMatch(assignment, "world_ready"));
        app.Until([&] { return app.game.panel.playing; }, "match " + std::to_string(round));
        Check(app.sessions.Snapshot()->matchId == assignment.at("matchId"), "App plays another match");
        app.Until([&] { return app.game.panel.title == "RESULTS"; }, "results");
        a.Phase("waiting");
        b.Phase("waiting");
    }
}

void Interruptions(const ContentSource& content)
{
    auto settings = Settings();
    settings.matchSeconds = 60;
    auto server = std::make_unique<RoomServer>(content, settings);
    const auto port = server->Port();
    Raw a(port), b(port);
    a.Welcome();
    b.Welcome();

    // One client cannot load the world. The room starts over.
    auto assignment = Assign(a, b);
    Check(assignment.at("hostId") == "server" && assignment.at("players").size() == 2, "Wrong assignment");
    a.Send(ForMatch(assignment, "world_failed"));
    Check(b.Next("match_aborted").at("reason") == "world_failed", "Match not aborted");
    b.Phase("waiting");
    a.Phase("waiting");

    const auto stale = assignment;
    assignment = Assign(a, b);
    Check(assignment.at("matchId") != stale.at("matchId"), "Repeated match ID");
    a.Send(ForMatch(stale, "world_ready"));
    a.Send(ForMatch(assignment, "world_ready"));
    b.Send(ForMatch(assignment, "world_ready"));
    const auto start = b.Next("match_start");
    const auto remaining = start.at("startAtMs").get<std::int64_t>() - start.at("serverTimeMs").get<std::int64_t>();
    Check(remaining > 200 && remaining <= 300, "Wrong start time");
    Check(b.Next("world_snapshot").at("tick") == 0, "First state missing");
    Raw late(port);
    late.Join();
    Check(late.Next("error").at("code") == "match_in_progress", "Joined a running match");

    // Nobody can act for someone else, and a result can only come from the server.
    auto forged = ForMatch(assignment, "match_result");
    forged.update({{"tick", 1}, {"standings", Json::array()}, {"reason", "forged"}});
    a.Send(forged);
    auto input = JellyCore::Encode(JellyCore::PlayerInput{assignment.at("matchId"), 1, 0, {1, 0}, false});
    input.update({{"hostGeneration", assignment.at("hostGeneration")}, {"routeVersion", 1},
        {"senderId", assignment.at("players")[1].at("id")}});
    a.Send(input);
    const auto sequence = [](const Json& state, const Json& id) {
        for (const auto& player : state.at("players")) {
            if (player.at("id") == id) {
                return player.at("lastSequence").get<int>();
            }
        }
        return -1;
    };
    Json state;
    Wait([&] {
        state = b.Next("world_snapshot");
        return sequence(state, assignment.at("players")[0].at("id")) == 1;
    }, "input applied to its sender");
    Check(sequence(state, assignment.at("players")[1].at("id")) == 0 && !state.contains("result"), "Forged message used");

    // One leaves, the other plays on. Then the server stops while the match runs.
    a.socket.stop();
    Check(b.Next("player_left").at("playerId") == assignment.at("players")[0].at("id"), "Departure not reported");
    Wait([&] { return b.Next("world_snapshot").at("players").size() == 1; }, "player removed from the world");
    const auto begin = Clock::now();
    server.reset();
    const auto time = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begin);
    Check(b.Next("match_aborted").at("reason") == "server_stopping", "Shutdown not announced");
    Wait([&] { return b.Closed(); }, "connection closed");
    std::cout << "server stopped in " << time.count() << " ms\n";
    Check(time < 2s, "Slow shutdown");

    // The same port can be opened again at once.
    settings.port = port;
    server = std::make_unique<RoomServer>(content, settings);
    Raw again(port);
    again.Welcome();
}
}

int main(int argc, char** argv)
{
    try {
        Check(argc == 2 && ix::initNetSystem(), "Expected content");
        const ContentSource content(std::filesystem::u8path(argv[1]));
        TwoApps(content, content.ReadJson("play.json"));
        Refusals(content);
        NextMatchFromResults(content, content.ReadJson("play.json"));
        Interruptions(content);
        std::cout << "LAN addresses:";
        for (const auto& address : StageFive::LanAddresses()) {
            std::cout << ' ' << address;
        }
        std::cout << '\n';
        ix::uninitNetSystem();
        std::cout << "Room server passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
