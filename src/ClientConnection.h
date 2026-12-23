#pragma once

#include "ServerRoom.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace ix {
class WebSocket;
}

namespace JellyServer {
// Sending on a server socket waits for the network. Each client gets a thread for it, so a client
// that stopped reading cannot hold up the server or the other players.
class ClientConnection {
public:
    ClientConnection(std::uint64_t id, std::weak_ptr<ix::WebSocket> socket);
    ~ClientConnection();
    ClientConnection(const ClientConnection&) = delete;
    ClientConnection& operator=(const ClientConnection&) = delete;

    // Never waits. A client too far behind loses old states, then its connection.
    void Send(const OutgoingMessage& message);
    // Sends what is queued and closes the socket.
    void Close();
    bool Finished() const { return finished; }

    const std::uint64_t id;
    // Messages received but not yet handled.
    std::atomic<int> waiting{0};

private:
    void Run();

    const std::weak_ptr<ix::WebSocket> socket;
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<OutgoingMessage> queue;
    bool closing = false, stopping = false;
    std::atomic<bool> finished{false};
    std::thread thread;
};
}
