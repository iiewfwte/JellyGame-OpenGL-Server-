#include "RoomRules.h"

#include "GameRandom.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace JellyServer {
const char* PhaseName(RoomPhase phase)
{
    switch (phase) {
    case RoomPhase::Waiting:
        return "waiting";
    case RoomPhase::Voting:
        return "voting";
    case RoomPhase::Loading:
        return "loading";
    case RoomPhase::Countdown:
        return "countdown";
    case RoomPhase::Playing:
        return "playing";
    case RoomPhase::Ended:
        return "ended";
    }
    throw std::invalid_argument("Unknown room phase");
}

RoomRules::RoomRules(RoomSettings options, std::uint32_t seed) : settings(std::move(options)), random(seed)
{
    const auto& modes = settings.modes;
    if (settings.id.empty() || modes.empty() || std::count(modes.begin(), modes.end(), "") ||
        settings.maxPlayers < minPlayers) {
        throw std::invalid_argument("Invalid room settings");
    }
    for (const auto time : {settings.readyDelay, settings.votingTime, settings.votingFastFinish, settings.loadingLimit,
            settings.countdownTime, settings.resultTime}) {
        if (time.count() < 0) {
            throw std::invalid_argument("Invalid room timing");
        }
    }
}

std::size_t RoomRules::RequiredReady() const
{
    return std::max(minPlayers, members.size() / 2 + 1);
}

std::size_t RoomRules::ReadyCount() const
{
    return static_cast<std::size_t>(std::count_if(members.begin(), members.end(), [](const auto& member) {
        return member.ready;
    }));
}

RoomMember* RoomRules::Find(const std::string& playerId)
{
    const auto found = std::find_if(members.begin(), members.end(), [&](const auto& member) {
        return member.id == playerId;
    });
    return found == members.end() ? nullptr : &*found;
}

void RoomRules::Emit(Kind kind, const std::string& playerId, const std::string& reason)
{
    events.push_back({kind, phase, playerId, match ? match->generation : 0, reason});
}

std::vector<RoomEvent> RoomRules::ConsumeEvents()
{
    return std::exchange(events, {});
}

void RoomRules::Enter(RoomPhase next, std::optional<TimePoint> until)
{
    phase = next;
    deadline = until;
    Emit(Kind::PhaseChanged);
}

JoinResult RoomRules::Join(const std::string& playerId, const std::string& name, TimePoint now)
{
    Update(now);
    if (playerId.empty() || name.empty()) {
        return JoinResult::InvalidPlayer;
    }
    if (Find(playerId)) {
        return JoinResult::AlreadyJoined;
    }
    if (phase != RoomPhase::Waiting) {
        return JoinResult::MatchInProgress;
    }
    if (members.size() >= settings.maxPlayers) {
        return JoinResult::RoomFull;
    }
    RoomMember member;
    member.id = playerId;
    member.name = name;
    members.push_back(std::move(member));
    // One more player can raise the majority and stop a start that was already pending.
    ReviewReady(now);
    Emit(Kind::PlayerJoined, playerId);
    return JoinResult::Accepted;
}

bool RoomRules::Leave(const std::string& playerId, TimePoint now)
{
    Update(now);
    const auto* member = Find(playerId);
    if (!member) {
        return false;
    }
    const bool wasReady = member->ready;
    const bool hadVoted = !member->vote.empty();
    members.erase(members.begin() + (member - members.data()));
    Emit(Kind::PlayerLeft, playerId);

    switch (phase) {
    case RoomPhase::Waiting:
        // Losing someone who agreed to start asks the others to agree again.
        if (members.size() < minPlayers || (deadline && wasReady)) {
            const bool changed = ReadyCount() > 0;
            for (auto& other : members) {
                other.ready = false;
            }
            deadline.reset();
            if (changed) {
                Emit(Kind::ReadyChanged);
            }
        } else {
            ReviewReady(now);
        }
        break;
    case RoomPhase::Voting:
        if (members.size() < minPlayers || wasReady || hadVoted) {
            ReturnToWaiting();
        } else {
            ReviewVotes(now);
        }
        break;
    case RoomPhase::Loading:
    case RoomPhase::Countdown:
        // The roster has already been sent to the server and every client.
        Cancel("player_left");
        break;
    case RoomPhase::Playing:
        // The core ends the match by the rules of its mode while anyone remains.
        if (members.empty()) {
            Cancel("empty");
        }
        break;
    case RoomPhase::Ended:
        if (members.empty()) {
            ReturnToWaiting();
        }
        break;
    }
    return true;
}

bool RoomRules::SetReady(const std::string& playerId, bool ready, TimePoint now)
{
    Update(now);
    auto* member = Find(playerId);
    if (!member || phase != RoomPhase::Waiting || member->ready == ready ||
        (ready && members.size() < minPlayers)) {
        return false;
    }
    member->ready = ready;
    ReviewReady(now);
    Emit(Kind::ReadyChanged, playerId);
    return true;
}

