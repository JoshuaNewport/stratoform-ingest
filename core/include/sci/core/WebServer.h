/**
 * WebServer.h - Pure C++ HTTP server abstraction
 *
 * Provides a lightweight wrapper around httplib for serving HTTP endpoints.
 * Hides implementation details and provides a clean interface for route
 * registration. Shared by the Level II and Level III admin servers.
 *
 * The admin APIs can pause ingest and change station lists, so requests from
 * web pages are refused unless their origin is allowed explicitly:
 *  - no CORS headers are sent by default, so a page on another origin cannot
 *    read any response;
 *  - POST and DELETE carrying an Origin header that is not allowed get 403;
 *  - POST must use Content-Type: application/json (415 otherwise), which a
 *    page cannot send cross-origin without a CORS preflight.
 * Clients that are not browsers (curl, scripts) send no Origin header and are
 * unaffected apart from the Content-Type rule.
 */

#pragma once

#include <string>
#include <functional>
#include <memory>
#include <vector>

namespace sci::core {

class WebServer {
public:
    using RequestHandler = std::function<std::string(const std::string& body, const std::string& param)>;

    /// How the `param` argument handed to a RequestHandler is derived.
    enum class ParamMode {
        /// Level II: the first httplib path parameter (":name") for GET/POST;
        /// DELETE falls back to the text after the last '/' when the route
        /// has no path parameter.
        PathParams,
        /// Level III: the text after the last '/' of the request path, for
        /// every method (empty when the path ends in '/').
        LastSegment,
    };

    explicit WebServer(const std::string& host = "127.0.0.1", int port = 13480,
                       ParamMode param_mode = ParamMode::PathParams);
    ~WebServer();

    void add_route(const std::string& method, const std::string& path,
                   RequestHandler handler);

    /// Browser origins (exact match, e.g. "http://localhost:8080") allowed to
    /// call the API cross-origin. Empty by default; the constructor fills it
    /// from SC_ADMIN_CORS_ORIGINS (comma-separated). Call before start().
    void set_allowed_origins(std::vector<std::string> origins);
    const std::vector<std::string>& allowed_origins() const;

    /// Media type of a Content-Type header value, lower-cased and without
    /// parameters ("Application/JSON; charset=utf-8" -> "application/json").
    static std::string media_type(const std::string& content_type);

    void start();
    void stop();
    bool is_running() const;

    const std::string& host() const { return host_; }
    int port() const { return port_; }

private:
    class Impl;
    std::unique_ptr<Impl> pimpl_;

    std::string host_;
    int port_;
    ParamMode param_mode_;
};

} // namespace sci::core
