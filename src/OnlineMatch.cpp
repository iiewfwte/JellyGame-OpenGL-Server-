#include "OnlineMatch.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace StageFive {
using namespace std::chrono_literals;
using namespace JellyCore;
using Kind = NetworkEvent::Kind;

namespace {
Counter Number(const Json& field)
{
    if (!field.is_number_unsigned() || field.get<Counter>() > 9007199254740991ULL) {
        throw std::invalid_argument("Invalid message counter");
    }
    return field.get<Counter>();
}

std::chrono::milliseconds Delay(const Json& data, const char* key, std::chrono::milliseconds transit)
{
    const auto server = Number(data.at("serverTimeMs"));
    const auto target = Number(data.at(key));
    if (target > server + 60000) {
        throw std::invalid_argument("Invalid server time");
    }
    const auto remaining = std::chrono::milliseconds(target > server ? target - server : 0);
    return std::max(0ms, remaining - transit);
}
}

OnlineMatch::OnlineMatch(RoomTransport& transport, SocketId server, ClientSessionController& sessions,
    const StageAsset::ContentSource& content, const Json& assignment, const std::string& localId, TimePoint now,
    std::chrono::milliseconds transit)
    : transport(transport), server(server), sessions(sessions), config(ReadConfig(assignment.at("config"))),
      generation(Number(assignment.at("hostGeneration"))), localId(localId), hostId(assignment.at("hostId")),
      assigned(now), transit(transit)
{
    if (config.matchId != assignment.at("matchId") || !generation || config.mapVersion != "stage9" ||
        config.rulesVersion != config.mode + "-1" || !assignment.at("players").is_array()) {
        throw std::invalid_argument("Unsupported match");
    }
    std::map<std::string, std::string> players;
    for (const auto& player : assignment.at("players")) {
        const std::string id = player.at("id");
        if (id.empty() || !players.emplace(id, player.at("name").get<std::string>()).second) {
            throw std::invalid_argument("Invalid participant");
        }
    }
    // A dedicated server is a host outside the roster. Everyone then plays as a guest.
    if (hostId.empty() || !players.count(localId) || players.size() < 2) {
        throw std::invalid_argument("Incomplete roster");
    }
    if (IsHost()) {
        sessions.StartHost(content, config, localId, players.at(localId));
        for (const auto& [id, name] : players) {
            if (id != localId) {
                if (!sessions.AddPlayer(id, name)) {
                    throw std::runtime_error("Cannot load participant");
                }
                routes.try_emplace(id, now);
            }
        }
        auto message = Control("host_endpoint");
        const auto endpoint = transport.Listen();
        message["available"] = endpoint.has_value();
        if (endpoint) {
            message["address"] = *endpoint;
        }
        SendServer(message);
    } else {
        sessions.StartGuest(config.matchId, localId);
        routes.try_emplace(localId, now);
    }
}

OnlineMatch::~OnlineMatch()
{
    transport.CloseDirect();
    sessions.StopSession();
}

const MatchResult* OnlineMatch::Result() const
{
    if (serverResult) {
        return &*serverResult;
    }
    const auto* state = sessions.Snapshot();
    return state && state->result ? &*state->result : nullptr;
}

bool OnlineMatch::AwaitResult(TimePoint now)
{
    if (IsHost() || !started) {
        return false;
    }
    if (!finalDeadline) {
        finalDeadline = now + 3s;
        nextSync = now;
    }
    return true;
}

std::string OnlineMatch::Status() const
{
    if (finalDeadline) {
        return "WAITING FOR RESULT";
    }
    if (IsHost()) {
        return started ? "HOST" : ready ? "HOST READY" : "HOST LOADING";
    }
    const auto& route = routes.at(localId);
    if (route.Path() == Route::Pending) {
        return route.Recovering() ? "SWITCHING TO RELAY" : "GUEST CONNECTING";
    }
    if (started && awaitingState) {
        return "SYNCING STATE";
    }
    return route.Path() == Route::Direct ? "GUEST DIRECT" : "GUEST RELAY";
}

Json OnlineMatch::Control(const std::string& type) const
{
    return {{"type", type}, {"matchId", config.matchId}, {"hostGeneration", generation}};
}

void OnlineMatch::SendServer(const Json& data)
{
    if (!transport.Send(server, data.dump())) {
        throw OnlineError("ROOM SEND FAILED");
    }
}

void OnlineMatch::Notify(const std::string& type)
{
    SendServer(Control(type));
}

