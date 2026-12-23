// Fills a running JellyGameServer with players and reports what they receive. Not a CTest test.
#include <ixwebsocket/IXHttpClient.h>
#include <ixwebsocket/IXNetSystem.h>
#include <ixwebsocket/IXWebSocket.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace std::chrono_literals;
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;

constexpr std::size_t playersInRoom = 4;
constexpr std::array<const char*, 4> modes{"classic", "eat_battle", "survival", "color_paint"};

double Milliseconds(Clock::duration time)
{
    return std::chrono::duration<double, std::milli>(time).count();
}

std::int64_t Microseconds()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
}

struct Totals {
    std::vector<double> gaps, roundTrips, lateness;
    std::uint64_t bytes = 0;
    int states = 0, results = 0, aborted = 0, errors = 0, lost = 0;

    void Add(const Totals& other)
    {
        const auto append = [](auto& to, const auto& from) { to.insert(to.end(), from.begin(), from.end()); };
        append(gaps, other.gaps);
        append(roundTrips, other.roundTrips);
        append(lateness, other.lateness);
        bytes += other.bytes;
        states += other.states;
        results += other.results;
        aborted += other.aborted;
        errors += other.errors;
        lost += other.lost;
    }
};

class Player {
public:
    Player(const std::string& address, std::string room, std::string mode, int number)
        : room(std::move(room)), mode(std::move(mode)), number(number), random(number)
    {
        socket.setUrl("ws://" + address + "/ws/jelly");
        socket.disableAutomaticReconnection();
        socket.setOnMessageCallback([this](const ix::WebSocketMessagePtr& message) {
            std::lock_guard<std::mutex> lock(mutex);
            if (message->type == ix::WebSocketMessageType::Open) {
                Send({{"type", "join"}, {"room", this->room}, {"nickname", "LOAD" + std::to_string(this->number)},
                    {"hostProtocol", 1}, {"mapVersion", "stage9"}});
            } else if (message->type == ix::WebSocketMessageType::Message) {
                Receive(message->str);
            } else if (message->type == ix::WebSocketMessageType::Close ||
                message->type == ix::WebSocketMessageType::Error) {
                playing = false;
                totals.lost += !finishing;
            }
        });
        socket.start();
    }
    ~Player() { socket.stop(); }

    // Called about every 20 ms, like the frame of an app.
    void Step(bool ping)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (ping) {
            Send({{"type", "ping"}, {"clientTimeMs", Microseconds()}});
        }
        if (!playing || Clock::now() < start) {
            return;
        }
        if (sequence % 50 == 0) {
            std::uniform_real_distribution<double> axis(-0.7, 0.7);
            x = axis(random);
            y = axis(random);
        }
        const bool jump = ++sequence % 100 == 0;
        jumps += jump;
        auto input = ForMatch("player_input");
        input.update({{"version", 1}, {"routeVersion", 1}, {"sequence", sequence}, {"moveX", x}, {"moveY", y},
            {"jumpPressed", jump}, {"jumpId", jumps}});
        Send(input);
    }

    // The first match has begun.
    bool Started()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return totals.states > 0;
    }

    Totals Take()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return std::exchange(totals, {});
    }

    void Finish()
    {
        std::lock_guard<std::mutex> lock(mutex);
        finishing = true;
    }

