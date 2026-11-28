#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "server/thread_pool.h"

namespace tarn::http {

struct Request {
    std::string method;
    std::string target;  // raw request target
    std::string path;    // decoded path without query string
    std::map<std::string, std::string> query;
    std::map<std::string, std::string> headers;  // lower-case names
    std::string body;
    bool keep_alive = true;

    std::string param(const std::string& name, const std::string& def = "") const;
};

struct Response {
    int status = 200;
    std::string content_type = "application/json";
    std::string body;
    std::map<std::string, std::string> headers;
};

std::string status_text(int status);
std::string url_decode(std::string_view s, bool plus_is_space);
std::map<std::string, std::string> parse_query(std::string_view q);

// Parses one request from buf. Returns the number of bytes consumed, 0 if
// more data is needed, and throws ParseError for malformed input.
struct ParseError {
    int status;
    std::string message;
};
std::size_t parse_request(const std::string& buf, std::size_t max_body, Request& out);
std::string serialize_response(const Response& r, bool keep_alive);

using Handler = std::function<Response(const Request&)>;

struct ServerOptions {
    std::string host = "127.0.0.1";
    int port = 8080;  // 0 picks a free port
    std::size_t threads = 4;
    std::size_t max_queue = 1024;
    std::size_t max_body = 64u << 20;
    int idle_timeout_ms = 30000;
};

// HTTP/1.1 server on POSIX sockets. One acceptor thread hands each
// connection to the thread pool; a worker serves requests on that
// connection (keep-alive) until it closes or idles out.
class Server {
public:
    Server(ServerOptions opt, Handler handler);
    ~Server();
    void start();  // binds and starts accepting; throws on failure
    void stop();
    int port() const { return port_; }

private:
    void accept_loop();
    void serve_connection(int fd);

    ServerOptions opt_;
    Handler handler_;
    int listen_fd_ = -1;
    int port_ = 0;
    std::atomic<bool> running_{false};
    std::thread acceptor_;
    std::unique_ptr<ThreadPool> pool_;
};

}  // namespace tarn::http
