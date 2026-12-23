#include "HeadlessMatch.h"
#include "MatchRunner.h"

#include <algorithm>
#include <array>
#include <iostream>
#include <memory>

namespace {
using namespace JellyCore;
using namespace JellyServer;
using namespace std::chrono_literals;
using Kind = MatchOutput::Kind;
using Players = std::vector<MatchPlan::Player>;

const std::array<std::string, 4> allModes{"classic", "eat_battle", "survival", "color_paint"};
const Players twoPlayers{{"p1", "Blue"}, {"p2", "Red"}};

void Check(bool condition, const std::string& reason)
{
    if (!condition) {
        throw std::runtime_error(reason);
    }
}

// What one match reported, by message type.
struct Record {
    void Add(const Json& message)
    {
        Check(!result, "Message after the result");
        const auto& type = message.at("type");
        if (type == "world_snapshot") {
            const Counter tick = message.at("tick");
            // A departure can end the match between two steps. Clients accept the last tick
            // again only when it carries the result.
            Check(states.empty() || tick > states.rbegin()->first ||
                (tick == states.rbegin()->first && message.contains("result")), "State ticks went back");
            states[tick] = message;
        } else if (type == "game_event") {
            events.push_back(message);
        } else {
            Check(type == "match_result", "Unexpected message");
            result = message;
        }
    }

    const Json& Player(const std::string& id) const
    {
        const auto& players = states.rbegin()->second.at("players");
        const auto found = std::find_if(players.begin(), players.end(), [&](const auto& player) {
            return player.at("id") == id;
        });
        Check(found != players.end(), "Missing player " + id);
        return *found;
    }

    std::map<Counter, Json> states;
    std::vector<Json> events;
    std::optional<Json> result;
};

Record ReplayHeadless(const StageAsset::ContentSource& content, const Json& recording)
{
    Record record;
    Headless::Replay(content, recording, [&](const Json& message) {
        record.Add(message);
    });
    return record;
}

// The headless replay reports every tick. A live match reports a part of the same states.
void Same(const Record& live, const Record& reference, const std::string& name)
{
    for (const auto& [tick, state] : live.states) {
        Check(reference.states.count(tick) && reference.states.at(tick) == state,
            name + " differs at tick " + std::to_string(tick));
    }
    Check(live.events == reference.events, name + " events differ");
    Check(live.result && live.result == reference.result, name + " result differs");
}

std::chrono::steady_clock::duration Period(const MatchConfig& config)
{
    return std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double>(config.fixedSeconds));
}

Json WithMode(Json recording, const std::string& mode)
{
    recording["config"].update({{"mode", mode}, {"rulesVersion", mode + "-1"}});
    return recording;
}

void SameAsHeadless(const StageAsset::ContentSource& content, const Json& source)
{
    for (const auto& mode : allModes) {
        const auto recording = WithMode(source, mode);
        const auto config = ReadConfig(recording.at("config"));
        const TimePoint start{1h};
        MatchSimulation match(content, config, twoPlayers);
        Record live;
        const auto emit = [&](const Json& message) {
            live.Add(message);
        };
        match.Advance(start, emit);
        Check(live.states.empty() && !match.NextTime(), "Started without a time");
        match.Start(start);
        match.Start(start + 1h);
        match.Advance(start - 1ns, emit);
        Check(live.states.empty() && match.NextTime() == start, "Started early or moved its start");
        match.Advance(start, emit);
        Check(live.states.size() == 1 && live.states.count(0), "Missing first state");
        for (const auto& step : recording.at("steps")) {
            const auto due = start + step.at("tick").get<Counter>() * Period(config);
            while (*match.NextTime() < due) {
                match.Advance(*match.NextTime(), emit);
            }
            for (const auto& index : step.at("inputIndices")) {
                const auto& packet = recording.at("inputs").at(index.get<std::size_t>());
                match.Submit(packet.at("senderId"), ReadInput(packet), due - 1ns, due - 1ns);
            }
            match.Advance(due, emit);
        }
        while (!match.Finished()) {
            match.Advance(*match.NextTime(), emit);
        }
        Check(live.states.size() >= 18 && live.states.size() <= 22 && !match.NextTime(), "Wrong state interval");
        Same(live, ReplayHeadless(content, recording), mode);
        std::cout << mode << ": states " << live.states.size() << ", events " << live.events.size() << '\n';
    }
}

