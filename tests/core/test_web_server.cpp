/**
 * test_web_server.cpp - sci::core::WebServer cross-origin (CSRF) protection
 *
 * Starts a WebServer on a free loopback port and checks that browser requests
 * from other origins cannot change state or read responses, while plain
 * clients and explicitly allowed origins keep working.
 */

#include "sci/core/WebServer.h"
#include "httplib.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>

using sci::core::WebServer;

namespace {

int free_port() {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    assert(::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    int port = ntohs(addr.sin_port);
    ::close(fd);
    return port;
}

void wait_until_up(httplib::Client& cli) {
    for (int i = 0; i < 50; ++i) {
        if (auto res = cli.Get("/api/status")) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    assert(false && "server did not start");
}

} // namespace

int main() {
    assert(WebServer::media_type("application/json") == "application/json");
    assert(WebServer::media_type(" Application/JSON ; charset=utf-8") == "application/json");
    assert(WebServer::media_type("text/plain") == "text/plain");
    assert(WebServer::media_type("") == "");

    ::setenv("SC_ADMIN_CORS_ORIGINS", " http://localhost:8080 ,, file:// ", 1);
    {
        WebServer env_server("127.0.0.1", free_port());
        assert(env_server.allowed_origins().size() == 2);
        assert(env_server.allowed_origins()[0] == "http://localhost:8080");
        assert(env_server.allowed_origins()[1] == "file://");
    }
    ::unsetenv("SC_ADMIN_CORS_ORIGINS");

    const int port = free_port();
    WebServer server("127.0.0.1", port);
    assert(server.allowed_origins().empty());

    std::atomic<int> posts{0};
    std::atomic<int> deletes{0};
    server.add_route("GET", "/api/status", [](const std::string&, const std::string&) {
        return std::string("{\"status\":\"ok\"}");
    });
    server.add_route("POST", "/api/pause", [&posts](const std::string&, const std::string&) {
        ++posts;
        return std::string("{\"success\":true}");
    });
    server.add_route("DELETE", "/api/stations/:name", [&deletes](const std::string&, const std::string&) {
        ++deletes;
        return std::string("{\"success\":true}");
    });
    server.start();

    httplib::Client cli("127.0.0.1", port);
    wait_until_up(cli);

    // Plain client (no Origin): GET works and carries no CORS header.
    {
        auto res = cli.Get("/api/status");
        assert(res && res->status == 200);
        assert(!res->has_header("Access-Control-Allow-Origin"));
    }

    // Plain client POST with JSON works; text/plain or no body type is refused.
    {
        auto res = cli.Post("/api/pause", "{}", "application/json");
        assert(res && res->status == 200 && posts == 1);
        res = cli.Post("/api/pause", "{}", "application/json; charset=utf-8");
        assert(res && res->status == 200 && posts == 2);
        res = cli.Post("/api/pause", "{}", "text/plain");
        assert(res && res->status == 415 && posts == 2);
        res = cli.Post("/api/pause");
        assert(res && res->status == 415 && posts == 2);
    }

    // A web page on another origin: the "simple request" CSRF shape (text/plain,
    // no preflight) and a JSON POST are both refused, and so is DELETE.
    {
        httplib::Headers evil{{"Origin", "https://evil.example"}};
        auto res = cli.Post("/api/pause", evil, "{}", "text/plain");
        assert(res && res->status == 403);
        res = cli.Post("/api/pause", evil, "{}", "application/json");
        assert(res && res->status == 403);
        res = cli.Delete("/api/stations/KTLX", evil);
        assert(res && res->status == 403);
        assert(posts == 2 && deletes == 0);

        // GET runs (read-only) but the page cannot read it: no CORS header.
        res = cli.Get("/api/status", evil);
        assert(res && res->status == 200);
        assert(!res->has_header("Access-Control-Allow-Origin"));

        // Preflight is refused.
        httplib::Headers pre{{"Origin", "https://evil.example"},
                             {"Access-Control-Request-Method", "POST"}};
        res = cli.Options("/api/pause", pre);
        assert(res && res->status == 403);
        assert(!res->has_header("Access-Control-Allow-Origin"));

        // The sandboxed-iframe origin "null" is not special.
        httplib::Headers null_origin{{"Origin", "null"}};
        res = cli.Post("/api/pause", null_origin, "{}", "application/json");
        assert(res && res->status == 403);
    }

    // Plain DELETE (no Origin) still works.
    {
        auto res = cli.Delete("/api/stations/KTLX");
        assert(res && res->status == 200 && deletes == 1);
    }

    server.stop();

    // An explicitly allowed origin gets CORS headers and may change state.
    const int port2 = free_port();
    WebServer allowed("127.0.0.1", port2);
    allowed.set_allowed_origins({"http://localhost:8080"});
    allowed.add_route("GET", "/api/status", [](const std::string&, const std::string&) {
        return std::string("{\"status\":\"ok\"}");
    });
    allowed.add_route("POST", "/api/pause", [&posts](const std::string&, const std::string&) {
        ++posts;
        return std::string("{\"success\":true}");
    });
    allowed.start();
    httplib::Client cli2("127.0.0.1", port2);
    wait_until_up(cli2);
    {
        httplib::Headers ok{{"Origin", "http://localhost:8080"}};
        auto res = cli2.Options("/api/pause", ok);
        assert(res && res->status == 204);
        assert(res->get_header_value("Access-Control-Allow-Origin") == "http://localhost:8080");
        res = cli2.Get("/api/status", ok);
        assert(res && res->status == 200);
        assert(res->get_header_value("Access-Control-Allow-Origin") == "http://localhost:8080");
        res = cli2.Post("/api/pause", ok, "{}", "application/json");
        assert(res && res->status == 200 && posts == 3);
        // Allowed origins still need JSON.
        res = cli2.Post("/api/pause", ok, "{}", "text/plain");
        assert(res && res->status == 415 && posts == 3);
        // Other origins remain refused.
        httplib::Headers other{{"Origin", "http://localhost:9999"}};
        res = cli2.Post("/api/pause", other, "{}", "application/json");
        assert(res && res->status == 403 && posts == 3);
    }
    allowed.stop();

    std::cout << "✅ WebServer cross-origin tests passed" << std::endl;
    return 0;
}
