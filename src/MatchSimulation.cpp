#include "MatchSimulation.h"

#include "GameRandom.h"

#include <stdexcept>

namespace JellyServer {
using namespace JellyCore;
using namespace std::chrono_literals;

namespace {
constexpr auto stateInterval = 50ms;
constexpr auto inputLifetime = 300ms;
// Catch up after a short delay. After a longer one, continue from now so that a paused
// process does not run the missing part of the match at full speed.
constexpr auto maxDelay = 500ms;

double LimitSeconds(const std::string& mode)
{
    if (mode == "survival") {
        return 240;
    }
    return mode == "color_paint" ? 90 : 150;
}
}

MatchConfig MakeConfig(const MatchPlan& plan, double fixedSeconds)
{
    MatchConfig config;
    config.matchId = plan.matchId;
    config.mapVersion = "stage9";
    config.rulesVersion = plan.mode + "-1";
    config.mode = plan.mode;
    config.seed = plan.seed;
    config.limitSeconds = LimitSeconds(plan.mode);
    config.fixedSeconds = fixedSeconds;
    // The same goal single play draws from this seed.
    std::mt19937 random(plan.seed);
    config.goal.color = static_cast<StageTwo::ColorType>(GameRandom::Below(random, 6));
    config.goal.level = static_cast<int>(GameRandom::Below(random, 2)) + 4;
    return config;
}

MatchSimulation::MatchSimulation(const StageAsset::ContentSource& content, const MatchConfig& config,
    const std::vector<MatchPlan::Player>& players)
    : period(std::chrono::duration_cast<std::chrono::steady_clock::duration>(
          std::chrono::duration<double>(config.fixedSeconds)))
{
    core.Initialize(content, config);
    if (players.empty() || period <= period.zero()) {
        throw std::invalid_argument("Invalid match setup");
    }
    for (const auto& player : players) {
        if (!core.AddPlayer(player.id, player.name)) {
            throw std::runtime_error("Player initialization failed");
        }
    }
}

void MatchSimulation::Start(TimePoint startAt)
{
    if (!start) {
        start = startAt;
    }
}

std::optional<TimePoint> MatchSimulation::NextTime() const
{
    if (finished || !start) {
        return {};
    }
    return started ? nextStep : *start;
}

bool MatchSimulation::Submit(const std::string& playerId, const PlayerInput& input, TimePoint received, TimePoint now)
{
    // The core checks the match, the sequence and the ranges, and rejects input before the start.
    if (now - received >= inputLifetime || !core.SubmitInput(playerId, input)) {
        return false;
    }
    movementUntil[playerId] = received + inputLifetime;
    return true;
}

bool MatchSimulation::RemovePlayer(const std::string& playerId)
{
    movementUntil.erase(playerId);
    return core.RemovePlayer(playerId);
}

void MatchSimulation::ExpireInput(TimePoint now)
{
    // A client that stopped sending must not keep walking.
    for (auto it = movementUntil.begin(); it != movementUntil.end();) {
        if (now >= it->second) {
            core.ExpireMovement(it->first);
            it = movementUntil.erase(it);
        } else {
            ++it;
        }
    }
}

void MatchSimulation::Advance(TimePoint now, const Emit& emit)
{
    if (finished || !start || now < *start) {
        return;
    }
    if (!started) {
        if (!core.StartMatch()) {
            throw std::runtime_error("Match cannot start");
        }
        started = true;
        nextStep = *start + period;
        nextState = *start + stateInterval;
        Publish(true, emit);
    }
    if (core.IsEnded()) {
        // The last departure ended the match between two steps.
        Publish(true, emit);
        return;
    }
    if (now - nextStep > maxDelay) {
        const auto missing = (now - nextStep) / period;
        skipped += static_cast<Counter>(missing);
        nextStep += missing * period;
        nextState += missing * period;
    }
    while (!finished && now >= nextStep) {
        ExpireInput(now);
        core.FixedUpdate();
        const auto time = nextStep;
        nextStep += period;
        // While catching up, only the newest state is worth sending.
        const bool publish = time >= nextState && now < nextStep;
        if (publish) {
            nextState += ((time - nextState) / stateInterval + 1) * stateInterval;
        }
        Publish(publish || core.IsEnded(), emit);
    }
}

void MatchSimulation::Publish(bool state, const Emit& emit)
{
    if (state) {
        emit(Encode(core.GetSnapshot()));
    }
    for (const auto& event : core.ConsumeEvents()) {
        emit(Encode(event));
    }
    if (core.IsEnded()) {
        emit(Encode(core.EndMatch()));
        finished = true;
    }
}
}