void OnlineMatch::FallBack(const std::string& id, TimePoint now, const std::string& reason)
{
    auto& route = routes.at(id);
    const auto socket = route.DirectSocket();
    if (!route.RequestRelay(now)) {
        return;
    }
    if (!IsHost()) {
        token.clear();
        offered = 0;
        transport.CloseDirect();
        awaitingState = true;
        assembler = {};
    } else if (socket) {
        transport.Close(socket);
    }
    RequestRelay(id, reason);
}

void OnlineMatch::RequestRelay(const std::string& id, const std::string& reason)
{
    auto data = Control("route_request");
    data.update({{"playerId", id}, {"route", "Relay"}, {"routeVersion", routes.at(id).Version()}, {"reason", reason}});
    SendServer(data);
}

void OnlineMatch::Handshake(const NetworkEvent& event, TimePoint now)
{
    const auto& data = event.data;
    const auto socket = event.socket;
    const std::string id = data.at("playerId");
    if (!routes.count(id)) {
        return;
    }
    auto& route = routes.at(id);
    if (IsHost()) {
        if (data.at("type") != "direct_hello" || !unauthenticated.count(socket) ||
            !route.Authenticate(socket, data.at("ticket"), now)) {
            transport.Close(socket);
            return;
        }
        unauthenticated.erase(socket);
        auto ack = Control("direct_ack");
        ack["playerId"] = id;
        if (!transport.Send(socket, ack.dump())) {
            FallBack(id, now, "ack_failed");
            return;
        }
    } else if (data.at("type") != "direct_ack" || socket != offered ||
        !route.Authenticate(socket, token, now)) {
        return;
    }
    token.clear();
    auto report = Control("direct_ready");
    report["playerId"] = id;
    SendServer(report);
}

void OnlineMatch::Command(const Json& data, TimePoint now, TimePoint received)
{
    const std::string type = data.at("type");
    if (type == "match_start" && ready && !start) {
        start = received + Delay(data, "startAtMs", transit);
        return;
    }
    if (type == "match_result" && !IsHost() && started && !Finished()) {
        auto result = ReadResult(data);
        const auto* snapshot = sessions.Snapshot();
        if ((!snapshot || result.tick >= snapshot->tick) &&
            std::any_of(result.standings.begin(), result.standings.end(), [&](const auto& entry) {
                return entry.playerId == localId && entry.rank > 0;
            })) {
            // Keep the server standings separate from the last rendered world.
            serverResult = std::move(result);
        }
        return;
    }
    if (type == "snapshot_request" && IsHost()) {
        nextState = now;
        return;
    }
    const auto id = data.value("playerId", "");
    if (type == "player_left") {
        if (id == hostId || id == localId) {
            throw OnlineError("HOST OR PLAYER LEFT");
        }
        if (IsHost() && routes.count(id)) {
            transport.Close(routes.at(id).DirectSocket());
            routes.erase(id);
            movementUntil.erase(id);
            sessions.RemovePlayer(id);
        }
        return;
    }
    if (!routes.count(id)) {
        return;
    }
    auto& route = routes.at(id);
    if ((IsHost() && type == "direct_ticket") || (!IsHost() && type == "direct_offer")) {
        const auto expiry = received + Delay(data, "expiresAtMs", transit);
        const std::string ticket = data.at("ticket");
        if (!route.Offer(ticket, expiry)) {
            return;
        }
        if (expiry <= now) {
            FallBack(id, now, "expired");
        } else if (!IsHost()) {
            token = ticket;
            offered = transport.ConnectDirect(data.at("address"));
            if (!offered) {
                FallBack(id, now, "unavailable");
            }
        }
    } else if (type == "route_commit") {
        const auto path = data.at("route") == "Direct" ? Route::Direct :
            data.at("route") == "Relay" ? Route::Relay : Route::Pending;
        const auto previous = route.DirectSocket();
        const auto version = Number(data.at("routeVersion"));
        if (path == Route::Direct && route.ObserveLateDirect(version)) {
            RequestRelay(id, "late_commit");
        } else if (route.Commit(path, version, now)) {
            if (path == Route::Relay) {
                if (IsHost()) {
                    transport.Close(previous);
                } else {
                    offered = 0;
                    token.clear();
                    transport.CloseDirect();
                }
            }
            assembler = {};
            awaitingState = true;
            nextState = now;
            nextSync = now + 1s;
        }
    }
}

