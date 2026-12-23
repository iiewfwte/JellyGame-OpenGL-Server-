#pragma once

#include "OnlineGame.h"
#include "RoomServer.h"

namespace StageFive {
// The HOST button of an app: one room for this device and others on its network.
inline StartServer HostInApp(StageAsset::ContentSource content)
{
    return [content = std::move(content)] {
        JellyServer::ServerSettings settings;
        settings.room.modes = {"classic", "eat_battle", "survival", "color_paint"};
        settings.maxRooms = 1;
        const auto server = std::make_shared<JellyServer::RoomServer>(content, settings);
        return HostedServer{server, server->Port()};
    };
}
}
