#include "MatchRunner.h"

#include <algorithm>
#include <utility>

namespace JellyServer {
using namespace JellyCore;

namespace {
constexpr std::size_t inputCapacity = 256;
constexpr std::size_t stateCapacity = 8;

bool IsPassingState(const MatchOutput& output)
{
    return output.kind == MatchOutput::Kind::Message && output.message.at("type") == "world_snapshot" &&
        !output.message.contains("result");
}
}

MatchRunner::MatchRunner(StageAsset::ContentSource content, MatchConfig config,
    std::vector<MatchPlan::Player> players, std::function<void()> notify)
    : notify(std::move(notify))
{
    thread = std::thread([this, content = std::move(content), config = std::move(config),
                             players = std::move(players)] {
        try {
            Run(content, config, players);
        } catch (const std::exception& error) {
            Push({MatchOutput::Kind::Failed, {}, error.what()});
        }
    });
}

MatchRunner::~MatchRunner()
{
    {
        std::lock_guard<std::mutex> lock(mutex);
        stopping = true;
    }
    changed.notify_one();
    thread.join();
}

void MatchRunner::Start(TimePoint startAt)
{
    {
        std::lock_guard<std::mutex> lock(mutex);
        commands.startAt = startAt;
        pending = true;
    }
    changed.notify_one();
}

void MatchRunner::Submit(const std::string& playerId, const PlayerInput& input, TimePoint received)
{
    // The next step picks this up. Waking the thread for every packet would gain nothing.
    std::lock_guard<std::mutex> lock(mutex);
    if (commands.inputs.size() < inputCapacity) {
        commands.inputs.push_back({playerId, input, received});
    }
}

void MatchRunner::RemovePlayer(const std::string& playerId)
{
    {
        std::lock_guard<std::mutex> lock(mutex);
        commands.departures.push_back(playerId);
        pending = true;
    }
    changed.notify_one();
}

std::vector<MatchOutput> MatchRunner::Poll()
{
    std::lock_guard<std::mutex> lock(mutex);
    return std::exchange(outputs, {});
}

void MatchRunner::Push(MatchOutput output)
{
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (IsPassingState(output) &&
            static_cast<std::size_t>(std::count_if(outputs.begin(), outputs.end(), IsPassingState)) >= stateCapacity) {
            // A newer state replaces an older one that was never sent. Events and results are kept.
            outputs.erase(std::find_if(outputs.begin(), outputs.end(), IsPassingState));
        }
        outputs.push_back(std::move(output));
    }
    if (notify) {
        notify();
    }
}

void MatchRunner::Run(const StageAsset::ContentSource& content, const MatchConfig& config,
    const std::vector<MatchPlan::Player>& players)
{
    MatchSimulation match(content, config, players);
    Push({MatchOutput::Kind::Loaded, {}, {}});
    while (!match.Finished()) {
        Commands batch;
        {
            std::unique_lock<std::mutex> lock(mutex);
            const auto woken = [this] {
                return stopping || pending;
            };
            if (const auto next = match.NextTime()) {
                changed.wait_until(lock, *next, woken);
            } else {
                changed.wait(lock, woken);
            }
            if (stopping) {
                return;
            }
            batch = std::exchange(commands, {});
            pending = false;
        }
        const auto now = std::chrono::steady_clock::now();
        if (batch.startAt) {
            match.Start(*batch.startAt);
        }
        for (const auto& id : batch.departures) {
            match.RemovePlayer(id);
        }
        for (const auto& item : batch.inputs) {
            match.Submit(item.playerId, item.input, item.received, now);
        }
        match.Advance(now, [this](Json message) {
            Push({MatchOutput::Kind::Message, std::move(message), {}});
        });
    }
}
}
