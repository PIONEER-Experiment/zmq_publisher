#include "zmq_publisher/extensions/gaudi/control/publisher_control.h"
#include <arpa/inet.h>
#include <atomic>
#include <cstdlib>
#include <catch2/catch_test_macros.hpp>
#include <sys/socket.h>
#include <unistd.h>
using zmq_publisher::gaudi::PublisherControl;
namespace {
std::string control_password() {
    const auto* value=std::getenv("PIONEER_DQM_CONTROL_PASSWORD");
    return value?value:"pioneer";
}
std::string request(int port, const std::string &method, const std::string &path,
                    const std::string &body = {}, const std::string &extra = {},
                    const std::string &host = {}) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    REQUIRE(::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
    auto data =
        method + " " + path +
        " HTTP/1.1\r\nHost: " + (host.empty() ? "127.0.0.1:" + std::to_string(port) : host) +
        "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n" + extra + "\r\n" + body;
    REQUIRE(::send(fd, data.data(), data.size(), MSG_NOSIGNAL) ==
            static_cast<ssize_t>(data.size()));
    std::string response;
    char buffer[4096];
    ssize_t n;
    while ((n = ::recv(fd, buffer, sizeof(buffer), 0)) > 0)
        response.append(buffer, n);
    ::close(fd);
    return response;
}
} // namespace
TEST_CASE("Publisher controls are local, authenticated and queued for safe processing") {
    PublisherControl server(0);
    std::atomic<int> wakeups{0};
    server.set_wakeup([&] { ++wakeups; });
    server.status({{"settings", {{"reset-on-run", true}}}});
    auto page = request(server.port(), "GET", "/");
    REQUIRE(page.find("200 Response") != std::string::npos);
    auto start = page.find("const token='");
    REQUIRE(start != std::string::npos);
    start += 13;
    auto token = page.substr(start, page.find('\'', start) - start);
    const auto auth = "X-Publisher-Control: " + token + "\r\nX-DQM-Password: "+control_password()+"\r\nX-DQM-Confirmed: true\r\n";
    CHECK(request(server.port(), "POST", "/api/reset", "{}").find("403 Response") !=
          std::string::npos);
    CHECK(request(server.port(), "GET", "/", {}, {}, "evil.invalid").find("403 Response") !=
          std::string::npos);
    CHECK(request(server.port(), "POST", "/api/reset", "{}",
                  auth + "Origin: https://other.invalid\r\n")
              .find("403 Response") != std::string::npos);
    CHECK(request(server.port(), "POST", "/api/settings",
                  R"({"every-ms":0,"every-events":0,"reset-on-run":true})", auth)
              .find("400 Response") != std::string::npos);
    CHECK_FALSE(server.pending());
    REQUIRE(request(server.port(), "POST", "/api/reset", "{}", auth).find("202 Response") !=
            std::string::npos);
    CHECK(wakeups == 1);
    REQUIRE(server.pending());
    auto command = server.take();
    CHECK(command.at("action") == "reset");
    server.complete(command, {{"reset-on-run", true}});
    CHECK_FALSE(server.pending());
    CHECK(request(server.port(), "GET", "/api/status").find("completed-command") !=
          std::string::npos);
    server.status({{"reset-targets", nlohmann::json::array({{{"id", "histogram:example"}}})}});
    CHECK(request(server.port(), "GET", "/api/targets").find("histogram:example") !=
          std::string::npos);
    CHECK(request(server.port(), "GET", "/api/status").find("histogram:example") ==
          std::string::npos);
    CHECK(request(server.port(), "POST", "/api/reset", R"({"targets":[]})", auth)
              .find("400 Response") != std::string::npos);
    REQUIRE(
        request(server.port(), "POST", "/api/reset", R"({"targets":["histogram:example"]})", auth)
            .find("202 Response") != std::string::npos);
    CHECK(server.take().at("targets")[0] == "histogram:example");
    REQUIRE(request(server.port(), "POST", "/api/catalog", "{}", auth).find("202 Response") !=
            std::string::npos);
    CHECK(server.take().at("action") == "catalog");
}

TEST_CASE("Control mutations require password and explicit confirmation even with a legacy page token") {
    PublisherControl server(0);
    CHECK(request(server.port(),"POST","/api/reset","{}","X-DQM-Password: "+control_password()+"-incorrect\r\nX-DQM-Confirmed: true\r\n").find("403 Response")!=std::string::npos);
    CHECK(request(server.port(),"POST","/api/reset","{}","X-DQM-Password: "+control_password()+"\r\n").find("400 Response")!=std::string::npos);
    CHECK_FALSE(server.pending());
    const std::string auth="X-DQM-Password: "+control_password()+"\r\nX-DQM-Confirmed: true\r\n";
    REQUIRE(request(server.port(),"POST","/api/plot",R"({"target":"histogram:example","configuration":{"bins":64,"minimum":0,"maximum":1}})",auth).find("202 Response")!=std::string::npos);
    auto command=server.take(); CHECK(command.at("action")=="configure-plot"); CHECK(command.at("configuration").at("bins")==64);
    CHECK(request(server.port(),"POST","/api/catalog","{}").find("202 Response")!=std::string::npos);
}

TEST_CASE("Grouped plot settings accept one shared patch and reject ambiguous selections") {
    PublisherControl server(0);
    const std::string auth="X-DQM-Password: "+control_password()+"\r\nX-DQM-Confirmed: true\r\n";
    REQUIRE(request(server.port(),"POST","/api/plot",R"({"targets":["histogram:one","histogram:two"],"configuration":{"bins":64}})",auth).find("202 Response")!=std::string::npos);
    const auto command=server.take();CHECK(command.at("targets").size()==2);CHECK(command.at("configuration").size()==1);
    CHECK(request(server.port(),"POST","/api/plot",R"({"targets":[],"configuration":{"bins":64}})",auth).find("400 Response")!=std::string::npos);
    CHECK(request(server.port(),"POST","/api/plot",R"({"targets":["histogram:one"],"target":"histogram:two","configuration":{"bins":64}})",auth).find("400 Response")!=std::string::npos);
    CHECK_FALSE(server.pending());
}
