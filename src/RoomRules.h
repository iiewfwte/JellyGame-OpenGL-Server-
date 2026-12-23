#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace JellyServer {
using TimePoint = std::chrono::steady_clock::time_point;

enum class RoomPhase { Waiting, Voting, Loading, Countdown, Playing, Ended };
enum class JoinResult { Accepted, InvalidPlayer, AlreadyJoined, RoomFull, MatchInProgress };

// The name used by phase messages. The client compares "waiting" and "voting".
const char* PhaseName(RoomPhase phase);

struct RoomSettings {
    std::string id;
    std::vector<std::string> modes;
    std::size_t maxPlayers = 4;
    std::chrono::milliseconds readyDelay{5000}, votingTime{10000}, votingFastFinish{1500}, loadingLimit{45000},
        countdownTime{3400}, resultTime{5000};
};

struct RoomMember {
    std::string id, name, vote;
    bool ready = false, loaded = false;
};

// Everything fixed when a mode is drawn. Players are listed in the order they joined.
struct MatchPlan {
    struct Player {
        std::string id, name;
    };
    std::string matchId, mode;
    std::uint64_t generation = 0;
    std::uint32_t seed = 0;
    std::vector<Player> players;
    // Set when everyone has loaded. It stays available after the countdown ends.
    std::optional<TimePoint> startAt;
};

struct RoomEvent {
    enum class Kind {
        PlayerJoined, PlayerLeft, ReadyChanged, VoteChanged, PhaseChanged, MatchPrepared, MatchScheduled, MatchCancelled
    };
    Kind kind;
    // The phase right after this event. A later event in the same batch can already have moved on.
    RoomPhase phase;
    // Empty when the event concerns the whole room.
    std::string playerId;
    // Zero when the event does not belong to a match.
    std::uint64_t generation = 0;
    std::string reason;
};

// The rules of one room, without sockets, threads or a clock of its own. Every call takes the
// current time and first applies the deadlines that have passed, so the order of calls alone
// decides the outcome. Calls must come from one thread and their times must not go backwards.
class RoomRules {
public:
    static constexpr std::size_t minPlayers = 2;

    // The same seed and calls draw the same modes and match seeds.
    RoomRules(RoomSettings settings, std::uint32_t seed);

    JoinResult Join(const std::string& playerId, const std::string& name, TimePoint now);
    // These return true only if they changed the room.
    bool Leave(const std::string& playerId, TimePoint now);
    bool SetReady(const std::string& playerId, bool ready, TimePoint now);
    bool Vote(const std::string& playerId, const std::string& mode, TimePoint now);

    // A match is scheduled once the server and all of its players have loaded the world.
    // Reports for an earlier generation are ignored.
    bool ServerLoaded(std::uint64_t generation, TimePoint now);
    bool PlayerLoaded(const std::string& playerId, std::uint64_t generation, TimePoint now);
    bool FinishMatch(std::uint64_t generation, TimePoint now);
    bool CancelMatch(std::uint64_t generation, const std::string& reason, TimePoint now);

    void Update(TimePoint now);
    std::vector<RoomEvent> ConsumeEvents();

    const std::string& Id() const { return settings.id; }
    RoomPhase Phase() const { return phase; }
    bool Joinable() const { return phase == RoomPhase::Waiting && members.size() < settings.maxPlayers; }
    const std::vector<RoomMember>& Members() const { return members; }
    // In Waiting this is set only while a majority is ready.
    std::optional<TimePoint> Deadline() const { return deadline; }
    // Present from Loading until the room returns to Waiting.
    const std::optional<MatchPlan>& Match() const { return match; }
    std::size_t RequiredReady() const;
    std::size_t ReadyCount() const;

private:
    using Kind = RoomEvent::Kind;

    RoomMember* Find(const std::string& playerId);
    void Emit(Kind kind, const std::string& playerId = {}, const std::string& reason = {});
    void Enter(RoomPhase next, std::optional<TimePoint> until);
    void ReviewReady(TimePoint now);
    void ReviewVotes(TimePoint now);
    void ReviewLoading(TimePoint now);
    void PrepareMatch(TimePoint now);
    void ReturnToWaiting();
    void Cancel(const std::string& reason);
    bool MatchActive(std::uint64_t generation) const;
    std::string DrawMode();

    RoomSettings settings;
    std::mt19937 random;
    RoomPhase phase = RoomPhase::Waiting;
    std::vector<RoomMember> members;
    std::optional<TimePoint> deadline;
    std::optional<MatchPlan> match;
    std::uint64_t lastGeneration = 0;
    bool serverLoaded = false;
    std::vector<RoomEvent> events;
};
}