void OnlineMatch::Receive(const NetworkEvent& event, TimePoint now)
{
    const auto& data = event.data;
    const auto version = Number(data.at("routeVersion"));
    if (IsHost()) {
        constexpr auto inputLifetime = 300ms;
        if (data.at("type") != "player_input" || event.queued >= inputLifetime) {
            return;
        }
        const auto source = event.socket == server ? data.at("senderId").get<std::string>() : std::string{};
        for (auto& [id, route] : routes) {
            if (route.Accepts(event.socket, server, version) && (event.socket != server || id == source) &&
                sessions.ReceiveInput(id, ReadInput(data))) {
                const auto received = now - event.queued;
                route.Received(received);
                movementUntil[id] = received + inputLifetime;
                return;
            }
        }
        return;
    }
    auto& route = routes.at(localId);
    if (!route.Accepts(event.socket, server, version)) {
        return;
    }
    if (data.at("type") == "game_event") {
        sessions.ReceiveEvent(ReadEvent(data));
        return;
    }
    std::optional<Json> assembled;
    if (data.at("type") == "snapshot_chunk") {
        assembled = assembler.Add(data);
        if (!assembled) {
            return;
        }
    }
    const auto snapshot = ReadSnapshot(assembled ? *assembled : data);
    if (snapshot.mode != config.mode || !sessions.ReceiveSnapshot(snapshot)) {
        return;
    }
    route.Received(now);
    lastState = now;
    if (awaitingState) {
        recovery.Resume(sessions.GetWorldView().player);
        awaitingState = false;
    }
    nextSync = now + 1s;
}

void OnlineMatch::Handle(const NetworkEvent& event, TimePoint now)
{
    const auto socket = event.socket;
    if (event.kind == Kind::Open) {
        if (IsHost()) {
            unauthenticated[socket] = now + 4s;
        } else if (socket == offered && !token.empty()) {
            auto hello = Control("direct_hello");
            hello.update({{"playerId", localId}, {"ticket", token}});
            if (!transport.Send(socket, hello.dump())) {
                FallBack(localId, now, "hello_failed");
            }
        }
        return;
    }
    if (event.kind == Kind::Closed) {
        unauthenticated.erase(socket);
        for (const auto& [id, route] : routes) {
            if (socket && (socket == route.DirectSocket() || socket == offered)) {
                FallBack(id, now, "disconnected");
                break;
            }
        }
        return;
    }
    const auto& data = event.data;
    if (!data.contains("matchId") || data.at("matchId") != config.matchId ||
        !data.contains("hostGeneration") || !data.at("hostGeneration").is_number_unsigned() ||
        data.at("hostGeneration") != generation) {
        return;
    }
    const auto& type = data.at("type");
    if (type == "player_input" || type == "world_snapshot" || type == "snapshot_chunk" || type == "game_event") {
        if (!start || now < *start || Finished()) {
            return;
        }
        // A single invalid peer frame can also arrive over the shared room socket.
        // Only control messages are allowed to fail the whole session on parse errors.
        try {
            Receive(event, now);
        } catch (const Json::exception&) {
            return;
        } catch (const std::invalid_argument&) {
            return;
        }
    } else if (socket == server) {
        Command(data, now, now - event.queued);
    } else if (type == "direct_hello" || type == "direct_ack") {
        Handshake(event, now);
    }
}

void OnlineMatch::Broadcast(Json body, TimePoint now)
{
    // Version zero is a single copy for the server, which stamps each relay route.
    std::map<Counter, std::vector<std::string>> destinations;
    for (const auto& [id, route] : routes) {
        if (route.Path() == Route::Relay) {
            destinations.try_emplace(0);
        } else if (route.Path() == Route::Direct) {
            destinations[route.Version()].push_back(id);
        }
    }
    for (const auto& [version, players] : destinations) {
        const auto frames = PackState(version == destinations.rbegin()->first ? std::move(body) : body,
            generation, version);
        if (!version) {
            for (const auto& text : frames) {
                if (!transport.Send(server, text)) {
                    throw OnlineError("RELAY UNAVAILABLE");
                }
            }
            continue;
        }
        for (const auto& id : players) {
            const auto socket = routes.at(id).DirectSocket();
            for (const auto& text : frames) {
                if (!transport.Send(socket, text)) {
                    FallBack(id, now, "send_failed");
                    break;
                }
            }
        }
    }
}

