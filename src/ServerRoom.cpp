#include "ServerRoom.h"

#include "ConnectionRouter.h"

#include <algorithm>
#include <utility>

namespace JellyServer {
using namespace std::chrono_literals;
using Json = StageAsset::Json;

namespace {
// Clients name their peers by player ID. The server uses one that no player receives.
constexpr const char* serverId = "server";
// All traffic passes the room socket, so the only route never changes.
constexpr std::uint64_t routeVersion = 1;
constexpr std::size_t maxChatBytes = 200;

OutgoingMessage Pack(const Json& message)
{
    return {std::make_shared<const std::vector<std::string>>(1, message.dump()), false};
}
}

std::int64_t WallMilliseconds()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

ServerRoom::ServerRoom(RoomSettings settings, std::uint32_t seed, StageAsset::ContentSource content,
    MatchOptions options, Callbacks callbacks)
    : rules(std::move(settings), seed), content(std::move(content)), options(options), callbacks(std::move(callbacks))
{
}

Json ServerRoom::Summary() const
{
    return {{"id", rules.Id()}, {"label", rules.Id()}, {"phase", PhaseName(rules.Phase())},
        {"gamePlayers", rules.Members().size()}, {"joinable", rules.Joinable()}};
}

JoinResult ServerRoom::Join(const std::string& playerId, const std::string& name, TimePoint now)
{
    Update(now);
    const auto result = rules.Join(playerId, name, now);
    if (result == JoinResult::Accepted) {
        // The client ignores everything else until it knows its own ID.
        Send(playerId, WithReady({{"type", "welcome"}, {"playerId", playerId},
            {"phase", PhaseName(rules.Phase())}, {"serverTimeMs", WallMilliseconds()}}));
    }
    Flush(now);
    return result;
}

void ServerRoom::Leave(const std::string& playerId, TimePoint now)
{
    Update(now);
    rules.Leave(playerId, now);
    Flush(now);
}

void ServerRoom::Receive(const std::string& playerId, const Json& message, TimePoint received, TimePoint now)
{
    Update(now);
    const auto& type = message.at("type").get_ref<const std::string&>();
    if (type == "ping") {
        Send(playerId, {{"type", "pong"}, {"clientTimeMs", message.at("clientTimeMs").get<std::int64_t>()},
            {"serverTimeMs", WallMilliseconds()}});
    } else if (type == "ready_vote") {
        rules.SetReady(playerId, message.at("ready").get<bool>(), now);
    } else if (type == "vote_mode") {
        rules.Vote(playerId, message.at("modeId").get<std::string>(), now);
    } else if (type == "chat") {
        const auto& text = message.at("content").get_ref<const std::string&>();
        const auto& members = rules.Members();
        const auto sender = std::find_if(members.begin(), members.end(), [&](const auto& member) {
            return member.id == playerId;
        });
        if (sender != members.end() && !text.empty() && text.size() <= maxChatBytes) {
            Broadcast({{"type", "chat"}, {"playerId", playerId}, {"sender", sender->name}, {"content", text}});
        }
    } else if (match && message.contains("matchId") && message.at("matchId") == match->id &&
        message.at("hostGeneration") == match->generation) {
        ReceiveForMatch(playerId, message, received, now);
    }
    Flush(now);
}

void ServerRoom::ReceiveForMatch(const std::string& playerId, const Json& message, TimePoint received, TimePoint now)
{
    const auto& type = message.at("type").get_ref<const std::string&>();
    if (type == "player_input") {
        if (match->runner && message.at("routeVersion") == routeVersion) {
            match->runner->Submit(playerId, JellyCore::ReadInput(message), received);
        }
    } else if (type == "world_ready") {
        rules.PlayerLoaded(playerId, match->generation, now);
    } else if (type == "world_failed") {
        rules.CancelMatch(match->generation, "world_failed", now);
    } else if (type == "route_request" || type == "route_query") {
        auto route = ForMatch("route_commit");
        route.update({{"playerId", playerId}, {"route", "Relay"}, {"routeVersion", routeVersion}});
        Send(playerId, route);
    }
    // snapshot_request needs no answer. The next state follows within 50 ms and TCP never loses the last one.
}

void ServerRoom::Update(TimePoint now)
{
    stopping.erase(std::remove_if(stopping.begin(), stopping.end(), [](const auto& task) {
        return task.wait_for(0s) == std::future_status::ready;
    }), stopping.end());
    rules.Update(now);
    Flush(now);
    if (!match || !match->runner) {
        return;
    }
    const auto generation = match->generation;
    for (auto& output : match->runner->Poll()) {
        if (output.kind == MatchOutput::Kind::Loaded) {
            rules.ServerLoaded(generation, now);
        } else if (output.kind == MatchOutput::Kind::Failed) {
            callbacks.log(rules.Id() + ": match failed: " + output.error);
            rules.CancelMatch(generation, "server_error", now);
        } else if (output.message.at("type") == "match_result") {
            auto result = std::move(output.message);
            result["hostGeneration"] = generation;
            Broadcast(result);
            rules.FinishMatch(generation, now);
        } else {
            BroadcastWorld(std::move(output.message));
        }
    }
    Flush(now);
}

void ServerRoom::Close(const std::string& reason, TimePoint now)
{
    Update(now);
    if (match) {
        rules.CancelMatch(match->generation, reason, now);
    }
    Flush(now);
}

void ServerRoom::Flush(TimePoint now)
{
    // Preparing a match can fail and produce more events.
    for (auto events = rules.ConsumeEvents(); !events.empty(); events = rules.ConsumeEvents()) {
        for (const auto& event : events) {
            Apply(event, now);
        }
    }
}

void ServerRoom::Apply(const RoomEvent& event, TimePoint now)
{
    using Kind = RoomEvent::Kind;
    switch (event.kind) {
    case Kind::PlayerJoined:
        break;
    case Kind::PlayerLeft:
        if (match) {
            if (match->runner) {
                match->runner->RemovePlayer(event.playerId);
            }
            auto left = ForMatch("player_left");
            left["playerId"] = event.playerId;
            Broadcast(left);
        }
        break;
    case Kind::ReadyChanged:
        Broadcast(WithReady({{"type", "ready_update"}, {"phase", PhaseName(event.phase)}}));
        break;
    case Kind::VoteChanged: {
        Json votes = Json::object();
        for (const auto& member : rules.Members()) {
            if (!member.vote.empty()) {
                votes[member.id] = member.vote;
            }
        }
        Broadcast({{"type", "vote_update"}, {"room", rules.Id()}, {"phase", PhaseName(event.phase)}, {"votes", votes}});
        break;
    }
    case Kind::PhaseChanged: {
        callbacks.log(rules.Id() + ": " + PhaseName(event.phase));
        auto update = WithReady({{"type", "phase_update"}, {"phase", PhaseName(event.phase)}});
        if (rules.Match()) {
            update["selectedModeId"] = rules.Match()->mode;
        }
        Broadcast(update);
        if (event.phase == RoomPhase::Ended || event.phase == RoomPhase::Waiting) {
            ReleaseMatch();
        }
        break;
    }
    case Kind::MatchPrepared:
        PrepareMatch(now);
        break;
    case Kind::MatchScheduled: {
        const auto startAt = *rules.Match()->startAt;
        match->runner->Start(startAt);
        // Only the difference matters to clients. Their clocks do not have to agree with this one.
        const auto serverTime = WallMilliseconds();
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            startAt - std::chrono::steady_clock::now()).count();
        auto start = ForMatch("match_start");
        start.update({{"serverTimeMs", serverTime},
            {"startAtMs", serverTime + std::max<std::int64_t>(0, remaining)}});
        Broadcast(start);
        break;
    }
    case Kind::MatchCancelled:
        callbacks.log(rules.Id() + ": match cancelled: " + event.reason);
        if (match) {
            auto aborted = ForMatch("match_aborted");
            aborted["reason"] = event.reason;
            Broadcast(aborted);
            ReleaseMatch();
        }
        break;
    }
}