struct Local {
    Local(const StageAsset::ContentSource& content, const Json& source, const std::string& mode, double seconds)
        : config(ReadConfig(WithMode(source, mode).at("config"))), match(content, Limit(seconds), twoPlayers)
    {
        match.Start(now);
        After(0ms);
    }

    const MatchConfig& Limit(double seconds)
    {
        config.limitSeconds = seconds;
        return config;
    }

    void After(std::chrono::milliseconds time)
    {
        // Wake at every step, as the runner does.
        const auto until = now + time;
        while (match.NextTime() && *match.NextTime() <= until) {
            match.Advance(*match.NextTime(), [this](const Json& message) { record.Add(message); });
        }
        now = until;
    }

    bool Move(const std::string& id, Counter sequence, glm::vec2 axes, std::chrono::milliseconds age = 0ms)
    {
        return match.Submit(id, {config.matchId, sequence, 0, axes, false}, now - age, now);
    }

    Json Position(const std::string& id) const { return record.Player(id).at("position"); }

    MatchConfig config;
    MatchSimulation match;
    TimePoint now{1h};
    Record record;
};

void InputAndTime(const StageAsset::ContentSource& content, const Json& source)
{
    Local match(content, source, "classic", 30);
    match.After(1s);
    const auto resting = match.Position("p1");
    Check(!match.Move("p1", 1, {1, 0}, 300ms) && !match.Move("nobody", 1, {1, 0}) && !match.Move("p1", 1, {2, 0}) &&
        match.Move("p1", 1, {1, 0}) && !match.Move("p1", 1, {1, 0}), "Invalid input accepted");
    match.After(200ms);
    const auto moving = match.Position("p1");
    Check(moving != resting && match.record.Player("p1").at("lastSequence") == 1 &&
        match.record.Player("p2").at("lastSequence") == 0, "Input did not move its player");
    // Without newer input the player stops after 300 ms and stays there.
    match.After(2s);
    const auto stopped = match.Position("p1");
    match.After(1s);
    Check(stopped != moving && match.Position("p1") == stopped, "Player kept moving without input");

    // A short delay is caught up in one state, a long one is skipped.
    const auto before = match.record.states.rbegin()->first;
    const auto count = match.record.states.size();
    const auto emit = [&](const Json& message) {
        match.record.Add(message);
    };
    match.now += 400ms;
    match.match.Advance(match.now, emit);
    const auto caught = match.record.states.rbegin()->first;
    Check(match.record.states.size() == count + 1 && caught >= before + 19 && caught <= before + 23 &&
        !match.match.SkippedSteps(), "Short delay was not caught up");
    match.now += 10s;
    match.match.Advance(match.now, emit);
    match.After(100ms);
    Check(match.record.states.rbegin()->first <= caught + 8 && match.match.SkippedSteps() > 480 &&
        *match.match.NextTime() > match.now, "Long delay ran at full speed");
}

void Leaving(const StageAsset::ContentSource& content, const Json& source)
{
    Local classic(content, source, "classic", 30);
    classic.After(500ms);
    Check(classic.match.RemovePlayer("p2") && !classic.match.RemovePlayer("p2"), "Departure rejected");
    classic.After(500ms);
    Check(!classic.match.Finished() && classic.record.states.rbegin()->second.at("players").size() == 1 &&
        classic.Move("p1", 1, {0, 1}) && !classic.Move("p2", 1, {0, 1}), "Departure stopped the other player");
    classic.match.RemovePlayer("p1");
    classic.After(100ms);
    Check(classic.match.Finished() && classic.record.result, "Empty match kept running");

    Local survival(content, source, "survival", 30);
    survival.After(500ms);
    survival.match.RemovePlayer("p1");
    survival.After(100ms);
    Check(survival.match.Finished() && survival.record.result->at("reason") == "last_survivor" &&
        survival.record.result->at("winnerId") == "p2" &&
        survival.record.states.rbegin()->second.at("result").at("winnerId") == "p2", "Last survivor did not win");
}

