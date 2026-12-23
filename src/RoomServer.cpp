#include "RoomServer.h"

#include "ClientConnection.h"
#include "RoomTransport.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include <ixwebsocket/IXHttpServer.h>
#include <ixwebsocket/IXNetSystem.h>

#include <algorithm>
#include <map>
#include <random>
#include <stdexcept>
#include <utility>

namespace JellyServer {
using namespace std::chrono_literals;
using Json = StageAsset::Json;
using Clock = std::chrono::steady_clock;

namespace {
constexpr std::size_t maxConnections = 64;
constexpr int maxWaiting = 256;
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

std::string Path(const std::string& uri)
{
    return uri.substr(0, uri.find('?'));
}
}

class RoomServer::State {
public:
    State(StageAsset::ContentSource source, ServerSettings options, Log sink)
        : settings(std::move(options)), log(sink ? std::move(sink) : [](const std::string&) {}),
          server(settings.port, settings.host, 16, maxConnections, AF_INET, 5, 3)
    {
        MatchOptions match;
        match.fixedSeconds = source.ReadJson("play.json").at("fixedSeconds").get<double>();
        match.limitSeconds = settings.matchSeconds;
        modes = {{"modes", Json::array()}};
        for (const auto& mode : settings.room.modes) {
            modes["modes"].push_back({{"id", mode}});
        }
        ServerRoom::Callbacks callbacks;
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
        const auto id = settings.room.id;
        rooms.emplace(id, std::make_unique<ServerRoom>(
            settings.room, std::random_device{}(), std::move(source), match, std::move(callbacks)));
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
    enum class Kind { Opened, Message, Closed };

    struct Event {
        Kind kind;
        Connection connection;
        Json message;
        TimePoint received = Clock::now();
    };

    struct Client {
        Connection connection;
        std::string playerId;
        ServerRoom* room = nullptr;
        TimePoint lastReceived;
        bool closing = false;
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
        if (path == "/api/rooms" && (get || request.method == "POST")) {
            std::lock_guard<std::mutex> lock(mutex);
            // There is one room for now. A request to create one leads to it.
            return Respond(200, "OK", get ? Json{{"rooms", roomList}} : Json{{"room", roomList.at(0)}});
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

    void Push(Event event)
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            inbox.push_back(std::move(event));
        }
        changed.notify_one();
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
                    break;
                }
                woken = false;
                batch.swap(inbox);
            }
            for (auto& event : batch) {
                Handle(event);
            }
            const auto now = Clock::now();
            for (const auto& [id, room] : rooms) {
                room->Update(now);
            }
            CheckClients(now);
            Publish();
        }
        const auto now = Clock::now();
        for (const auto& [id, room] : rooms) {
            room->Close("server_stopping", now);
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
            if (const auto deadline = room->Deadline()) {
                next = std::min(next, *deadline);
            }
        }
        return next;
    }

    void Handle(Event& event)
    {
        const auto id = event.connection->id;
        const auto now = Clock::now();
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
        try {
            if (client.room) {
                client.room->Receive(client.playerId, event.message, event.received, now);
            } else if (event.message.at("type") == "join") {
                Join(client, event.message, now);
            }
        } catch (const Json::exception& error) {
            log("ignored message: " + std::string(error.what()));
        } catch (const std::invalid_argument& error) {
            log("ignored message: " + std::string(error.what()));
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
        const auto room = rooms.find(message.at("room").get<std::string>());
        const auto name = message.at("nickname").get<std::string>();
        if (message.at("hostProtocol") != 1 || message.at("mapVersion") != "stage9") {
            refuse("unsupported_client");
        } else if (room == rooms.end()) {
            refuse("room_not_found");
        } else if (name.empty() || name.size() > maxNameBytes) {
            refuse("invalid_nickname");
        } else {
            const auto playerId = "p" + std::to_string(++lastPlayer);
            players.emplace(playerId, client.connection);
            const auto result = room->second->Join(playerId, name, now);
            if (result == JoinResult::Accepted) {
                client.playerId = playerId;
                client.room = room->second.get();
                log(room->first + ": " + playerId + " joined as " + name);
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
        if (auto* room = std::exchange(client.room, nullptr)) {
            players.erase(client.playerId);
            log(client.playerId + " left: " + reason);
            room->Leave(client.playerId, now);
        }
    }

    void CheckClients(TimePoint now)
    {
        for (auto& [id, client] : clients) {
            if (!client.closing &&
                now - client.lastReceived >= (client.room ? settings.idleLimit : settings.joinLimit)) {
                Disconnect(client, now, "no messages");
            }
        }
    }

    void Publish()
    {
        auto list = Json::array();
        for (const auto& [id, room] : rooms) {
            list.push_back(room->Summary());
        }
        std::lock_guard<std::mutex> lock(mutex);
        roomList = std::move(list);
    }

    const NetworkLifetime network;
    const ServerSettings settings;
    const Log log;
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
    std::uint64_t lastPlayer = 0;
    std::map<std::string, std::unique_ptr<ServerRoom>> rooms;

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
