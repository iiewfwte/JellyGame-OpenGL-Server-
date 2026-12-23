#pragma once

#include "MatchSimulation.h"

#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

namespace JellyServer {
struct MatchOutput {
    enum class Kind { Loaded, Message, Failed };
    Kind kind;
    // An encoded message for the clients of this match.
    JellyCore::Json message;
    // For the server log only. It can contain asset paths.
    std::string error;
};

// Runs one match on its own thread, so loading a map or a slow step never delays the sockets
// or another match. The destructor stops the match and waits for the thread.
class MatchRunner {
public:
    // "notify" is called from the match thread after each new output.
    MatchRunner(StageAsset::ContentSource content, JellyCore::MatchConfig config,
        std::vector<MatchPlan::Player> players, std::function<void()> notify = {});
    ~MatchRunner();
    MatchRunner(const MatchRunner&) = delete;
    MatchRunner& operator=(const MatchRunner&) = delete;

    void Start(TimePoint startAt);
    void Submit(const std::string& playerId, const JellyCore::PlayerInput& input, TimePoint received);
    void RemovePlayer(const std::string& playerId);
    // Results in the order the match produced them. A failure is always the last one.
    std::vector<MatchOutput> Poll();

private:
    struct Input {
        std::string playerId;
        JellyCore::PlayerInput input;
        TimePoint received;
    };
    struct Commands {
        std::optional<TimePoint> startAt;
        std::vector<std::string> departures;
        std::vector<Input> inputs;
    };

    void Run(const StageAsset::ContentSource& content, const JellyCore::MatchConfig& config,
        const std::vector<MatchPlan::Player>& players);
    void Push(MatchOutput output);

    const std::function<void()> notify;
    std::mutex mutex;
    std::condition_variable changed;
    Commands commands;
    bool pending = false, stopping = false;
    std::vector<MatchOutput> outputs;
    std::thread thread;
};
}