void RoomRules::ReviewReady(TimePoint now)
{
    if (members.size() < minPlayers || ReadyCount() < RequiredReady()) {
        deadline.reset();
    } else if (!deadline) {
        // Further votes to start do not extend a pending start.
        deadline = now + settings.readyDelay;
    }
}

bool RoomRules::Vote(const std::string& playerId, const std::string& mode, TimePoint now)
{
    Update(now);
    auto* member = Find(playerId);
    if (!member || phase != RoomPhase::Voting || member->vote == mode ||
        std::find(settings.modes.begin(), settings.modes.end(), mode) == settings.modes.end()) {
        return false;
    }
    member->vote = mode;
    ReviewVotes(now);
    Emit(Kind::VoteChanged, playerId);
    return true;
}

void RoomRules::ReviewVotes(TimePoint now)
{
    const bool complete = std::all_of(members.begin(), members.end(), [](const auto& member) {
        return !member.vote.empty();
    });
    if (complete) {
        // Leave a moment to change a vote. Changing it does not extend the time again.
        deadline = std::min(*deadline, now + settings.votingFastFinish);
    }
}

std::string RoomRules::DrawMode()
{
    // Each vote is one ticket. Every mode gets one if nobody voted.
    std::vector<std::string> tickets;
    for (const auto& member : members) {
        if (!member.vote.empty()) {
            tickets.push_back(member.vote);
        }
    }
    if (tickets.empty()) {
        tickets = settings.modes;
    }
    return tickets[GameRandom::Below(random, static_cast<std::uint32_t>(tickets.size()))];
}

void RoomRules::PrepareMatch(TimePoint now)
{
    MatchPlan plan;
    plan.generation = ++lastGeneration;
    plan.matchId = settings.id + "-" + std::to_string(plan.generation);
    plan.mode = DrawMode();
    plan.seed = static_cast<std::uint32_t>(random());
    for (auto& member : members) {
        member.loaded = false;
        plan.players.push_back({member.id, member.name});
    }
    match = std::move(plan);
    serverLoaded = false;
    Enter(RoomPhase::Loading, now + settings.loadingLimit);
    Emit(Kind::MatchPrepared);
}

bool RoomRules::MatchActive(std::uint64_t generation) const
{
    return match && match->generation == generation &&
        (phase == RoomPhase::Loading || phase == RoomPhase::Countdown || phase == RoomPhase::Playing);
}

bool RoomRules::ServerLoaded(std::uint64_t generation, TimePoint now)
{
    Update(now);
    if (phase != RoomPhase::Loading || !MatchActive(generation) || serverLoaded) {
        return false;
    }
    serverLoaded = true;
    ReviewLoading(now);
    return true;
}

bool RoomRules::PlayerLoaded(const std::string& playerId, std::uint64_t generation, TimePoint now)
{
    Update(now);
    auto* member = Find(playerId);
    if (!member || phase != RoomPhase::Loading || !MatchActive(generation) || member->loaded) {
        return false;
    }
    member->loaded = true;
    ReviewLoading(now);
    return true;
}

void RoomRules::ReviewLoading(TimePoint now)
{
    const bool complete = serverLoaded && std::all_of(members.begin(), members.end(), [](const auto& member) {
        return member.loaded;
    });
    if (complete) {
        match->startAt = now + settings.countdownTime;
        Enter(RoomPhase::Countdown, match->startAt);
        Emit(Kind::MatchScheduled);
    }
}

bool RoomRules::FinishMatch(std::uint64_t generation, TimePoint now)
{
    Update(now);
    if (phase != RoomPhase::Playing || !MatchActive(generation)) {
        return false;
    }
    Enter(RoomPhase::Ended, now + settings.resultTime);
    return true;
}

bool RoomRules::CancelMatch(std::uint64_t generation, const std::string& reason, TimePoint now)
{
    Update(now);
    if (!MatchActive(generation)) {
        return false;
    }
    Cancel(reason);
    return true;
}

void RoomRules::Cancel(const std::string& reason)
{
    // Report the match before the phase. Clients drop it while its identity still matches.
    Emit(Kind::MatchCancelled, {}, reason);
    ReturnToWaiting();
}

void RoomRules::ReturnToWaiting()
{
    for (auto& member : members) {
        member.ready = member.loaded = false;
        member.vote.clear();
    }
    match.reset();
    serverLoaded = false;
    Enter(RoomPhase::Waiting, {});
}

void RoomRules::Update(TimePoint now)
{
    if (!deadline || now < *deadline) {
        return;
    }
    switch (phase) {
    case RoomPhase::Waiting:
        for (auto& member : members) {
            member.vote.clear();
        }
        Enter(RoomPhase::Voting, now + settings.votingTime);
        break;
    case RoomPhase::Voting:
        PrepareMatch(now);
        break;
    case RoomPhase::Loading:
        Cancel("loading_timeout");
        break;
    case RoomPhase::Countdown:
        // The match has no deadline here. Its rules decide the end and the server reports it.
        Enter(RoomPhase::Playing, {});
        break;
    case RoomPhase::Playing:
        break;
    case RoomPhase::Ended:
        ReturnToWaiting();
        break;
    }
}
}
