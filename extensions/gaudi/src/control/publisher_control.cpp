#include "zmq_publisher/extensions/gaudi/control/publisher_control.h"
#include "control_page.h"
#include <algorithm>
#include <cstdlib>
#include <cmath>
#include <arpa/inet.h>
#include <array>
#include <cctype>
#include <chrono>
#include <iomanip>
#include <poll.h>
#include <random>
#include <sstream>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>
#include <unordered_map>
namespace zmq_publisher::gaudi {
PublisherControl::PublisherControl(int port) : port_(port) {
    const auto* password=std::getenv("PIONEER_DQM_CONTROL_PASSWORD");
    password_=password?password:"pioneer";
    if(password_.empty()) throw std::invalid_argument("DQM control password cannot be empty");
    std::random_device random;
    std::ostringstream token;
    for (int i = 0; i < 8; ++i)
        token << std::hex << std::setw(8) << std::setfill('0') << random();
    token_ = token.str();
    server_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (server_ < 0)
        throw std::runtime_error("Cannot create publisher control socket");
    int yes = 1;
    ::setsockopt(server_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    if (::bind(server_, reinterpret_cast<sockaddr *>(&address), sizeof(address)) ||
        ::listen(server_, 8)) {
        ::close(server_);
        server_ = -1;
        throw std::runtime_error("Cannot bind localhost publisher control port " +
                                 std::to_string(port));
    }
    socklen_t length = sizeof(address);
    ::getsockname(server_, reinterpret_cast<sockaddr *>(&address), &length);
    port_ = ntohs(address.sin_port);
    worker_ = std::thread([this] { serve(); });
}
PublisherControl::~PublisherControl() {
    running_ = false;
    ::shutdown(server_, SHUT_RDWR);
    if (worker_.joinable())
        worker_.join();
    if (server_ >= 0)
        ::close(server_);
}
void PublisherControl::set_wakeup(std::function<void()> wakeup) {
    std::lock_guard lock(mutex_);
    wakeup_ = std::move(wakeup);
}
bool PublisherControl::pending() const {
    std::lock_guard lock(mutex_);
    return !commands_.empty();
}
nlohmann::json PublisherControl::take() {
    std::lock_guard lock(mutex_);
    if (commands_.empty())
        return nullptr;
    auto c = std::move(commands_.front());
    commands_.pop_front();
    return c;
}
void PublisherControl::complete(const nlohmann::json &command, const nlohmann::json &settings,
                                const std::string &error) {
    std::lock_guard lock(mutex_);
    state_["settings"] = settings;
    state_["completed-command"] = command.at("id");
    state_["last-error"] = error;
    if (!state_.contains("command-results"))
        state_["command-results"] = nlohmann::json::array();
    auto &results = state_["command-results"];
    results.push_back(
        {{"id", command.at("id")}, {"action", command.at("action")}, {"error", error}});
    if (results.size() > 64)
        results.erase(results.begin());
}
void PublisherControl::status(nlohmann::json state) {
    std::lock_guard lock(mutex_);
    state_.update(state);
}
void PublisherControl::serve() {
    while (running_) {
        pollfd p{server_, POLLIN, 0};
        if (::poll(&p, 1, 200) <= 0)
            continue;
        int fd = ::accept4(server_, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0)
            continue;
        timeval timeout{2, 0};
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        try {
            handle(fd);
        } catch (...) {
        }
        ::close(fd);
    }
}
void PublisherControl::handle(int fd) {
    auto reply = [&](int status, const std::string &body, const char *type = "application/json") {
        std::string out =
            "HTTP/1.1 " + std::to_string(status) + " Response\r\nContent-Type: " + type +
            "\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nX-Frame-Options: "
            "DENY\r\nConnection: close\r\nContent-Length: " +
            std::to_string(body.size()) + "\r\n\r\n" + body;
        for (size_t at = 0; at < out.size();) {
            auto n = ::send(fd, out.data() + at, out.size() - at, MSG_NOSIGNAL);
            if (n <= 0)
                break;
            at += n;
        }
    };
    std::string request;
    std::array<char, 2048> buffer{};
    size_t end;
    while ((end = request.find("\r\n\r\n")) == std::string::npos) {
        auto n = ::recv(fd, buffer.data(), buffer.size(), 0);
        if (n <= 0)
            return;
        request.append(buffer.data(), n);
        if (request.size() > 8192) {
            reply(413, R"({"error":"Request too large"})");
            return;
        }
    }
    std::istringstream head(request.substr(0, end));
    std::string method, path, version, line;
    head >> method >> path >> version;
    std::getline(head, line);
    std::unordered_map<std::string, std::string> headers;
    while (std::getline(head, line)) {
        auto colon = line.find(':');
        if (colon == std::string::npos)
            continue;
        auto key = line.substr(0, colon);
        std::transform(key.begin(), key.end(), key.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        auto value = line.substr(colon + 1);
        while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front())))
            value.erase(value.begin());
        while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back())))
            value.pop_back();
        headers[key] = value;
    }
    const auto host = headers["host"];
    if (host != "127.0.0.1:" + std::to_string(port_) &&
        host != "localhost:" + std::to_string(port_)) {
        reply(403, R"({"error":"Invalid control host"})");
        return;
    }
    if (headers.count("origin") && headers["origin"] != "http://" + host) {
        reply(403, R"({"error":"Cross-origin control is disabled"})");
        return;
    }
    if (method == "GET" && path == "/") {
        std::string page = control_page;
        page.replace(page.find("__CONTROL_TOKEN__"), 17, token_);
        reply(200, page, "text/html; charset=utf-8");
        return;
    }
    if (method == "GET" && path == "/api/status") {
        std::lock_guard lock(mutex_);
        auto state = state_;
        state["queued-commands"] = commands_.size();
        state["reset-target-count"] = state.value("reset-targets", nlohmann::json::array()).size();
        state.erase("reset-targets");
        reply(200, state.dump());
        return;
    }
    if (method == "GET" && path == "/api/targets") {
        nlohmann::json targets;
        {
            std::lock_guard lock(mutex_);
            targets = state_.value("reset-targets", nlohmann::json::array());
        }
        reply(200, nlohmann::json{{"targets", targets}}.dump());
        return;
    }
    if (method != "POST" ||
        (path != "/api/settings" && path != "/api/reset" && path != "/api/catalog" && path != "/api/plot")) {
        reply(404, R"({"error":"Unknown endpoint"})");
        return;
    }
    if (path != "/api/catalog") {
        const auto supplied=headers["x-dqm-password"];
        unsigned difference=supplied.size() ^ password_.size();
        for(std::size_t i=0;i<password_.size();++i)
            difference |= (i<supplied.size()?static_cast<unsigned char>(supplied[i]):0) ^ static_cast<unsigned char>(password_[i]);
        if(difference) {reply(403,R"({"error":"Incorrect control password"})");return;}
        if(headers["x-dqm-confirmed"]!="true") {reply(400,R"({"error":"Confirm that this change affects other clients"})");return;}
    }
    try {
        if (headers.count("transfer-encoding"))
            throw std::invalid_argument("Chunked requests are not supported");
        const auto length = std::stoul(headers.at("content-length"));
        if (length > 1048576)
            throw std::invalid_argument("Request too large");
        std::string body = request.substr(end + 4);
        while (body.size() < length) {
            auto n = ::recv(fd, buffer.data(), buffer.size(), 0);
            if (n <= 0)
                throw std::invalid_argument("Incomplete request");
            body.append(buffer.data(), n);
        }
        auto command = nlohmann::json::parse(body.substr(0, length));
        if (!command.is_object())
            throw std::invalid_argument("Expected an object");
        if (path == "/api/catalog") {
            if (!command.empty())
                throw std::invalid_argument("Catalog accepts no parameters");
            command["action"] = "catalog";
        } else if (path == "/api/plot") {
            if(command.size()!=2 || !command.contains("configuration") || !command["configuration"].is_object() || command["configuration"].empty() ||
               (!command.contains("target") && !command.contains("targets"))) throw std::invalid_argument("Expected selected targets and settings");
            if(command.contains("targets")) {
                const auto& targets=command["targets"];
                if(!targets.is_array() || targets.empty() || targets.size()>4096) throw std::invalid_argument("Choose 1..4096 plots");
                for(const auto& target:targets) if(!target.is_string() || target.get<std::string>().empty()) throw std::invalid_argument("Plot IDs must be strings");
            } else if(!command["target"].is_string()) throw std::invalid_argument("Plot ID must be a string");
            command["action"]="configure-plot";
        } else if (path == "/api/reset") {
            if (!command.empty()) {
                if (command.size() != 1 || !command.contains("targets") ||
                    !command["targets"].is_array() || command["targets"].empty() ||
                    command["targets"].size() > 4096)
                    throw std::invalid_argument(
                        "Choose 1..4096 reset targets, or omit targets to reset all");
                for (const auto &id : command["targets"])
                    if (!id.is_string() || id.get<std::string>().empty())
                        throw std::invalid_argument("Reset target IDs must be strings");
            }
            command["action"] = "reset";
        } else {
            if (command.size() != 3 || !command.contains("reset-on-run") ||
                !command["reset-on-run"].is_boolean() || !command.contains("every-ms") ||
                !command["every-ms"].is_number_unsigned() || !command.contains("every-events") ||
                !command["every-events"].is_number_unsigned())
                throw std::invalid_argument("Expected reset-on-run, every-ms and every-events");
            if (command["every-ms"].get<std::uint64_t>() > 3600000 ||
                command["every-events"].get<std::uint64_t>() > 1000000000 ||
                (command["every-ms"] == 0 && command["every-events"] == 0))
                throw std::invalid_argument("Invalid publication cadence");
            command["action"] = "configure";
        }
        std::function<void()> wakeup;
        std::uint64_t id;
        {
            std::lock_guard lock(mutex_);
            if (commands_.size() >= 32) {
                reply(429, R"({"error":"Control queue full"})");
                return;
            }
            id = next_id_++;
            command["id"] = id;
            commands_.push_back(std::move(command));
            wakeup = wakeup_;
        }
        if (wakeup)
            wakeup();
        reply(202, nlohmann::json{{"id", id}}.dump());
    } catch (const std::exception &e) {
        reply(400, nlohmann::json{{"error", e.what()}}.dump());
    }
}
} // namespace zmq_publisher::gaudi
