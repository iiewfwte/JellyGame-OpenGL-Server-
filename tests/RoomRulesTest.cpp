#include "RoomRules.h"

#include <algorithm>
#include <functional>
#include <iostream>
#include <set>
#include <stdexcept>

namespace {
using namespace JellyServer;
using namespace std::chrono_literals;
using Kind = RoomEvent::Kind;

const std::vector<std::string> allModes{"classic", "eat_battle", "survival", "color_paint"};

void Check(bool condition, const std::string& reason)
{
    if (!condition) {
        throw std::runtime_error(reason);
    }
}

RoomSettings Settings()
{
    RoomSettings settings;
    settings.id = "server-1";
    settings.modes = allModes;
    return settings;
}

// Drives a room with an explicit clock and keeps every event it reports.
struct Room {
    explicit Room(int players = 0, std::uint32_t seed = 1, const RoomSettings& settings = Settings())
        : rules(settings, seed)
    {
        for (int i = 1; i <= players; ++i) {
            const auto id = "p" + std::to_string(i);
            Check(rules.Join(id, "Player " + id, now) == JoinResult::Accepted, "Cannot join " + id);
        }
        rules.ConsumeEvents();
    }

    void After(std::chrono::milliseconds time)
    {
        now += time;
        rules.Update(now);
    }

    std::vector<Kind> Kinds()
    {
        std::vector<Kind> kinds;
        for (const auto& event : rules.ConsumeEvents()) {
            kinds.push_back(event.kind);
        }
        return kinds;
    }

    void ToVoting()
    {
        for (const auto& member : std::vector<RoomMember>(rules.Members())) {
            Check(rules.SetReady(member.id, true, now), "Ready rejected");
        }
        After(5s);
        Check(rules.Phase() == RoomPhase::Voting, "Voting did not start");
    }

    std::uint64_t ToLoading()
    {
        ToVoting();
        After(10s);
        Check(rules.Phase() == RoomPhase::Loading && rules.Match(), "Loading did not start");
        return rules.Match()->generation;
    }

    std::uint64_t ToCountdown()
    {
        const auto generation = ToLoading();
        Check(rules.ServerLoaded(generation, now), "Server load rejected");
        for (const auto& player : rules.Match()->players) {
            Check(rules.PlayerLoaded(player.id, generation, now), "Player load rejected");
        }
        Check(rules.Phase() == RoomPhase::Countdown, "Countdown did not start");
        return generation;
    }

    std::uint64_t ToPlaying()
    {
        const auto generation = ToCountdown();
        After(3400ms);
        Check(rules.Phase() == RoomPhase::Playing, "Match did not start");
        return generation;
    }

    void ToEnded()
    {
        const auto generation = ToPlaying();
        Check(rules.FinishMatch(generation, now) && rules.Phase() == RoomPhase::Ended, "Result rejected");
    }

