#include "sci/core/WebServer.h"
#include "httplib.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <thread>

namespace sci::core {

namespace {

std::string after_last_slash(const std::string& path, bool allow_empty) {
    size_t last_slash = path.find_last_of('/');
    if (last_slash == std::string::npos) return "";
    if (!allow_empty && last_slash >= path.size() - 1) return "";
    return path.substr(last_slash + 1);
}

std::string extract_param(const httplib::Request& req, const std::string& method,
                          WebServer::ParamMode mode) {
    if (mode == WebServer::ParamMode::LastSegment) {
        return after_last_slash(req.path, /*allow_empty=*/false);
    }
    if (!req.path_params.empty()) return req.path_params.begin()->second;
    if (method == "DELETE") {
        // Handle cases where name is directly in path but not using :name
        return after_last_slash(req.path, /*allow_empty=*/true);
    }
    return "";
}

std::string trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t");
    return s.substr(b, e - b + 1);
}

std::vector<std::string> origins_from_env() {
    std::vector<std::string> out;
    const char* env = std::getenv("SC_ADMIN_CORS_ORIGINS");
    if (env == nullptr) return out;
    std::stringstream ss(env);
    std::string item;
    while (std::getline(ss, item, ',')) {
        item = trim(item);
        if (!item.empty()) out.push_back(item);
    }
    return out;
}

void set_error(httplib::Response& res, int status, const std::string& message) {
    res.status = status;
    res.set_content("{\"error\":\"" + message + "\"}", "application/json");
}

} // namespace

class WebServer::Impl {
public:
    httplib::Server server;
    std::unique_ptr<std::thread> thread;
    std::atomic<bool> running{false};
    std::vector<std::string> allowed_origins;

    bool origin_allowed(const std::string& origin) const {
        return !origin.empty() &&
               std::find(allowed_origins.begin(), allowed_origins.end(), origin) !=
                   allowed_origins.end();
    }

    static void add_cors_headers(httplib::Response& res, const std::string& origin) {
        res.set_header("Access-Control-Allow-Origin", origin);
        res.set_header("Access-Control-Allow-Methods", "GET, POST, DELETE, OPTIONS");
        res.set_header("Access-Control-Allow-Headers", "Content-Type");
        res.set_header("Vary", "Origin");
    }
};

std::string WebServer::media_type(const std::string& content_type) {
    std::string type = trim(content_type.substr(0, content_type.find(';')));
    std::transform(type.begin(), type.end(), type.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return type;
}

WebServer::WebServer(const std::string& host, int port, ParamMode param_mode)
    : pimpl_(std::make_unique<Impl>()), host_(host), port_(port), param_mode_(param_mode) {
    pimpl_->allowed_origins = origins_from_env();
    if (!pimpl_->allowed_origins.empty()) {
        std::cerr << "[WebServer] Cross-origin access allowed for "
                  << pimpl_->allowed_origins.size()
                  << " origin(s) from SC_ADMIN_CORS_ORIGINS" << std::endl;
    }

    Impl* impl = pimpl_.get();

    // Refuse browser requests from origins that are not allowed before any
    // route runs (cross-site request forgery: binding to 127.0.0.1 alone does
    // not stop a web page on this host from POSTing here).
    impl->server.set_pre_routing_handler(
        [impl](const httplib::Request& req, httplib::Response& res) {
            const std::string origin = req.get_header_value("Origin");
            const bool allowed = impl->origin_allowed(origin);

            if (req.method == "OPTIONS") {
                if (allowed) {
                    Impl::add_cors_headers(res, origin);
                    res.status = 204;
                } else {
                    set_error(res, 403, "origin not allowed");
                }
                return httplib::Server::HandlerResponse::Handled;
            }

            if (req.method != "GET" && req.method != "HEAD") {
                if (!origin.empty() && !allowed) {
                    set_error(res, 403, "cross-origin request refused");
                    return httplib::Server::HandlerResponse::Handled;
                }
                if (req.method == "POST" &&
                    media_type(req.get_header_value("Content-Type")) != "application/json") {
                    set_error(res, 415, "Content-Type must be application/json");
                    return httplib::Server::HandlerResponse::Handled;
                }
            }
            return httplib::Server::HandlerResponse::Unhandled;
        });

    impl->server.set_post_routing_handler(
        [impl](const httplib::Request& req, httplib::Response& res) {
            const std::string origin = req.get_header_value("Origin");
            if (impl->origin_allowed(origin)) Impl::add_cors_headers(res, origin);
        });
}

void WebServer::set_allowed_origins(std::vector<std::string> origins) {
    pimpl_->allowed_origins = std::move(origins);
}

const std::vector<std::string>& WebServer::allowed_origins() const {
    return pimpl_->allowed_origins;
}

WebServer::~WebServer() {
    stop();
}

void WebServer::add_route(const std::string& method, const std::string& path,
                          RequestHandler handler) {
    const ParamMode mode = param_mode_;
    if (method == "GET") {
        pimpl_->server.Get(path, [handler, mode](const httplib::Request& req, httplib::Response& res) {
            std::string response = handler("", extract_param(req, "GET", mode));
            res.set_content(response, "application/json");
        });
    } else if (method == "POST") {
        pimpl_->server.Post(path, [handler, mode](const httplib::Request& req, httplib::Response& res) {
            std::string response = handler(req.body, extract_param(req, "POST", mode));
            res.set_content(response, "application/json");
        });
    } else if (method == "DELETE") {
        pimpl_->server.Delete(path, [handler, mode](const httplib::Request& req, httplib::Response& res) {
            std::string response = handler(req.body, extract_param(req, "DELETE", mode));
            res.set_content(response, "application/json");
        });
    }
}

void WebServer::start() {
    if (pimpl_->running) return;

    pimpl_->running = true;
    pimpl_->thread = std::make_unique<std::thread>([this]() {
        pimpl_->server.listen(host_.c_str(), port_);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

void WebServer::stop() {
    if (!pimpl_->running) return;

    pimpl_->running = false;
    pimpl_->server.stop();
    if (pimpl_->thread && pimpl_->thread->joinable()) {
        pimpl_->thread->join();
    }
}

bool WebServer::is_running() const {
    return pimpl_->running;
}

} // namespace sci::core
