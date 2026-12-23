#include "OnlineGame.h"
#include "RoomServer.h"

#include <ixwebsocket/IXHttpClient.h>
#include <ixwebsocket/IXNetSystem.h>
#include <ixwebsocket/IXWebSocket.h>

#include <algorithm>
#include <atomic>
#include <fstream>
#include <future>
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
    App(const ContentSource& content, const Json& play, StageFive::StartServer startServer = {})
        : sessions(play), game(sessions, content, std::move(startServer)) {}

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

    void OpenList(int port)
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
    }

    void Join(const std::string& room)
    {
        for (int i = 0; i < 20 && game.panel.detail != room; ++i) {
            Press("next");
        }
        Check(game.panel.detail == room, room + " is not listed");
        Press("join");
        Until([&] { return game.panel.title == room + "  /  waiting"; }, "join");
    }

    void EnterRoom(int port)
    {
        OpenList(port);
        Join("server-1");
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

// One app opens a room by itself and plays in it as an ordinary client.
void HostingApp(const ContentSource& content, const Json& play)
{
    auto settings = Settings();
    settings.maxRooms = 1;
    const auto start = [&] {
        const auto server = std::make_shared<RoomServer>(content, settings);
        settings.port = server->Port();
        return StageFive::HostedServer{server, server->Port()};
    };
    App host(content, play, start), other(content, play, start), guest(content, play);
    const auto open = [](App& app) {
        app.game.panel.action = "open";
        app.Step();
    };
    const auto title = [](App& app, const std::string& text) { return app.game.panel.title == text; };
    const auto until = [&](const auto& condition, const std::string& description) {
        Wait([&] {
            host.Step();
            guest.Step();
            return condition();
        }, description + " / " + host.game.panel.title + " " + host.game.panel.notice + " / " +
            guest.game.panel.title + " " + guest.game.panel.notice);
    };
    const auto begin = [&] {
        guest.EnterRoom(settings.port);
        host.Press("ready");
        guest.Press("ready");
        until([&] { return title(host, "server-1  /  voting") && title(guest, "server-1  /  voting"); }, "voting");
        host.Press("classic");
        guest.Press("classic");
        until([&] { return host.game.panel.playing && guest.game.panel.playing; }, "match start");
    };
    open(guest);
    Check(std::none_of(guest.game.panel.buttons.begin(), guest.game.panel.buttons.end(),
        [](const auto& button) { return button.action == "host"; }), "Hosting offered without a server");
    guest.Press("back");

    open(host);
    host.Press("host");
    host.Until([&] { return title(host, "server-1  /  waiting"); }, "own room");
    const auto addresses = StageFive::LanAddresses();
    Check(addresses.empty() || host.game.panel.detail.find(addresses.front() + ":" + std::to_string(settings.port)) == 0,
        "Address for others missing: " + host.game.panel.detail);

    // The port is taken now. That must not disturb the app or the open room.
    open(other);
    other.Press("host");
    Check(title(other, "LAN SERVER") && other.game.panel.notice.find("not available") != std::string::npos,
        "Second server on one port: " + other.game.panel.notice);

    begin();
    Check(!host.game.Stats().directSent && !guest.game.Stats().directSent, "An app judged the match");
    until([&] { return title(host, "RESULTS") && title(guest, "RESULTS"); }, "results");
    Check(Encode(*host.sessions.Snapshot()->result) == Encode(*guest.sessions.Snapshot()->result), "Different results");
    guest.Press("back");
    guest.Press("back");
    host.Press("room");
    host.Until([&] { return title(host, "server-1  /  waiting"); }, "lobby");

    // Leaving stops the server, even during a match. The room can be opened again at once.
    settings.matchSeconds = 60;
    host.Press("back");
    host.Press("host");
    host.Until([&] { return title(host, "server-1  /  waiting"); }, "room opened again");
    begin();
    const auto left = Clock::now();
    host.Press("back");
    const auto time = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - left);
    Check(title(host, "LAN SERVER"), "Host still in the room");
    guest.Until([&] { return !guest.game.panel.playing && guest.game.panel.notice == "CONNECTION LOST"; }, "room closed");
    const auto opening = Clock::now();
    host.Press("host");
    std::cout << "hosted server stopped in " << time.count() << " ms, started in "
              << std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - opening).count() << " ms\n";
    host.Until([&] { return title(host, "server-1  /  waiting"); }, "room after a match");

    // Android stops the app in the background, so the room must end before that.
    begin();
    host.game.Background();
    Check(title(host, "LAN SERVER") && host.game.panel.notice == "SESSION INTERRUPTED", "Room kept in the background");
    guest.Until([&] { return !guest.game.panel.playing && guest.game.panel.notice == "CONNECTION LOST"; },
        "room closed in the background");
    host.Press("host");
    host.Until([&] { return title(host, "server-1  /  waiting"); }, "room after returning");
}