private:
    void Send(const Json& message) { socket.sendText(message.dump()); }
    Json ForMatch(const char* type) const { return {{"type", type}, {"matchId", matchId}, {"hostGeneration", generation}}; }

    void State()
    {
        const auto now = Clock::now();
        if (lastState != Clock::time_point{}) {
            totals.gaps.push_back(Milliseconds(now - lastState));
        }
        lastState = now;
        ++totals.states;
    }

    void Receive(const std::string& text)
    {
        totals.bytes += text.size();
        // Reading every state would measure this program more than the server.
        if (text.find("\"type\":\"world_snapshot\"") != std::string::npos) {
            State();
            return;
        }
        const auto message = Json::parse(text);
        const auto type = message.at("type").get<std::string>();
        if (type == "snapshot_chunk") {
            if (message.at("index").get<int>() + 1 == message.at("count").get<int>()) {
                State();
            }
        } else if (type == "welcome" || type == "ready_update" || type == "phase_update") {
            const auto phase = message.at("phase").get<std::string>();
            if (phase == "waiting" && !ready && message.at("playerCount") == playersInRoom) {
                ready = true;
                Send({{"type", "ready_vote"}, {"ready", true}});
            } else if (phase == "voting" && ready) {
                ready = false;
                Send({{"type", "vote_mode"}, {"modeId", mode}});
            }
        } else if (type == "host_assigned") {
            matchId = message.at("matchId").get<std::string>();
            generation = message.at("hostGeneration").get<std::uint64_t>();
            step = message.at("config").at("fixedSeconds").get<double>();
            Send(ForMatch("world_ready"));
        } else if (type == "match_start") {
            start = Clock::now() +
                std::chrono::milliseconds(message.at("startAtMs").get<std::int64_t>() - message.at("serverTimeMs").get<std::int64_t>());
            lastState = {};
            sequence = jumps = 0;
            playing = true;
        } else if (type == "match_result") {
            // How far the match fell behind real time.
            totals.lateness.push_back(Milliseconds(Clock::now() - start) - message.at("tick").get<double>() * step * 1000);
            ++totals.results;
            playing = false;
        } else if (type == "match_aborted") {
            ++totals.aborted;
            playing = false;
        } else if (type == "error") {
            ++totals.errors;
        } else if (type == "pong") {
            totals.roundTrips.push_back((Microseconds() - message.at("clientTimeMs").get<std::int64_t>()) / 1000.0);
        }
    }

    const std::string room, mode;
    const int number;
    std::mutex mutex;
    std::minstd_rand random;
    Totals totals;
    std::string matchId;
    std::uint64_t generation = 0, sequence = 0, jumps = 0;
    double step = 0, x = 0, y = 0;
    bool ready = false, playing = false, finishing = false;
    Clock::time_point start, lastState;
    ix::WebSocket socket;
};

void Print(const char* name, std::vector<double>& values)
{
    if (values.empty()) {
        std::cout << name << ": none\n";
        return;
    }
    std::sort(values.begin(), values.end());
    const auto at = [&](double share) { return values[static_cast<std::size_t>((values.size() - 1) * share)]; };
    std::cout << name << " ms: median " << at(.5) << ", 99% " << at(.99) << ", 99.9% " << at(.999) << ", max "
              << values.back() << '\n';
}
}

int main(int argc, char** argv)
{
    try {
        if (argc != 4 || !ix::initNetSystem()) {
            throw std::runtime_error("Usage: RoomServerLoad <address:port> <rooms> <seconds>");
        }
        const std::string address = argv[1];
        const auto rooms = std::stoul(argv[2]);
        const std::chrono::seconds duration(std::stoi(argv[3]));

        ix::HttpClient http;
        std::vector<std::string> ids{"server-1"};
        while (ids.size() < rooms) {
            const auto response = http.post("http://" + address + "/api/rooms", std::string("{}"), http.createRequest());
            if (response->statusCode != 200) {
                throw std::runtime_error("Cannot create a room: " + std::to_string(response->statusCode));
            }
            ids.push_back(Json::parse(response->body).at("room").at("id"));
        }
        std::vector<std::unique_ptr<Player>> players;
        for (std::size_t i = 0; i < rooms * playersInRoom; ++i) {
            const auto room = i / playersInRoom;
            players.push_back(std::make_unique<Player>(address, ids[room], modes[room % modes.size()], static_cast<int>(i + 1)));
        }

        std::optional<Clock::time_point> end;
        const auto giveUp = Clock::now() + 60s;
        auto next = Clock::now();
        for (int frame = 0; !end || next < *end; ++frame) {
            for (auto& player : players) {
                player->Step(frame % 50 == 0);
            }
            if (!end && std::all_of(players.begin(), players.end(), [](auto& player) { return player->Started(); })) {
                for (auto& player : players) {
                    player->Take();
                }
                end = Clock::now() + duration;
                std::cout << "All " << players.size() << " players are in a match." << std::endl;
            }
            if (!end && next > giveUp) {
                throw std::runtime_error("Not every room started a match");
            }
            next += 20ms;
            std::this_thread::sleep_until(next);
        }

        Totals all;
        for (auto& player : players) {
            player->Finish();
            all.Add(player->Take());
        }
        players.clear();
        const auto slow = std::count_if(all.gaps.begin(), all.gaps.end(), [](double gap) { return gap > 100; });
        std::cout << rooms << " rooms, " << rooms * playersInRoom << " players, " << duration.count() << " s\n";
        Print("state interval", all.gaps);
        std::cout << "intervals over 100 ms: " << slow << " of " << all.gaps.size() << '\n';
        Print("round trip", all.roundTrips);
        Print("match behind real time", all.lateness);
        std::cout << "received: " << all.bytes * 8 / 1e6 / static_cast<double>(duration.count()) << " Mbit/s in total\n"
                  << "results " << all.results << ", aborted " << all.aborted << ", refused " << all.errors
                  << ", lost connections " << all.lost << std::endl;
        ix::uninitNetSystem();
        return all.aborted || all.errors || all.lost ? 1 : 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