void Settings()
{
    MatchPlan plan;
    plan.matchId = "server-1-1";
    std::set<int> colors, levels;
    for (const auto& [mode, seconds] : std::map<std::string, double>{
            {"classic", 150}, {"eat_battle", 150}, {"survival", 240}, {"color_paint", 90}}) {
        for (plan.seed = 0; plan.seed < 64; ++plan.seed) {
            plan.mode = mode;
            const auto config = MakeConfig(plan, 0.02);
            // The client reads this message and accepts only a matching map and rules version.
            const auto read = ReadConfig(Encode(config));
            Check(read.matchId == plan.matchId && read.mode == mode && read.seed == plan.seed &&
                read.limitSeconds == seconds && read.fixedSeconds == 0.02 && read.mapVersion == "stage9" &&
                read.rulesVersion == mode + "-1", "Wrong match settings");
            StageTwo::Session single({}, plan.seed);
            Check(single.GetState().targetType == config.goal.color && single.GetState().targetLevel == config.goal.level,
                "Goal differs from single play");
            colors.insert(static_cast<int>(config.goal.color));
            levels.insert(config.goal.level);
        }
    }
    Check(colors.size() == 6 && levels == std::set<int>{4, 5}, "Goals are not varied");
}

struct Running {
    Running(const StageAsset::ContentSource& content, MatchConfig settings)
        : config(std::move(settings)), created(std::chrono::steady_clock::now()),
          runner(std::make_unique<MatchRunner>(content, config, twoPlayers))
    {
    }

    void Poll()
    {
        for (auto& output : runner->Poll()) {
            Check(!failed, "Output after a failure");
            const auto now = std::chrono::steady_clock::now();
            if (output.kind == Kind::Loaded) {
                Check(!loaded, "Loaded twice");
                loaded = true;
                loadTime = now - created;
            } else if (output.kind == Kind::Failed) {
                failed = true;
                error = output.error;
            } else {
                Check(loaded, "Message before loading");
                if (output.message.at("type") == "world_snapshot") {
                    if (lastState) {
                        longestGap = std::max(longestGap, now - *lastState);
                    }
                    lastState = now;
                }
                record.Add(output.message);
            }
        }
    }

    MatchConfig config;
    TimePoint created;
    std::unique_ptr<MatchRunner> runner;
    Record record;
    bool loaded = false, failed = false;
    std::string error;
    std::optional<TimePoint> lastState;
    std::chrono::steady_clock::duration loadTime{}, longestGap{};
};

void Until(std::vector<std::unique_ptr<Running>>& matches, const std::function<bool(const Running&)>& done)
{
    const auto limit = std::chrono::steady_clock::now() + 20s;
    while (!std::all_of(matches.begin(), matches.end(), [&](const auto& match) { return done(*match); })) {
        Check(std::chrono::steady_clock::now() < limit, "Match thread timed out");
        for (auto& match : matches) {
            match->Poll();
        }
        std::this_thread::sleep_for(1ms);
    }
}

auto Milliseconds(std::chrono::steady_clock::duration time)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(time).count();
}

// Every mode at once, twice, against worlds that ran alone. A shared static would show up here.
void Concurrent(const StageAsset::ContentSource& content, const Json& source)
{
    std::vector<std::unique_ptr<Running>> matches;
    std::vector<Json> recordings;
    for (int i = 0; i < 8; ++i) {
        auto recording = WithMode(source, allModes[i % 4]);
        const auto id = "server-" + std::to_string(i) + "-1";
        recording["inputs"] = recording["steps"] = Json::array();
        recording["config"].update({{"matchId", id}, {"seed", 100 + i}, {"limitSeconds", 2}});
        matches.push_back(std::make_unique<Running>(content, ReadConfig(recording.at("config"))));
        recordings.push_back(std::move(recording));
    }
    Until(matches, [](const Running& match) { return match.loaded; });
    std::this_thread::sleep_for(50ms);
    const auto start = std::chrono::steady_clock::now() + 100ms;
    for (auto& match : matches) {
        match->Poll();
        Check(match->record.states.empty(), "Match started without the server");
        match->runner->Start(start);
    }
    Until(matches, [](const Running& match) { return match.record.result.has_value(); });
    Check(std::chrono::steady_clock::now() - start >= 1900ms, "Match ran faster than real time");
    std::chrono::steady_clock::duration load{}, gap{};
    for (std::size_t i = 0; i < matches.size(); ++i) {
        Same(matches[i]->record, ReplayHeadless(content, recordings[i]), "Concurrent " + matches[i]->config.mode);
        load = std::max(load, matches[i]->loadTime);
        gap = std::max(gap, matches[i]->longestGap);
    }
    std::cout << "8 concurrent matches: longest load " << Milliseconds(load) << " ms, longest state gap "
              << Milliseconds(gap) << " ms\n";
}