    TimePoint now{};
    RoomRules rules;
};

void CheckReset(const Room& room, const std::string& reason)
{
    const auto& members = room.rules.Members();
    Check(room.rules.Phase() == RoomPhase::Waiting && !room.rules.Deadline() && !room.rules.Match() &&
        std::none_of(members.begin(), members.end(), [](const auto& member) {
            return member.ready || member.loaded || !member.vote.empty();
        }), reason);
}

void FullMatch()
{
    Room room;
    Check(room.rules.Join("a", "Ann", room.now) == JoinResult::Accepted &&
        room.rules.Join("b", "Bob", room.now) == JoinResult::Accepted && room.rules.Joinable(), "Join failed");
    Check(room.rules.SetReady("a", true, room.now) && !room.rules.Deadline(), "One of two started the room");
    Check(room.rules.SetReady("b", true, room.now) && room.rules.Deadline() == room.now + 5s, "Majority ignored");
    room.After(4999ms);
    Check(room.rules.Phase() == RoomPhase::Waiting, "Voting started early");
    room.After(1ms);
    Check(room.rules.Phase() == RoomPhase::Voting && !room.rules.Joinable() &&
        room.rules.Deadline() == room.now + 10s, "Voting did not start on time");
    Check(room.rules.Vote("a", "survival", room.now) && room.rules.Deadline() == room.now + 10s &&
        room.rules.Vote("b", "survival", room.now) && room.rules.Deadline() == room.now + 1500ms, "Wrong voting time");
    room.After(1500ms);

    const auto plan = room.rules.Match();
    Check(room.rules.Phase() == RoomPhase::Loading && plan && plan->mode == "survival" && plan->generation == 1 &&
        plan->matchId == "server-1-1" && !plan->startAt && plan->players.size() == 2 &&
        plan->players[0].id == "a" && plan->players[0].name == "Ann" && plan->players[1].id == "b", "Wrong match plan");
    Check(room.rules.PlayerLoaded("a", 1, room.now) && room.rules.ServerLoaded(1, room.now) &&
        room.rules.Phase() == RoomPhase::Loading, "Started before every player loaded");
    room.After(2s);
    Check(room.rules.PlayerLoaded("b", 1, room.now) && room.rules.Phase() == RoomPhase::Countdown &&
        room.rules.Match()->startAt == room.now + 3400ms, "Wrong start time");
    const auto startAt = *room.rules.Match()->startAt;
    // A delayed update must not move the start that was already announced.
    room.After(3700ms);
    Check(room.rules.Phase() == RoomPhase::Playing && room.rules.Match()->startAt == startAt, "Start time moved");
    room.After(1h);
    Check(room.rules.Phase() == RoomPhase::Playing && !room.rules.Deadline(), "Room ended the match by itself");
    Check(room.rules.FinishMatch(1, room.now) && room.rules.Phase() == RoomPhase::Ended && room.rules.Match(),
        "Result rejected");
    room.After(5s);
    CheckReset(room, "Room kept state after a match");

    Check(room.Kinds() == std::vector<Kind>{Kind::PlayerJoined, Kind::PlayerJoined, Kind::ReadyChanged,
        Kind::ReadyChanged, Kind::PhaseChanged, Kind::VoteChanged, Kind::VoteChanged, Kind::PhaseChanged,
        Kind::MatchPrepared, Kind::PhaseChanged, Kind::MatchScheduled, Kind::PhaseChanged, Kind::PhaseChanged,
        Kind::PhaseChanged}, "Unexpected event order");
    Check(room.rules.ConsumeEvents().empty(), "Events repeated");

    Check(room.ToPlaying() == 2 && room.rules.Match()->matchId == "server-1-2", "Rematch reused an identity");
}

void Joining()
{
    Room room(3);
    Check(room.rules.Join("", "Name", room.now) == JoinResult::InvalidPlayer &&
        room.rules.Join("x", "", room.now) == JoinResult::InvalidPlayer &&
        room.rules.Join("p1", "Again", room.now) == JoinResult::AlreadyJoined, "Invalid player accepted");
    Check(room.rules.Join("p4", "Four", room.now) == JoinResult::Accepted && !room.rules.Joinable() &&
        room.rules.Join("p5", "Five", room.now) == JoinResult::RoomFull, "Room limit ignored");
    Check(room.rules.Leave("p4", room.now) && !room.rules.Leave("p4", room.now) && room.rules.Joinable(), "Leave failed");

    using Advance = std::function<void(Room&)>;
    const std::vector<std::pair<RoomPhase, Advance>> closed{
        {RoomPhase::Voting, [](Room& r) { r.ToVoting(); }},
        {RoomPhase::Loading, [](Room& r) { r.ToLoading(); }},
        {RoomPhase::Countdown, [](Room& r) { r.ToCountdown(); }},
        {RoomPhase::Playing, [](Room& r) { r.ToPlaying(); }},
        {RoomPhase::Ended, [](Room& r) { r.ToEnded(); }}};
    for (const auto& [phase, advance] : closed) {
        Room busy(2);
        advance(busy);
        Check(busy.rules.Phase() == phase && !busy.rules.Joinable() &&
            busy.rules.Join("late", "Late", busy.now) == JoinResult::MatchInProgress,
            std::string("Joined during ") + PhaseName(phase));
    }
}

void Ready()
{
    Room alone(1);
    Check(!alone.rules.SetReady("p1", true, alone.now) && !alone.rules.SetReady("nobody", true, alone.now),
        "Ready accepted without an opponent");

    auto settings = Settings();
    settings.maxPlayers = 8;
    for (const auto& [players, required] : std::vector<std::pair<int, std::size_t>>{
            {1, 2}, {2, 2}, {3, 2}, {4, 3}, {5, 3}, {8, 5}}) {
        Check(Room(players, 1, settings).rules.RequiredReady() == required, "Wrong majority");
    }

    Room room(3);
    room.rules.SetReady("p1", true, room.now);
    room.rules.SetReady("p2", true, room.now);
    const auto pending = room.rules.Deadline();
    room.After(1s);
    Check(pending && room.rules.SetReady("p3", true, room.now) && room.rules.Deadline() == pending &&
        !room.rules.SetReady("p3", true, room.now), "A repeated vote moved the start");
    room.rules.SetReady("p3", false, room.now);
    Check(room.rules.Deadline() == pending && room.rules.SetReady("p2", false, room.now) && !room.rules.Deadline(),
        "Losing the majority kept the start");
    room.After(1h);
    Check(room.rules.Phase() == RoomPhase::Waiting, "Cancelled start continued");

    // Two of three are enough, two of four are not.
    room.rules.SetReady("p2", true, room.now);
    Check(room.rules.Deadline() && room.rules.Join("p4", "Four", room.now) == JoinResult::Accepted &&
        !room.rules.Deadline(), "New player did not raise the majority");
    // Someone who had not agreed leaves, so the remaining votes are a majority again.
    Check(room.rules.Leave("p4", room.now) && room.rules.Deadline() == room.now + 5s, "Majority was not restored");
    room.Kinds();
    // Someone who had agreed leaves, so the others are asked again.
    Check(room.rules.Leave("p2", room.now), "Leave failed");
    CheckReset(room, "Departure kept old ready votes");
    Check(room.Kinds() == std::vector<Kind>{Kind::PlayerLeft, Kind::ReadyChanged}, "Clients kept old ready votes");
}

void Voting()
{
    Room room(2);
    Check(!room.rules.Vote("p1", "classic", room.now), "Voted before voting");
    room.ToVoting();
    Check(!room.rules.Vote("p1", "unknown", room.now) && !room.rules.Vote("p1", "", room.now) &&
        !room.rules.Vote("nobody", "classic", room.now) && !room.rules.SetReady("p1", false, room.now), "Invalid vote");
    Check(room.rules.Vote("p1", "classic", room.now) && !room.rules.Vote("p1", "classic", room.now) &&
        room.rules.Vote("p2", "classic", room.now), "Vote rejected");
    room.After(1s);
    Check(room.rules.Vote("p1", "survival", room.now) && room.rules.Vote("p2", "survival", room.now) &&
        room.rules.Deadline() == room.now + 500ms, "Changing a vote extended the time");
    // The deadline is applied before a vote that arrives late.
    room.now += 500ms;
    Check(!room.rules.Vote("p1", "color_paint", room.now) && room.rules.Match()->mode == "survival", "Late vote counted");

    Room late(2);
    late.ToVoting();
    late.After(9900ms);
    late.rules.Vote("p1", "classic", late.now);
    late.rules.Vote("p2", "classic", late.now);
    Check(late.rules.Deadline() == late.now + 100ms, "Complete vote extended the limit");

    std::set<std::string> split, open;
    for (std::uint32_t seed = 0; seed < 64; ++seed) {
        Room votes(2, seed), same(2, seed), silent(2, seed);
        for (auto* each : {&votes, &same}) {
            each->ToVoting();
            each->rules.Vote("p1", "classic", each->now);
            each->rules.Vote("p2", "eat_battle", each->now);
            each->After(2s);
        }
        const auto& plan = *votes.rules.Match();
        Check(plan.mode == same.rules.Match()->mode && plan.seed == same.rules.Match()->seed, "Draw is not reproducible");
        split.insert(plan.mode);
        silent.ToLoading();
        open.insert(silent.rules.Match()->mode);
    }
    Check(split == std::set<std::string>{"classic", "eat_battle"}, "Draw ignored a vote or added a mode");
    Check(open == std::set<std::string>(allModes.begin(), allModes.end()), "Draw without votes skipped a mode");
}

void Departures()
{
    Room voting(4);
    for (const auto* id : {"p1", "p2", "p3"}) {
        voting.rules.SetReady(id, true, voting.now);
    }
    voting.After(5s);
    voting.rules.Vote("p1", "classic", voting.now);
    Check(voting.rules.Leave("p4", voting.now) && voting.rules.Phase() == RoomPhase::Voting,
        "An uninvolved player stopped the vote");
    voting.rules.Leave("p1", voting.now);
    CheckReset(voting, "Vote continued without a voter");

    for (const bool countdown : {false, true}) {
        Room room(3);
        const auto generation = countdown ? room.ToCountdown() : room.ToLoading();
        room.rules.ConsumeEvents();
        room.rules.Leave("p3", room.now);
        CheckReset(room, "Match continued with a changed roster");
        const auto events = room.rules.ConsumeEvents();
        Check(events.size() == 3 && events[0].kind == Kind::PlayerLeft && events[0].playerId == "p3" &&
            events[0].generation == generation && events[1].kind == Kind::MatchCancelled &&
            events[1].generation == generation && events[1].reason == "player_left" &&
            events[2].kind == Kind::PhaseChanged && events[2].phase == RoomPhase::Waiting, "Wrong cancellation");
        room.After(1h);
        Check(room.rules.Phase() == RoomPhase::Waiting && room.ToLoading() == generation + 1, "Room did not recover");
    }

    Room playing(3);
    const auto generation = playing.ToPlaying();
    playing.rules.ConsumeEvents();
    playing.rules.Leave("p1", playing.now);
    playing.rules.Leave("p2", playing.now);
    Check(playing.rules.Phase() == RoomPhase::Playing && playing.rules.Match()->players.size() == 3 &&
        playing.Kinds() == std::vector<Kind>{Kind::PlayerLeft, Kind::PlayerLeft}, "Room ended a match the core decides");
    playing.rules.Leave("p3", playing.now);
    CheckReset(playing, "Empty room kept playing");
    Check(playing.Kinds() == std::vector<Kind>{Kind::PlayerLeft, Kind::MatchCancelled, Kind::PhaseChanged} &&
        !playing.rules.FinishMatch(generation, playing.now), "Empty match was not cancelled");

    Room ended(2);
    ended.ToEnded();
    ended.rules.ConsumeEvents();
    ended.rules.Leave("p1", ended.now);
    Check(ended.rules.Phase() == RoomPhase::Ended, "Departure hid the result");
    ended.rules.Leave("p2", ended.now);
    CheckReset(ended, "Empty room kept a result");
    Check(ended.Kinds() == std::vector<Kind>{Kind::PlayerLeft, Kind::PlayerLeft, Kind::PhaseChanged},
        "Finished match was cancelled");
}

void Failures()
{
    Room slow(2);
    const auto first = slow.ToLoading();
    slow.rules.ServerLoaded(first, slow.now);
    slow.rules.PlayerLoaded("p1", first, slow.now);
    slow.rules.ConsumeEvents();
    slow.After(45s);
    CheckReset(slow, "Loading had no limit");
    const auto events = slow.rules.ConsumeEvents();
    Check(events.size() == 2 && events[0].kind == Kind::MatchCancelled && events[0].reason == "loading_timeout",
        "Wrong loading failure");

    const auto second = slow.ToLoading();
    Check(second == first + 1 && !slow.rules.ServerLoaded(first, slow.now) &&
        !slow.rules.PlayerLoaded("p1", first, slow.now) && !slow.rules.CancelMatch(first, "old", slow.now) &&
        !slow.rules.PlayerLoaded("nobody", second, slow.now) && !slow.rules.FinishMatch(second, slow.now),
        "Accepted a report for another match or phase");
    Check(slow.rules.ServerLoaded(second, slow.now) && !slow.rules.ServerLoaded(second, slow.now) &&
        slow.rules.PlayerLoaded("p1", second, slow.now) && !slow.rules.PlayerLoaded("p1", second, slow.now) &&
        slow.rules.Phase() == RoomPhase::Loading, "Repeated load counted twice");
    Check(slow.rules.CancelMatch(second, "world_failed", slow.now) &&
        !slow.rules.CancelMatch(second, "world_failed", slow.now), "Load failure ignored");
    CheckReset(slow, "Failed load kept the match");

    Room crash(2);
    const auto generation = crash.ToPlaying();
    Check(!crash.rules.FinishMatch(generation + 1, crash.now) && crash.rules.CancelMatch(generation, "crash", crash.now) &&
        !crash.rules.FinishMatch(generation, crash.now), "Result registered after a crash");
    CheckReset(crash, "Crash kept the match");

    Room done(2);
    const auto finished = done.ToPlaying();
    Check(done.rules.FinishMatch(finished, done.now) && !done.rules.FinishMatch(finished, done.now) &&
        !done.rules.CancelMatch(finished, "late", done.now) && done.rules.Phase() == RoomPhase::Ended,
        "Finished match changed");

    std::vector<RoomSettings> invalid(4, Settings());
    invalid[0].id.clear();
    invalid[1].modes.clear();
    invalid[2].maxPlayers = 1;
    invalid[3].votingTime = -1ms;
    for (const auto& settings : invalid) {
        bool rejected = false;
        try {
            RoomRules rules(settings, 0);
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        Check(rejected, "Invalid settings accepted");
    }
}

// Random calls must never reach a state the server or a client cannot handle.
void RandomCalls()
{
    std::mt19937 random(20261223);
    Room room;
    std::set<RoomPhase> visited;
    std::uint64_t matches = 0, finished = 0, cancelled = 0;
    std::optional<std::uint64_t> open;
    for (int step = 0; step < 200000; ++step) {
        const auto id = "p" + std::to_string(random() % 6);
        const auto generation = room.rules.Match() ? room.rules.Match()->generation - (random() % 8 == 0) : 1;
        room.now += std::chrono::milliseconds(random() % 400);
        const auto action = random() % 40;
        if (action < 4) {
            room.rules.Join(id, id, room.now);
        } else if (action < 5) {
            room.rules.Leave(id, room.now);
        } else if (action < 15) {
            room.rules.SetReady(id, random() % 8 != 0, room.now);
        } else if (action < 20) {
            room.rules.Vote(id, allModes[random() % 4], room.now);
        } else if (action < 30) {
            room.rules.PlayerLoaded(id, generation, room.now);
        } else if (action < 36) {
            room.rules.ServerLoaded(generation, room.now);
        } else if (action < 37) {
            room.rules.FinishMatch(generation, room.now);
        } else if (action < 38 && random() % 8 == 0) {
            room.rules.CancelMatch(generation, "test", room.now);
        } else {
            room.rules.Update(room.now);
        }

        const auto phase = room.rules.Phase();
        const auto& members = room.rules.Members();
        visited.insert(phase);
        const bool hasMatch = phase != RoomPhase::Waiting && phase != RoomPhase::Voting;
        Check(members.size() <= 4 && hasMatch == room.rules.Match().has_value(), "Match does not belong to the phase");
        Check(phase == RoomPhase::Waiting || !members.empty(), "Empty room is active");
        Check((phase != RoomPhase::Voting && phase != RoomPhase::Loading && phase != RoomPhase::Countdown) ||
            members.size() >= RoomRules::minPlayers, "Match prepared without an opponent");
        const bool pending = members.size() >= RoomRules::minPlayers &&
            room.rules.ReadyCount() >= room.rules.RequiredReady();
        Check(phase == RoomPhase::Waiting ? room.rules.Deadline().has_value() == pending :
            room.rules.Deadline().has_value() == (phase != RoomPhase::Playing), "Phase can wait forever");

        for (const auto& event : room.rules.ConsumeEvents()) {
            if (event.kind == Kind::MatchPrepared) {
                Check(!open && event.generation == ++matches, "Matches overlap or repeat");
                open = event.generation;
            } else if (event.kind == Kind::MatchCancelled ||
                (event.kind == Kind::PhaseChanged && event.phase == RoomPhase::Ended)) {
                Check(open && *open == event.generation, "Match closed twice");
                ++(event.kind == Kind::MatchCancelled ? cancelled : finished);
                open.reset();
            }
        }
    }
    Check(visited.size() == 6 && finished > 20 && cancelled > 20, "Random calls missed a phase");
    Check(matches == finished + cancelled + open.has_value(), "A match was never closed");
    std::cout << "random calls: matches " << matches << ", finished " << finished << ", cancelled " << cancelled << '\n';
}
}

int main()
{
    try {
        FullMatch();
        Joining();
        Ready();
        Voting();
        Departures();
        Failures();
        RandomCalls();
        std::cout << "Room rules passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
