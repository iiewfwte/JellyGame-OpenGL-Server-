#include "RoomServer.h"

#include "ClientConnection.h"
#include "RoomTransport.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <timeapi.h>
#endif

#include <ixwebsocket/IXHttpServer.h>
#include <ixwebsocket/IXNetSystem.h>

#include <algorithm>
#include <future>
#include <map>
#include <random>
#include <stdexcept>
#include <utility>

namespace JellyServer {
using namespace std::chrono_literals;
using Json = StageAsset::Json;
using Clock = std::chrono::steady_clock;

namespace {
// Leaves room for HTTP requests while every seat of the default 16 rooms is taken.
constexpr std::size_t maxConnections = 96;
constexpr int maxWaiting = 256;
// A client sends about 50 inputs a second. After a stall several seconds of them arrive at once.
constexpr int maxMessagesPerSecond = 500;
constexpr int maxFaults = 20;
constexpr std::size_t maxNameBytes = 32;
constexpr int pingSeconds = 5;

struct NetworkLifetime {
    NetworkLifetime()
    {
        if (!ix::initNetSystem()) {
            throw std::runtime_error("Socket initialization failed");
        }
    }
    ~NetworkLifetime() { ix::uninitNetSystem(); }
};

#ifdef _WIN32
// The default timer wakes threads up to 16 ms late, close to a whole 20 ms step.
struct FineTimer {
    FineTimer() { timeBeginPeriod(1); }
    ~FineTimer() { timeEndPeriod(1); }
};
#endif

// The library shares the address on Windows, where a second server would then bind the same port
// without an error and take some of the connections.
void RequireFreePort(const std::string& host, int port)
{
#ifdef _WIN32
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<u_short>(port));
    if (inet_pton(AF_INET, host.c_str(), &address.sin_addr) != 1) {
        throw std::invalid_argument("Invalid server address " + host);
    }
    const auto probe = socket(AF_INET, SOCK_STREAM, 0);
    const int exclusive = 1;
    const bool available = probe != INVALID_SOCKET &&
        setsockopt(probe, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive),
            sizeof(exclusive)) == 0 &&
        bind(probe, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
    if (probe != INVALID_SOCKET) {
        closesocket(probe);
    }
    if (!available) {
        throw std::runtime_error("Port " + std::to_string(port) + " is not available");
    }
#else
    static_cast<void>(host);
    static_cast<void>(port);
#endif
}

ix::HttpResponsePtr Respond(int status, const std::string& description, const Json& body)
{
    return std::make_shared<ix::HttpResponse>(status, description, ix::HttpErrorCode::Ok,
        ix::WebSocketHttpHeaders{{"Content-Type", "application/json"}, {"Cache-Control", "no-store"}}, body.dump());
}

// Names go to the console and to every player, so control characters are not allowed.
bool ValidName(const std::string& name)
{
    return !name.empty() && name.size() <= maxNameBytes && std::none_of(name.begin(), name.end(), [](char c) {
        return static_cast<unsigned char>(c) < 0x20 || c == 0x7f;
    });
}

std::string Path(const std::string& uri)
{
    return uri.substr(0, uri.find('?'));
}
}

class RoomServer::State {
public:
    State(StageAsset::ContentSource source, ServerSettings options, Log sink)
        : settings(std::move(options)), log(sink ? std::move(sink) : [](const std::string&) {}),
          content(std::move(source)), server(settings.port, settings.host, 16, maxConnections, AF_INET, 5, 3)
    {
        match.fixedSeconds = content.ReadJson("play.json").at("fixedSeconds").get<double>();
        match.limitSeconds = settings.matchSeconds;
        modes = {{"modes", Json::array()}};
        for (const auto& mode : settings.room.modes) {
            modes["modes"].push_back({{"id", mode}});
        }
        callbacks.send = [this](const std::string& playerId, const OutgoingMessage& message) {
            const auto found = players.find(playerId);
            if (found != players.end()) {
                found->second->Send(message);
            }
        };
        callbacks.wake = [this] {
            {
                std::lock_guard<std::mutex> lock(mutex);
                woken = true;
            }
            changed.notify_one();
        };
        callbacks.log = log;
        OpenRoom(firstRoom, Clock::now());
        Publish();
        Listen();
        thread = std::thread([this] {
            try {
                Run();
            } catch (const std::exception& error) {
                log(std::string("server error: ") + error.what());
            }
            running = false;
        });
    }

    ~State()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
        }
        changed.notify_one();
        thread.join();
        // Its workers use the members above. They must end before anything is destroyed.
        server.stop();
    }

    int Port() { return server.getPort(); }
    bool Running() const { return running; }

