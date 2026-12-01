#pragma once
#include <atomic>
#include <deque>
#include <functional>
#include <mutex>
#include <nlohmann/json.hpp>
#include <thread>

namespace zmq_publisher::gaudi {
// Owns a loopback-only operator UI. Commands are consumed by the processor thread.
class PublisherControl {
  public:
    explicit PublisherControl(int port);
    ~PublisherControl();
    int port() const { return port_; }
    void set_wakeup(std::function<void()> wakeup);
    bool pending() const;
    nlohmann::json take();
    void complete(const nlohmann::json &command, const nlohmann::json &settings,
                  const std::string &error = {});
    void status(nlohmann::json state);

  private:
    void serve();
    void handle(int socket);
    int server_ = -1;
    int port_;
    std::atomic<bool> running_{true};
    std::thread worker_;
    mutable std::mutex mutex_;
    std::deque<nlohmann::json> commands_;
    nlohmann::json state_ = nlohmann::json::object();
    std::function<void()> wakeup_;
    std::string token_;
    std::string password_;
    std::uint64_t next_id_ = 1;
};
} // namespace zmq_publisher::gaudi
