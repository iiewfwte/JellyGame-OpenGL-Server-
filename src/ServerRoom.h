#pragma once

#include "MatchRunner.h"
#include "RoomRules.h"

#include <future>
#include <memory>

namespace JellyServer {
// One message for a client. A large world state needs several frames that belong together.
struct OutgoingMessage {
    std::shared_ptr<const std::vector<std::string>> frames;
    // A newer world state makes this one worthless. Only such messages may be dropped.
    bool passing = false;
};

struct MatchOptions {
    double fixedSeconds = 0;
    // Replaces the time limit of the mode, for tests.
    std::optional<double> limitSeconds;
};

std::int64_t WallMilliseconds();

// A room and its match in terms of client messages, without sockets. The server judges the match,
// so every client joins as a guest. Calls must come from one thread.
class ServerRoom {
public:
    using Json = StageAsset::Json;

    struct Callbacks {
        std::function<void(const std::string& playerId, const OutgoingMessage&)> send;
        // Called from the match thread when Update() has something to collect.
        std::function<void()> wake;
        std::function<void(const std::string&)> log;
    };

    ServerRoom(RoomSettings settings, std::uint32_t seed, StageAsset::ContentSource content,
        MatchOptions options, Callbacks callbacks);

    JoinResult Join(const std::string& playerId, const std::string& name, TimePoint now);
    void Leave(const std::string& playerId, TimePoint now);
    // Throws a JSON or argument exception if a known message is malformed. The room is unchanged then.
    void Receive(const std::string& playerId, const Json& message, TimePoint received, TimePoint now);
    void Update(TimePoint now);
    // Ends a running match for its clients before the server stops.
    void Close(const std::string& reason, TimePoint now);

    std::optional<TimePoint> Deadline() const { return rules.Deadline(); }
    Json Summary() const;
    bool Empty() const { return rules.Members().empty(); }
    bool Loading() const { return rules.Phase() == RoomPhase::Loading; }
    // True once nothing of an earlier match is left, so destroying the room does not wait.
    bool Settled() const { return !match && stopping.empty(); }

private:
    struct Match {
        std::string id, mode;
        std::uint64_t generation = 0;
        std::unique_ptr<MatchRunner> runner;
    };

    void ReceiveForMatch(const std::string& playerId, const Json& message, TimePoint received, TimePoint now);
    void Flush(TimePoint now);
    void Apply(const RoomEvent& event, TimePoint now);
    void PrepareMatch(TimePoint now);
    void ReleaseMatch();
    void Send(const std::string& playerId, const Json& message);
    void Broadcast(const Json& message);
    void BroadcastWorld(Json message);
    Json ForMatch(const std::string& type) const;
    Json WithReady(Json message) const;

    RoomRules rules;
    const StageAsset::ContentSource content;
    const MatchOptions options;
    const Callbacks callbacks;
    std::optional<Match> match;
    // A match cancelled while it reads the map needs time to stop. The room does not wait for it.
    std::vector<std::future<void>> stopping;
};
}