private:
    using Connection = std::shared_ptr<ClientConnection>;
    enum class Kind { Opened, Message, Closed, CreateRoom };

    struct Event {
        Kind kind;
        Connection connection;
        Json message;
        TimePoint received = Clock::now();
        // Receives the summary of the new room, or null if there is no space for one.
        std::optional<std::promise<Json>> created;
    };

    struct Client {
        Connection connection;
        std::string playerId;
        // Empty until the player has joined.
        std::string room;
        TimePoint lastReceived, second;
        int inSecond = 0, faults = 0;
        bool closing = false;
    };

    struct Room {
        std::unique_ptr<ServerRoom> room;
        TimePoint lastUsed;
    };

    void Listen()
    {
        server.setMaxMessageSize(StageFive::maxMessageBytes);
        server.setLogCallback([](ix::LogLevel, const std::string&) {});
        server.setOnConnectionCallback([this](const ix::HttpRequestPtr& request, const auto&) {
            return Answer(*request);
        });
        static_cast<ix::WebSocketServer&>(server).setOnConnectionCallback(
            [this](std::weak_ptr<ix::WebSocket> socket, const auto&) { Accept(socket); });
        if (settings.port) {
            RequireFreePort(settings.host, settings.port);
        }
        const auto [listening, error] = server.listen();
        if (!listening) {
            throw std::runtime_error("Cannot open port " + std::to_string(settings.port) + ": " + error);
        }
        server.start();
    }

    // Runs on a connection thread.
    ix::HttpResponsePtr Answer(const ix::HttpRequest& request)
    {
        const auto path = Path(request.uri);
        const bool get = request.method == "GET";
        if (get && path == "/api/modes") {
            return Respond(200, "OK", modes);
        }
        if (get && path == "/api/time") {
            return Respond(200, "OK", {{"serverTimeMs", WallMilliseconds()}});
        }
        if (path == "/api/rooms" && get) {
            std::lock_guard<std::mutex> lock(mutex);
            return Respond(200, "OK", {{"rooms", roomList}});
        }
        if (path == "/api/rooms" && request.method == "POST") {
            Event event{Kind::CreateRoom, {}, {}};
            auto created = event.created.emplace().get_future();
            Json room;
            try {
                if (Push(std::move(event)) && created.wait_for(2s) == std::future_status::ready) {
                    room = created.get();
                }
            } catch (const std::future_error&) {
                // The server stopped before it reached the request.
            }
            return room.is_null() ? Respond(503, "Service Unavailable", {{"error", "too_many_rooms"}}) :
                Respond(200, "OK", {{"room", std::move(room)}});
        }
        return Respond(404, "Not Found", {{"error", "not_found"}});
    }

    // Runs on a connection thread, like the callback it registers.
    void Accept(const std::weak_ptr<ix::WebSocket>& weak)
    {
        const auto socket = weak.lock();
        if (!socket) {
            return;
        }
        socket->setPingInterval(pingSeconds);
        socket->setOnMessageCallback([this, weak, connection = Connection()](
                                         const ix::WebSocketMessagePtr& message) mutable {
            switch (message->type) {
            case ix::WebSocketMessageType::Open:
                if (Path(message->openInfo.uri) != "/ws/jelly") {
                    if (const auto rejected = weak.lock()) {
                        rejected->close();
                    }
                    return;
                }
                connection = std::make_shared<ClientConnection>(++lastConnection, weak);
                Push({Kind::Opened, connection, {}});
                break;
            case ix::WebSocketMessageType::Message:
                if (connection && !message->binary) {
                    auto data = StageFive::ParseNetworkObject(message->str);
                    if (data.is_object() && data.contains("type") && data.at("type").is_string()) {
                        if (++connection->waiting > maxWaiting) {
                            connection->Close();
                            return;
                        }
                        Push({Kind::Message, connection, std::move(data)});
                    }
                }
                break;
            case ix::WebSocketMessageType::Close:
            case ix::WebSocketMessageType::Error:
                if (connection) {
                    Push({Kind::Closed, std::exchange(connection, {}), {}});
                }
                break;
            default:
                break;
            }
        });
    }

    // Returns false once the server is stopping. Nobody would handle the event.
    bool Push(Event event)
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (stopping) {
                return false;
            }
            inbox.push_back(std::move(event));
        }
        changed.notify_one();
        return true;
    }

    void Run()
    {
        for (;;) {
            std::vector<Event> batch;
            {
                std::unique_lock<std::mutex> lock(mutex);
                changed.wait_until(lock, NextTime(), [this] {
                    return stopping || woken || !inbox.empty();
                });
                if (stopping) {
                    // Ends the wait of requests for a room.
                    inbox.clear();
                    break;
                }
                woken = false;
                batch.swap(inbox);
            }
            for (auto& event : batch) {
                Handle(event);
            }
            const auto now = Clock::now();
            CheckRooms(now);
            CheckClients(now);
            Publish();
        }
        const auto now = Clock::now();
        for (const auto& [id, room] : rooms) {
            room.room->Close("server_stopping", now);
        }
        for (const auto& [id, client] : clients) {
            client.connection->Close();
        }
        // Give the last messages a moment to leave. A client that does not read is cut off.
        const auto limit = now + 500ms;
        while (Clock::now() < limit && !std::all_of(clients.begin(), clients.end(), [](const auto& item) {
            return item.second.connection->Finished();
        })) {
            std::this_thread::sleep_for(5ms);
        }
    }

    TimePoint NextTime() const
    {
        auto next = Clock::now() + 1s;
        for (const auto& [id, room] : rooms) {
            if (const auto deadline = room.room->Deadline()) {
                next = std::min(next, *deadline);
            }
        }
        return next;
    }

    ServerRoom& OpenRoom(const std::string& id, TimePoint now)
    {
        auto rules = settings.room;
        rules.id = id;
        auto room = std::make_unique<ServerRoom>(
            std::move(rules), std::random_device{}(), content, match, callbacks);
        return *(rooms[id] = {std::move(room), now}).room;
    }

    Json CreateRoom(TimePoint now)
    {
        if (rooms.size() < settings.maxRooms) {
            // A number is never used again, so an old room list cannot lead into someone else's room.
            const auto id = roomPrefix + std::to_string(++lastRoom);
            log(id + ": created");
            return OpenRoom(id, now).Summary();
        }
        // Rooms that were requested but never entered must not lock everyone else out.
        const auto unused = std::find_if(rooms.begin(), rooms.end(), [](const auto& item) {
            return item.second.room->Empty();
        });
        if (unused == rooms.end()) {
            return {};
        }
        unused->second.lastUsed = now;
        return unused->second.room->Summary();
    }

    void CheckRooms(TimePoint now)
    {
        std::vector<std::string> unused;
        std::vector<std::string> ids;
        for (const auto& [id, room] : rooms) {
            ids.push_back(id);
        }
        for (const auto& id : ids) {
            Guard(id, now, [&](ServerRoom& room) { room.Update(now); });
            auto& entry = rooms.at(id);
            if (!entry.room->Empty()) {
                entry.lastUsed = now;
            } else if (id != firstRoom && now - entry.lastUsed >= settings.emptyRoomLimit && entry.room->Settled()) {
                unused.push_back(id);
            }
        }
        for (const auto& id : unused) {
            rooms.erase(id);
            log(id + ": closed, nobody is in it");
        }
    }

    // An unexpected error ends only the room it happened in.
    template <typename Action>
    bool Guard(const std::string& id, TimePoint now, const Action& action)
    {
        try {
            action(*rooms.at(id).room);
            return true;
        } catch (const std::exception& error) {
            log(id + ": reset after an error: " + error.what());
        }
        for (auto& [number, client] : clients) {
            if (client.room == id) {
                client.room.clear();
                Disconnect(client, now, "room error");
            }
        }
        OpenRoom(id, now);
        return false;
    }

    void Handle(Event& event)
    {
        const auto now = Clock::now();
        if (event.kind == Kind::CreateRoom) {
            event.created->set_value(CreateRoom(now));
            return;
        }
        const auto id = event.connection->id;
        if (event.kind == Kind::Opened) {
            Client client;
            client.connection = std::move(event.connection);
            client.lastReceived = event.received;
            clients.emplace(id, std::move(client));
            return;
        }
        const auto found = clients.find(id);
        if (found == clients.end()) {
            return;
        }
        auto& client = found->second;
        if (event.kind == Kind::Closed) {
            Disconnect(client, now, "disconnected");
            clients.erase(found);
            return;
        }
        --event.connection->waiting;
        if (client.closing) {
            return;
        }
        client.lastReceived = event.received;
        if (event.received - client.second >= 1s) {
            client.second = event.received;
            client.inSecond = 0;
        }
        if (++client.inSecond > maxMessagesPerSecond) {
            Disconnect(client, now, "too many messages");
            return;
        }
        std::string fault;
        const auto receive = [&](const auto& action) {
            try {
                action();
            } catch (const Json::exception& error) {
                fault = error.what();
            } catch (const std::invalid_argument& error) {
                fault = error.what();
            }
        };
        if (!client.room.empty()) {
            Guard(std::string(client.room), now, [&](ServerRoom& room) {
                receive([&] { room.Receive(client.playerId, event.message, event.received, now); });
            });
        } else if (event.message.at("type") == "join") {
            receive([&] { Join(client, event.message, now); });
        }
        if (!fault.empty()) {
            log("ignored message: " + fault);
            if (++client.faults >= maxFaults && !client.closing) {
                Disconnect(client, now, "too many invalid messages");
            }
        }
    }

    void Join(Client& client, const Json& message, TimePoint now)
    {
        const auto refuse = [&](const std::string& code) {
            log("join refused: " + code);
            const Json body{{"type", "error"}, {"code", code}};
            client.connection->Send({std::make_shared<const std::vector<std::string>>(1, body.dump()), false});
            Disconnect(client, now, code);
        };
        const auto text = [&](const char* key) {
            const auto field = message.find(key);
            return field != message.end() && field->is_string() ? field->get<std::string>() : std::string();
        };
        const auto roomId = text("room");
        const auto name = text("nickname");
        const auto protocol = message.find("hostProtocol");
        if (protocol == message.end() || *protocol != 1 || text("mapVersion") != "stage9") {
            refuse("unsupported_client");
        } else if (!rooms.count(roomId)) {
            refuse("room_not_found");
        } else if (!ValidName(name)) {
            refuse("invalid_nickname");
        } else {
            const auto playerId = "p" + std::to_string(++lastPlayer);
            players.emplace(playerId, client.connection);
            auto result = JoinResult::InvalidPlayer;
            if (!Guard(roomId, now, [&](ServerRoom& room) { result = room.Join(playerId, name, now); })) {
                players.erase(playerId);
                Disconnect(client, now, "room error");
            } else if (result == JoinResult::Accepted) {
                client.playerId = playerId;
                client.room = roomId;
                log(roomId + ": " + playerId + " joined as " + name);
            } else {
                players.erase(playerId);
                refuse(result == JoinResult::RoomFull ? "room_full" : "match_in_progress");
            }
        }
    }

    // Takes the player out at once. The connection itself ends when its socket reports it.
    void Disconnect(Client& client, TimePoint now, const std::string& reason)
    {
        client.closing = true;
        client.connection->Close();
        if (client.playerId.empty()) {
            return;
        }
        const auto playerId = std::exchange(client.playerId, {});
        players.erase(playerId);
        log(playerId + " left: " + reason);
        if (const auto room = std::exchange(client.room, {}); !room.empty()) {
            Guard(room, now, [&](ServerRoom& left) { left.Leave(playerId, now); });
        }
    }

    void CheckClients(TimePoint now)
    {
        for (auto& [id, client] : clients) {
            // A phone can be silent while it prepares its graphics. The loading limit of the room covers that.
            if (!client.closing && (client.room.empty() || !rooms.at(client.room).room->Loading()) &&
                now - client.lastReceived >= (client.room.empty() ? settings.joinLimit : settings.idleLimit)) {
                Disconnect(client, now, "no messages");
            }
        }
    }

    void Publish()
    {
        auto list = Json::array();
        for (const auto& [id, room] : rooms) {
            list.push_back(room.room->Summary());
        }
        std::lock_guard<std::mutex> lock(mutex);
        roomList = std::move(list);
    }

    const NetworkLifetime network;
#ifdef _WIN32
    const FineTimer timer;
#endif
    const ServerSettings settings;
    const Log log;
    const StageAsset::ContentSource content;
    const std::string roomPrefix = "server-", firstRoom = roomPrefix + "1";
    MatchOptions match;
    ServerRoom::Callbacks callbacks;
    Json modes;

    std::mutex mutex;
    std::condition_variable changed;
    std::vector<Event> inbox;
    Json roomList;
    bool woken = false, stopping = false;
    std::atomic<std::uint64_t> lastConnection{0};
    std::atomic<bool> running{true};

    // Used by the server thread only.
    std::map<std::uint64_t, Client> clients;
    std::map<std::string, Connection> players;
    std::uint64_t lastPlayer = 0, lastRoom = 1;
    std::map<std::string, Room> rooms;

    ix::HttpServer server;
    std::thread thread;
};

RoomServer::RoomServer(StageAsset::ContentSource content, ServerSettings settings, Log log)
    : state(std::make_unique<State>(std::move(content), std::move(settings), std::move(log)))
{
}

RoomServer::~RoomServer() = default;

int RoomServer::Port() const
{
    return state->Port();
}

bool RoomServer::Running() const
{
    return state->Running();
}
}
