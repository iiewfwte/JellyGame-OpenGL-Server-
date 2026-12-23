#include "RoomServer.h"
#include "RoomTransport.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <timeapi.h>
#endif

#include <atomic>
#include <charconv>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <thread>

namespace {
std::atomic<bool> interrupted{false};

void Interrupt(int)
{
    interrupted = true;
}

#ifdef _WIN32
// The default timer wakes threads up to 16 ms late, close to a whole 20 ms step.
struct FineTimer {
    FineTimer() { timeBeginPeriod(1); }
    ~FineTimer() { timeEndPeriod(1); }
};
#endif

struct Usage {
};

int Number(const std::string& text, int smallest, int largest)
{
    int value = 0;
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || value < smallest || value > largest) {
        throw Usage{};
    }
    return value;
}

std::filesystem::path FindContent(const std::filesystem::path& executable)
{
    for (const auto& folder : {executable.parent_path() / "content", std::filesystem::path("content")}) {
        if (std::filesystem::exists(folder / "play.json")) {
            return folder;
        }
    }
    throw std::runtime_error("Game content not found. Put the content folder next to the server or use --content.");
}
}

#ifdef _WIN32
int wmain(int argc, wchar_t** argv)
#else
int main(int argc, char** argv)
#endif
{
    try {
        JellyServer::ServerSettings settings;
        settings.room.modes = {"classic", "eat_battle", "survival", "color_paint"};
        std::filesystem::path content;
        for (int i = 1; i < argc; i += 2) {
            const auto option = std::filesystem::path(argv[i]).u8string();
            if (i + 1 == argc) {
                throw Usage{};
            }
            const std::filesystem::path value(argv[i + 1]);
            if (option == "--content") {
                content = value;
            } else if (option == "--port") {
                settings.port = Number(value.u8string(), 1, 65535);
            } else if (option == "--host") {
                settings.host = value.u8string();
            } else if (option == "--match-seconds") {
                settings.matchSeconds = Number(value.u8string(), 1, 3600);
            } else {
                throw Usage{};
            }
        }
        if (content.empty()) {
            content = FindContent(std::filesystem::absolute(argv[0]));
        }
#ifdef _WIN32
        const FineTimer timer;
#endif
        std::signal(SIGINT, Interrupt);
        std::signal(SIGTERM, Interrupt);

        JellyServer::RoomServer server(StageAsset::ContentSource(content), settings, [](const std::string& line) {
            std::cout << line << std::endl;
        });
        const auto port = ":" + std::to_string(server.Port());
        std::cout << "JellyGame server is running. Enter one of these addresses in the game:\n  127.0.0.1" << port
                  << "  (this computer)\n";
        if (settings.host == "0.0.0.0") {
            for (const auto& address : StageFive::LanAddresses()) {
                std::cout << "  " << address << port << "  (same network)\n";
            }
        }
        std::cout << "Press Ctrl+C to stop." << std::endl;
        while (!interrupted && server.Running()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        std::cout << "Stopping." << std::endl;
        return interrupted ? 0 : 1;
    } catch (const Usage&) {
        std::cerr << "Usage: JellyGameServer [--port <1-65535>] [--host <IPv4>] [--content <folder>] "
                     "[--match-seconds <1-3600, for testing>]\n";
        return 2;
    } catch (const std::exception& error) {
        std::cerr << "JellyGameServer: " << error.what() << '\n';
        return 1;
    }
}
