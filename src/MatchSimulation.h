#pragma once

#include "GameCore.h"
#include "RoomRules.h"

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace JellyServer {
// Settings for a match drawn by the room. Clients receive them with the assignment.
// The step comes from "fixedSeconds" in play.json, which the server reads once.
JellyCore::MatchConfig MakeConfig(const MatchPlan& plan, double fixedSeconds);

// The authoritative world of one match. Clients only send input and draw what this reports.
// Like RoomRules it has no clock or thread, so a test can replay a match at exact times.
class MatchSimulation {
public:
    // Receives encoded world_snapshot, game_event and match_result messages.
    using Emit = std::function<void(JellyCore::Json)>;

    MatchSimulation(const StageAsset::ContentSource& content, const JellyCore::MatchConfig& config,
        const std::vector<MatchPlan::Player>& players);

    // The first call decides the start.
    void Start(TimePoint startAt);
    bool Submit(const std::string& playerId, const JellyCore::PlayerInput& input, TimePoint received, TimePoint now);
    bool RemovePlayer(const std::string& playerId);
    // Runs every step that is due. The first state is tick 0, before any step.
    void Advance(TimePoint now, const Emit& emit);

    // Empty while the match waits for a start and after its result.
    std::optional<TimePoint> NextTime() const;
    bool Finished() const { return finished; }
    JellyCore::Counter SkippedSteps() const { return skipped; }

private:
    void ExpireInput(TimePoint now);
    void Publish(bool state, const Emit& emit);

    JellyCore::GameCore core;
    std::chrono::steady_clock::duration period;
    std::optional<TimePoint> start;
    TimePoint nextStep, nextState;
    bool started = false, finished = false;
    JellyCore::Counter skipped = 0;
    std::map<std::string, TimePoint> movementUntil;
};
}