void OnlineMatch::SendInput(TimePoint now, const StageTwo::Input& input)
{
    auto& route = routes.at(localId);
    if (input.jump) {
        jumpUntil = now + 300ms;
    }
    if (awaitingState || route.Path() == Route::Pending || (now < nextInput && now >= jumpUntil)) {
        return;
    }
    sessions.SampleFrame(input.axes, now < jumpUntil);
    auto frame = sessions.BuildInput();
    jumpUntil = {};
    nextInput = now + 20ms;
    if (!frame || !recovery.Prepare(*frame, now)) {
        return;
    }
    auto message = Encode(*frame);
    message.update({{"hostGeneration", generation}, {"routeVersion", route.Version()}});
    if (route.Path() == Route::Relay) {
        SendServer(message);
    } else if (!transport.Send(route.DirectSocket(), message.dump())) {
        FallBack(localId, now, "send_failed");
    }
}

void OnlineMatch::Update(TimePoint now, const StageTwo::Input& input, bool assetsReady,
    const StageTwo::EventSink& report)
{
    for (auto it = unauthenticated.begin(); it != unauthenticated.end();) {
        if (now >= it->second) {
            transport.Close(it->first);
            it = unauthenticated.erase(it);
        } else {
            ++it;
        }
    }
    bool connected = true;
    for (auto& [id, route] : routes) {
        if (!Finished() && route.TimedOut(now)) {
            if (route.Recovering()) {
                auto query = Control("route_query");
                query["playerId"] = id;
                SendServer(query);
                route.Received(now);
            } else {
                const auto& others = sessions.GetWorldView().others;
                const bool expectsInput = std::any_of(others.begin(), others.end(), [&playerId = id](const auto& player) {
                    return player.id == playerId && player.alive && !player.clearRank &&
                        player.status.outcome == StageTwo::Outcome::Playing;
                });
                if (route.Path() == Route::Pending || (started && (!IsHost() || expectsInput))) {
                    FallBack(id, now, "timeout");
                } else {
                    route.Received(now);
                }
            }
        }
        connected &= route.Path() != Route::Pending;
    }
    if (!ready && connected && assetsReady) {
        auto message = Control("world_ready");
        message.update({{"mapVersion", config.mapVersion}, {"rulesVersion", config.rulesVersion},
            {"routesReady", true}, {"assetsReady", true}});
        SendServer(message);
        ready = true;
    }
    if (!start && now - assigned > 60s) {
        throw OnlineError("START TIMEOUT");
    }
    if (!start || now < *start) {
        return;
    }
    if (!started) {
        if (IsHost() && !sessions.StartMatch()) {
            throw OnlineError("MATCH START FAILED");
        }
        started = true;
        if (IsHost() && *start < now) {
            // Prime the fixed-step clock at the scheduled instant after a delayed frame.
            sessions.Advance(*start);
        }
        lastState = now;
        for (auto& [id, route] : routes) {
            route.Received(now);
        }
        nextState = now;
    }
    if (IsHost()) {
        for (auto it = movementUntil.begin(); it != movementUntil.end();) {
            if (now >= it->second) {
                sessions.ExpireMovement(it->first);
                it = movementUntil.erase(it);
            } else {
                ++it;
            }
        }
        sessions.SampleFrame(input.axes, input.jump);
        sessions.Advance(now);
    } else if (!Finished()) {
        if (finalDeadline) {
            if (now >= nextSync) {
                Notify("snapshot_request");
                nextSync = now + 1s;
            }
            return;
        }
        if (now - lastState >= 12s) {
            Notify("guest_timeout");
            throw OnlineError("STATE TIMEOUT");
        }
        if (connected && now >= nextSync) {
            Notify("snapshot_request");
            nextSync = now + 1s;
        }
        SendInput(now, input);
    }
    for (const auto& event : sessions.ConsumeEvents()) {
        if (IsHost()) {
            Broadcast(Encode(event), now);
        }
        if (report && (event.playerId.empty() || event.playerId == localId)) {
            report(event.kind, event.value);
        }
    }
    if (IsHost() && (now >= nextState || (Finished() && !submitted))) {
        Broadcast(Encode(*sessions.Snapshot()), now);
        // Advance the deadline by elapsed periods. Never send a catch-up burst.
        nextState += (1 + (now - nextState) / 50ms) * 50ms;
        if (Finished()) {
            if (!submitted) {
                auto result = Encode(*sessions.Snapshot()->result);
                result["hostGeneration"] = generation;
                SendServer(result);
                submitted = true;
            }
            nextState = TimePoint::max();
        }
    }
}
}
