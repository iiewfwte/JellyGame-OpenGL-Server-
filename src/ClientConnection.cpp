#include "ClientConnection.h"

#include <ixwebsocket/IXWebSocket.h>

#include <algorithm>

namespace JellyServer {
namespace {
constexpr std::size_t passingCapacity = 4;
constexpr std::size_t queueCapacity = 512;
}

ClientConnection::ClientConnection(std::uint64_t id, std::weak_ptr<ix::WebSocket> socket)
    : id(id), socket(std::move(socket)), thread([this] { Run(); })
{
}

ClientConnection::~ClientConnection()
{
    {
        std::lock_guard<std::mutex> lock(mutex);
        stopping = true;
    }
    changed.notify_one();
    thread.join();
}

void ClientConnection::Send(const OutgoingMessage& message)
{
    const auto isPassing = [](const auto& item) {
        return item.passing;
    };
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (closing) {
            return;
        }
        if (message.passing &&
            static_cast<std::size_t>(std::count_if(queue.begin(), queue.end(), isPassing)) >= passingCapacity) {
            queue.erase(std::find_if(queue.begin(), queue.end(), isPassing));
        }
        if (queue.size() >= queueCapacity) {
            // The rest is events and room messages. Without them the client would be wrong, not just late.
            queue.clear();
            closing = true;
        } else {
            queue.push_back(message);
        }
    }
    changed.notify_one();
}

void ClientConnection::Close()
{
    {
        std::lock_guard<std::mutex> lock(mutex);
        closing = true;
    }
    changed.notify_one();
}

void ClientConnection::Run()
{
    for (;;) {
        OutgoingMessage message;
        {
            std::unique_lock<std::mutex> lock(mutex);
            changed.wait(lock, [this] {
                return stopping || closing || !queue.empty();
            });
            if (stopping || queue.empty()) {
                break;
            }
            message = std::move(queue.front());
            queue.pop_front();
        }
        const auto target = socket.lock();
        const bool sent = target && std::all_of(message.frames->begin(), message.frames->end(),
            [&](const auto& frame) { return target->sendText(frame).success; });
        if (!sent) {
            break;
        }
    }
    if (const auto target = socket.lock()) {
        target->close();
    }
    finished = true;
}
}