// A client that speaks the protocol directly.
class Raw {
public:
    explicit Raw(int port, const std::string& path = "/ws/jelly")
    {
        socket.setUrl("ws://127.0.0.1:" + std::to_string(port) + path);
        socket.disableAutomaticReconnection();
        socket.setOnMessageCallback([this](const ix::WebSocketMessagePtr& message) {
            while (frozen) {
                // The socket is read by this thread, so nothing is taken from it meanwhile.
                std::this_thread::sleep_for(5ms);
            }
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
    ~Raw()
    {
        frozen = false;
        socket.stop();
    }

    void Send(const Json& message) { socket.sendText(message.dump()); }
    void Text(const std::string& text) { socket.sendText(text); }

    void Join(const std::string& name = "RAW", const std::string& room = "server-1")
    {
        Send({{"type", "join"}, {"room", room}, {"nickname", name}, {"hostProtocol", 1}, {"mapVersion", "stage9"}});
    }

    std::string Welcome(const std::string& room = "server-1")
    {
        Join("RAW", room);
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
    std::atomic<bool> frozen{false};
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

// Sends pings for a client that has nothing else to do and returns how often states arrived.
struct Watch {
    explicit Watch(Raw& client) : client(client) {}

    void Step()
    {
        client.Send({{"type", "ping"}, {"clientTimeMs", 1}});
        client.Next("world_snapshot");
        const auto now = Clock::now();
        if (count++) {
            longest = std::max(longest, std::chrono::duration_cast<std::chrono::milliseconds>(now - last));
        }
        last = now;
    }

    Raw& client;
    TimePoint last;
    int count = 0;
    std::chrono::milliseconds longest{};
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

void Begin(Raw& a, Raw& b)
{
    const auto assignment = Assign(a, b);
    for (auto* client : {&a, &b}) {
        client->Send(ForMatch(assignment, "world_ready"));
    }
    for (auto* client : {&a, &b}) {
        client->Next("match_start");
    }
}

struct Web {
    explicit Web(int port) : address("http://127.0.0.1:" + std::to_string(port)) {}

    Json Rooms() { return Json::parse(http.get(address + "/api/rooms", http.createRequest())->body).at("rooms"); }

    // The ID of the new room, or the status code if there is none.
    std::string Create()
    {
        const auto response = http.post(address + "/api/rooms", std::string("{}"), http.createRequest());
        return response->statusCode == 200 ? Json::parse(response->body).at("room").at("id").get<std::string>() :
            std::to_string(response->statusCode);
    }

    std::size_t Players(const std::string& id)
    {
        for (const auto& room : Rooms()) {
            if (room.at("id") == id) {
                return room.at("gamePlayers");
            }
        }
        throw std::runtime_error(id + " is not listed");
    }

    ix::HttpClient http;
    const std::string address;
};

// Four rooms play the four modes at the same time, with two apps in each.
void FourModes(const ContentSource& content, const Json& play)
{
    auto settings = Settings();
    settings.room.modes = {"classic", "eat_battle", "survival", "color_paint"};
    // Eight apps take turns on this one thread, and each stops the others while it loads a map.
    settings.room.votingTime = 20s;
    settings.matchSeconds = 4;
    RoomServer server(content, settings);
    struct Pair {
        std::string room, mode, matchId, result;
        std::unique_ptr<App> apps[2];
        std::set<JellyCore::Counter> ticks;
        int stage = 0;
        bool moved = false;
    };
    std::vector<Pair> pairs(settings.room.modes.size());
    for (std::size_t i = 0; i < pairs.size(); ++i) {
        auto& pair = pairs[i];
        pair.room = "server-" + std::to_string(i + 1);
        pair.mode = settings.room.modes[i];
        for (auto& app : pair.apps) {
            app = std::make_unique<App>(content, play);
            app->OpenList(server.Port());
        }
        if (i) {
            pair.apps[0]->Press("create");
            pair.apps[0]->Until([&] { return pair.apps[0]->game.panel.detail == pair.room; }, "new room");
        }
        pair.apps[0]->Join(pair.room);
        pair.apps[1]->Press("refresh");
        pair.apps[1]->Until([&] { return pair.apps[1]->game.panel.buttons.size() > 1; }, "refreshed list");
        pair.apps[1]->Join(pair.room);
        // Everyone who already joined has to stay connected.
        for (std::size_t j = 0; j <= i; ++j) {
            pairs[j].apps[0]->Step();
            pairs[j].apps[1]->Step();
        }
    }
    for (auto& pair : pairs) {
        for (auto& app : pair.apps) {
            app->Press("ready");
        }
    }
    int together = 0;
    Wait([&] {
        int playing = 0;
        for (auto& pair : pairs) {
            const auto both = [&](const auto& condition) {
                return condition(*pair.apps[0]) && condition(*pair.apps[1]);
            };
            for (int i = 0; i < 2; ++i) {
                StageTwo::Input input;
                input.axes = {i ? 1.0f : -1.0f, 0};
                pair.apps[i]->Step(input);
                const auto& panel = pair.apps[i]->game.panel;
                Check(panel.title.rfind("LAN", 0) != 0 && panel.notice != "MATCH ABORTED",
                    pair.mode + " failed: " + panel.notice);
            }
            if (pair.stage == 0 && both([&](App& app) { return app.game.panel.title == pair.room + "  /  voting"; })) {
                pair.apps[0]->Press(pair.mode);
                pair.apps[1]->Press(pair.mode);
                pair.stage = 1;
            } else if (pair.stage == 1 && both([](App& app) { return app.game.panel.playing; })) {
                pair.matchId = pair.apps[0]->sessions.Snapshot()->matchId;
                pair.stage = 2;
            } else if (pair.stage == 2) {
                const auto* a = pair.apps[0]->sessions.Snapshot();
                const auto* b = pair.apps[1]->sessions.Snapshot();
                playing += both([](App& app) { return app.game.panel.playing; });
                if (a && b) {
                    Check(a->matchId == pair.matchId && b->matchId == pair.matchId && a->mode == pair.mode &&
                        a->players.size() == 2, "Rooms are mixed up");
                    pair.ticks.insert(a->tick);
                    pair.moved |= a->players[0].lastSequence > 10 && a->players[1].lastSequence > 10;
                }
                if (both([](App& app) { return app.game.panel.title == "RESULTS"; })) {
                    Check(Encode(*a->result) == Encode(*b->result) && a->result->standings.size() == 2,
                        "Different results");
                    pair.result = a->result->reason;
                    pair.stage = 3;
                }
            }
        }
        together = std::max(together, playing);
        return std::all_of(pairs.begin(), pairs.end(), [](const auto& pair) { return pair.stage == 3; });
    }, "four matches", 40s);
    for (const auto& pair : pairs) {
        Check(pair.moved && pair.matchId == pair.room + "-1" && pair.ticks.size() > 20, "Incomplete match " + pair.mode);
        std::cout << pair.matchId << " " << pair.mode << ": " << pair.result << ", " << pair.ticks.size() << " states\n";
    }
    Check(together == 4, "The matches did not run at the same time");
}

void Rooms(const ContentSource& content)
{
    auto settings = Settings();
    settings.maxRooms = 3;
    settings.emptyRoomLimit = 1500ms;
    settings.matchSeconds = 60;
    RoomServer server(content, settings);
    const auto port = server.Port();
    Web web(port);
    Check(web.Create() == "server-2" && web.Create() == "server-3" && web.Rooms().size() == 3, "Rooms not created");
    // At the limit a room nobody entered is offered again. Without one the request is refused.
    Check(web.Create() == "server-1" && web.Rooms().size() == 3, "Empty room not reused");
    std::vector<std::unique_ptr<Raw>> clients;
    std::set<std::string> players;
    const auto keep = [&] {
        for (auto& client : clients) {
            client->Send({{"type", "ping"}, {"clientTimeMs", 1}});
        }
    };
    for (const char* room : {"server-1", "server-2", "server-3", "server-2"}) {
        clients.push_back(std::make_unique<Raw>(port));
        players.insert(clients.back()->Welcome(room));
    }
    Check(players.size() == 4 && web.Create() == "503", "Room limit ignored");

    // Chat stays in its room.
    clients[0]->Send({{"type", "chat"}, {"content", "one"}});
    clients[1]->Send({{"type", "chat"}, {"content", "two"}});
    Check(clients[3]->Next("chat").at("content") == "two" && clients[0]->Next("chat").at("content") == "one",
        "Chat reached another room");

    // A room with players stays. An empty one closes, except for the first.
    clients[2].reset();
    clients[0].reset();
    clients.erase(clients.begin());
    clients.erase(clients.begin() + 1);
    Wait([&] {
        keep();
        std::this_thread::sleep_for(20ms);
        return web.Rooms().size() == 2;
    }, "empty room closed");
    Check(web.Players("server-1") == 0 && web.Players("server-2") == 2, "Wrong room closed");
    Raw old(port);
    old.Join("RAW", "server-3");
    Check(old.Next("error").at("code") == "room_not_found", "Joined a closed room");
    Check(web.Create() == "server-4", "Room number used again");

    // Everyone leaves a running match. Its room closes too.
    Begin(*clients[0], *clients[1]);
    clients[0]->Next("world_snapshot");
    clients.clear();
    Wait([&] {
        std::this_thread::sleep_for(20ms);
        return web.Rooms().size() == 1;
    }, "abandoned match closed");

    // Requests that arrive together get different rooms.
    std::vector<std::future<std::string>> requests;
    for (int i = 0; i < 2; ++i) {
        requests.push_back(std::async(std::launch::async, [&] { return Web(port).Create(); }));
    }
    Check(requests[0].get() != requests[1].get(), "Two requests got one room");
}

// Whatever happens in one room or to one client, a match in another room goes on evenly.
void Isolation(const std::filesystem::path& root)
{
    std::atomic<bool> broken{false}, failing{false};
    const ContentSource content([&](const std::filesystem::path& path) {
        if (broken && path != "play.json") {
            throw std::runtime_error("Cannot read " + path.u8string());
        }
        return std::unique_ptr<std::istream>(std::make_unique<std::ifstream>(root / path, std::ios::binary));
    });
    auto settings = Settings();
    settings.matchSeconds = 60;
    settings.idleLimit = 3s;
    std::mutex logMutex;
    std::vector<std::string> lines;
    RoomServer server(content, settings, [&](const std::string& line) {
        std::lock_guard<std::mutex> lock(logMutex);
        lines.push_back(line);
        if (failing && line == "server-3: voting") {
            failing = false;
            throw std::runtime_error("test error");
        }
    });
    const auto logged = [&](const std::string& text) {
        std::lock_guard<std::mutex> lock(logMutex);
        return std::any_of(lines.begin(), lines.end(), [&](const auto& line) {
            return line.find(text) != std::string::npos;
        });
    };
    const auto port = server.Port();
    Web web(port);
    Raw a(port), b(port);
    a.Welcome();
    b.Welcome();
    Begin(a, b);
    // Watches the first room for the whole test.
    std::atomic<bool> done{false};
    auto steady = std::async(std::launch::async, [&] {
        Watch watch(a), other(b);
        while (!done) {
            watch.Step();
            other.Step();
        }
        return std::make_pair(std::max(watch.longest, other.longest), watch.count);
    });
    try {
        // The server cannot read the map of the second room. The players stay and can try again.
        Check(web.Create() == "server-2", "Second room missing");
        Raw c(port), d(port);
        c.Welcome("server-2");
        d.Welcome("server-2");
        broken = true;
        Assign(c, d);
        Check(c.Next("match_aborted").at("reason") == "server_error", "Map error not reported");
        c.Phase("waiting");
        d.Next("match_aborted");
        d.Phase("waiting");
        broken = false;
        Begin(c, d);
        c.Next("world_snapshot");

        // An unexpected error resets the third room only.
        Check(web.Create() == "server-3", "Third room missing");
        Raw e(port), f(port);
        e.Welcome("server-3");
        f.Welcome("server-3");
        failing = true;
        e.Send({{"type", "ready_vote"}, {"ready", true}});
        f.Send({{"type", "ready_vote"}, {"ready", true}});
        Wait([&] { return e.Closed() && f.Closed(); }, "broken room reset");
        Check(logged("server-3: reset after an error: test error") && web.Players("server-3") == 0,
            "Broken room not reset");
        Raw g(port);
        g.Welcome("server-3");

        // Clients that send nonsense lose their connection.
        const auto expel = [&](const std::string& reason, const auto& act) {
            Raw client(port);
            client.Welcome("server-3");
            act(client);
            Wait([&] { return client.Closed(); }, reason);
            Check(reason.empty() || logged(reason), "Not logged: " + reason);
        };
        expel("too many invalid messages", [](Raw& client) {
            for (int i = 0; i < 20; ++i) {
                client.Text(R"({"type":"ready_vote","ready":1})");
            }
        });
        expel("too many messages", [](Raw& client) {
            // The pause keeps the test independent of how fast the server empties its queue.
            for (int i = 0; i < 501; ++i) {
                client.Text(R"({"type":"unknown"})");
                if (i % 100 == 99) {
                    std::this_thread::sleep_for(20ms);
                }
            }
        });
        expel("", [](Raw& client) {
            client.Text(R"({"type":"chat","content":")" + std::string(StageFive::maxMessageBytes, 'x') + "\"}");
        });
        Raw badName(port);
        badName.Join("A\nB", "server-3");
        Check(badName.Next("error").at("code") == "invalid_nickname", "Control character accepted");

        // One player of the second room freezes. Its partner keeps playing and sees it leave.
        d.frozen = true;
        const auto begin = Clock::now();
        auto partner = Watch(c);
        while (web.Players("server-2") == 2) {
            partner.Step();
            Check(Clock::now() - begin < 8s, "Frozen client not removed");
        }
        const auto idle = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begin);
        d.frozen = false;
        std::cout << "frozen client removed after " << idle.count() << " ms, partner's longest state gap "
                  << partner.longest.count() << " ms\n";
        Check(partner.longest < 500ms, "A frozen client slowed its partner");
    } catch (...) {
        done = true;
        steady.wait();
        throw;
    }
    done = true;
    const auto [longest, states] = steady.get();
    std::cout << "first room: " << states << " states, longest gap " << longest.count() << " ms\n";
    Check(longest < 500ms, "Another room slowed the first");
}

// A client that sends but never reads fills its socket. It must not hold up the others.
void UnreadStates(const ContentSource& content)
{
    auto settings = Settings();
    settings.matchSeconds = 60;
    RoomServer server(content, settings);
    Web web(server.Port());
    Raw a(server.Port()), b(server.Port());
    a.Welcome();
    b.Welcome();
    Begin(a, b);
    b.frozen = true;
    const auto begin = Clock::now();
    Watch watch(a);
    while (web.Players("server-1") == 2) {
        watch.Step();
        // Still sending, so the server cannot tell from silence.
        b.socket.sendText(R"({"type":"ping","clientTimeMs":1})");
        Check(Clock::now() - begin < 20s, "Client that does not read was not removed");
    }
    const auto time = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begin);
    std::cout << "client that does not read removed after " << time.count() << " ms, longest gap "
              << watch.longest.count() << " ms\n";
    Check(watch.longest < 500ms, "A client that does not read slowed the other");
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
    const auto clock = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const auto serverTime = Json::parse(get("/api/time?t=1")->body).at("serverTimeMs").get<std::int64_t>();
    Check(serverTime >= clock && serverTime < clock + 5000, "Wrong time");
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

    const Json complete{{"type", "join"}, {"room", "server-1"}, {"nickname", "WEB"}, {"hostProtocol", 1},
        {"mapVersion", "stage9"}};
    const std::pair<const char*, const char*> required[]{{"room", "room_not_found"}, {"nickname", "invalid_nickname"},
        {"hostProtocol", "unsupported_client"}, {"mapVersion", "unsupported_client"}};
    for (const auto& [field, code] : required) {
        for (const bool missing : {true, false}) {
            auto join = complete;
            if (missing) {
                join.erase(field);
            } else {
                join[field] = Json::array();
            }
            Raw client(port);
            client.Send(join);
            Check(client.Next("error").at("code") == code, std::string("Wrong refusal: ") + field);
            Wait([&] { return client.Closed(); }, "incomplete join closed");
        }
    }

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

// A phone can be silent for longer than the idle limit while it prepares its graphics.
void SlowLoading(const ContentSource& content)
{
    auto settings = Settings();
    settings.idleLimit = 1s;
    settings.matchSeconds = 60;
    RoomServer server(content, settings);
    Raw a(server.Port()), b(server.Port());
    a.Welcome();
    b.Welcome();
    const auto assignment = Assign(a, b);
    std::this_thread::sleep_for(2500ms);
    a.Send(ForMatch(assignment, "world_ready"));
    b.Send(ForMatch(assignment, "world_ready"));
    a.Next("match_start");
    b.Next("match_start");
    // The limit applies again during the match.
    Wait([&] { return a.Closed() && b.Closed(); }, "silent players removed from the match");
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
        Check(argc == 3 && ix::initNetSystem(), "Expected content and a part of the test");
        const auto root = std::filesystem::u8path(argv[1]);
        const ContentSource content(root);
        const auto play = content.ReadJson("play.json");
        const std::string part = argv[2];
        if (part == "match") {
            TwoApps(content, play);
        } else if (part == "results") {
            NextMatchFromResults(content, play);
        } else if (part == "messages") {
            Refusals(content);
            SlowLoading(content);
            Interruptions(content);
        } else if (part == "modes") {
            FourModes(content, play);
        } else if (part == "rooms") {
            Rooms(content);
        } else if (part == "isolation") {
            Isolation(root);
        } else if (part == "hosting") {
            HostingApp(content, play);
        } else if (part == "unread") {
            UnreadStates(content);
        } else {
            Check(false, "Unknown part");
        }
        ix::uninitNetSystem();
        std::cout << "Room server passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