// Two clients steer one match from another thread, as the sockets will.
void Clients(const StageAsset::ContentSource& content, const Json& source)
{
    auto config = ReadConfig(source.at("config"));
    config.limitSeconds = 60;
    std::vector<std::unique_ptr<Running>> matches;
    matches.push_back(std::make_unique<Running>(content, config));
    auto& match = *matches.front();
    Until(matches, [](const Running& running) { return running.loaded; });
    match.runner->Submit("p1", {config.matchId, 1, 0, {1, 0}, false}, std::chrono::steady_clock::now());
    match.runner->Start(std::chrono::steady_clock::now());
    Until(matches, [](const Running& running) { return !running.record.states.empty(); });
    const auto first = match.record.Player("p1").at("position"), second = match.record.Player("p2").at("position");
    for (Counter sequence = 2; sequence < 40; ++sequence) {
        const auto now = std::chrono::steady_clock::now();
        match.runner->Submit("p1", {config.matchId, sequence, 0, {1, 0}, false}, now);
        match.runner->Submit("p2", {config.matchId, sequence, 1, {0, -1}, sequence == 10}, now);
        match.runner->Submit("p2", {"other-match", 1000, 0, {0, 1}, false}, now);
        std::this_thread::sleep_for(10ms);
    }
    Until(matches, [](const Running& running) {
        return running.record.Player("p1").at("lastSequence") == 39 && running.record.Player("p2").at("lastSequence") == 39;
    });
    Check(match.record.Player("p1").at("position") != first && match.record.Player("p2").at("position") != second &&
        match.record.Player("p2").at("lastJumpId") == 1, "Input from the clients was lost");
    match.runner->RemovePlayer("p1");
    match.runner->RemovePlayer("p2");
    Until(matches, [](const Running& running) { return running.record.result.has_value(); });
}

void Stopping(const StageAsset::ContentSource& content, const Json& source)
{
    auto config = ReadConfig(source.at("config"));
    config.limitSeconds = 60;
    const auto measure = [](std::unique_ptr<MatchRunner>& runner) {
        const auto begin = std::chrono::steady_clock::now();
        runner.reset();
        return std::chrono::steady_clock::now() - begin;
    };
    auto loading = std::make_unique<MatchRunner>(content, config, twoPlayers);
    const auto whileLoading = measure(loading);

    std::vector<std::unique_ptr<Running>> matches;
    matches.push_back(std::make_unique<Running>(content, config));
    matches.push_back(std::make_unique<Running>(content, config));
    Until(matches, [](const Running& match) { return match.loaded; });
    Check(measure(matches[0]->runner) < 500ms, "Waiting match did not stop");
    matches.erase(matches.begin());
    matches[0]->runner->Start(std::chrono::steady_clock::now());
    // Nobody reads for a while. Old states are dropped and the match goes on.
    std::this_thread::sleep_for(1s);
    matches[0]->Poll();
    Check(matches[0]->record.states.size() == 8 && matches[0]->record.states.rbegin()->first > 30, "Unread states piled up");
    Check(measure(matches[0]->runner) < 500ms, "Running match did not stop");

    matches.clear();
    const StageAsset::ContentSource broken([](const auto&) -> std::unique_ptr<std::istream> { return {}; });
    matches.push_back(std::make_unique<Running>(broken, config));
    Until(matches, [](const Running& match) { return match.failed; });
    Check(!matches[0]->loaded && !matches[0]->error.empty(), "Missing map was not reported");
    std::cout << "stop while loading: " << Milliseconds(whileLoading) << " ms\n";
}
}

int main(int argc, char** argv)
{
    try {
        Check(argc == 3, "Expected content and fixtures");
        const StageAsset::ContentSource content(std::filesystem::u8path(argv[1]));
        const auto source = StageAsset::ContentSource(std::filesystem::u8path(argv[2])).ReadJson("headless-replay.json");
        Settings();
        SameAsHeadless(content, source);
        InputAndTime(content, source);
        Leaving(content, source);
        Concurrent(content, source);
        Clients(content, source);
        Stopping(content, source);
        std::cout << "Match runner passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