void ServerRoom::PrepareMatch(TimePoint now)
{
    const auto plan = *rules.Match();
    try {
        auto config = MakeConfig(plan, options.fixedSeconds);
        if (options.limitSeconds) {
            config.limitSeconds = *options.limitSeconds;
        }
        match.emplace();
        match->id = plan.matchId;
        match->mode = plan.mode;
        match->generation = plan.generation;
        match->runner = std::make_unique<MatchRunner>(content, config, plan.players, callbacks.wake);

        auto assignment = ForMatch("host_assigned");
        assignment.update({{"room", rules.Id()}, {"roomId", rules.Id()}, {"hostId", serverId},
            {"config", JellyCore::Encode(config)}, {"players", Json::array()}});
        for (const auto& player : plan.players) {
            assignment["players"].push_back({{"id", player.id}, {"name", player.name}});
        }
        Broadcast(assignment);
        for (const auto& player : plan.players) {
            auto route = ForMatch("route_commit");
            route.update({{"playerId", player.id}, {"route", "Relay"}, {"routeVersion", routeVersion}});
            Send(player.id, route);
        }
        callbacks.log(rules.Id() + ": prepared " + plan.matchId + " (" + plan.mode + ", " +
            std::to_string(plan.players.size()) + " players)");
    } catch (const std::exception& error) {
        callbacks.log(rules.Id() + ": cannot prepare a match: " + error.what());
        rules.CancelMatch(plan.generation, "server_error", now);
    }
}

void ServerRoom::ReleaseMatch()
{
    if (match && match->runner) {
        stopping.push_back(std::async(std::launch::async, [runner = std::move(match->runner)]() mutable {
            runner.reset();
        }));
    }
    match.reset();
}

Json ServerRoom::ForMatch(const std::string& type) const
{
    return {{"type", type}, {"matchId", match->id}, {"hostGeneration", match->generation}};
}

Json ServerRoom::WithReady(Json message) const
{
    auto ready = Json::array();
    for (const auto& member : rules.Members()) {
        if (member.ready) {
            ready.push_back(member.id);
        }
    }
    message.update({{"room", rules.Id()}, {"readyPlayerIds", std::move(ready)},
        {"requiredReady", rules.RequiredReady()}, {"playerCount", rules.Members().size()}});
    return message;
}

void ServerRoom::Send(const std::string& playerId, const Json& message)
{
    callbacks.send(playerId, Pack(message));
}

void ServerRoom::Broadcast(const Json& message)
{
    const auto packed = Pack(message);
    for (const auto& member : rules.Members()) {
        callbacks.send(member.id, packed);
    }
}

void ServerRoom::BroadcastWorld(Json message)
{
    const bool passing = message.at("type") == "world_snapshot" && !message.contains("result");
    const OutgoingMessage packed{std::make_shared<const std::vector<std::string>>(
        StageFive::PackState(std::move(message), match->generation, routeVersion)), passing};
    for (const auto& member : rules.Members()) {
        callbacks.send(member.id, packed);
    }
}
}
