#include "server/http.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "util/error.h"
#include "util/json.h"

namespace tarn::http {

std::string Request::param(const std::string& name, const std::string& def) const {
    auto it = query.find(name);
    return it == query.end() ? def : it->second;
}

std::string status_text(int status) {
    switch (status) {
        case 200:
            return "OK";
        case 201:
            return "Created";
        case 204:
            return "No Content";
        case 400:
            return "Bad Request";
        case 404:
            return "Not Found";
        case 405:
            return "Method Not Allowed";
        case 408:
            return "Request Timeout";
        case 411:
            return "Length Required";
        case 413:
            return "Payload Too Large";
        case 431:
            return "Request Header Fields Too Large";
        case 500:
            return "Internal Server Error";
        case 501:
            return "Not Implemented";
        case 503:
            return "Service Unavailable";
        default:
            return "Unknown";
    }
}

namespace {
int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
std::string lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}
std::string trim(std::string_view s) {
    std::size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) --b;
    return std::string(s.substr(a, b - a));
}
}  // namespace

std::string url_decode(std::string_view s, bool plus_is_space) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '%' && i + 2 < s.size() && hexval(s[i + 1]) >= 0 && hexval(s[i + 2]) >= 0) {
            out.push_back(static_cast<char>(hexval(s[i + 1]) * 16 + hexval(s[i + 2])));
            i += 2;
        } else if (c == '+' && plus_is_space) {
            out.push_back(' ');
        } else {
            out.push_back(c);
        }
    }
    return out;
}

std::map<std::string, std::string> parse_query(std::string_view q) {
    std::map<std::string, std::string> out;
    std::size_t pos = 0;
    while (pos <= q.size()) {
        std::size_t amp = q.find('&', pos);
        if (amp == std::string_view::npos) amp = q.size();
        std::string_view part = q.substr(pos, amp - pos);
        if (!part.empty()) {
            std::size_t eq = part.find('=');
            std::string k = url_decode(part.substr(0, eq), true);
            std::string v = eq == std::string_view::npos ? "" : url_decode(part.substr(eq + 1), true);
            if (out.count(k))
                out[k] += "," + v;  // repeated parameters are joined with commas
            else
                out[k] = v;
        }
        pos = amp + 1;
    }
    return out;
}

std::size_t parse_request(const std::string& buf, std::size_t max_body, Request& out) {
    std::size_t head_end = buf.find("\r\n\r\n");
    if (head_end == std::string::npos) {
        if (buf.size() > 64 * 1024) throw ParseError{431, "request head too large"};
        return 0;
    }
    std::string_view head(buf.data(), head_end);
    std::size_t line_end = head.find("\r\n");
    std::string_view line = head.substr(0, line_end);
    std::size_t sp1 = line.find(' ');
    std::size_t sp2 = sp1 == std::string_view::npos ? sp1 : line.find(' ', sp1 + 1);
    if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) throw ParseError{400, "bad request line"};
    Request r;
    r.method = std::string(line.substr(0, sp1));
    r.target = std::string(line.substr(sp1 + 1, sp2 - sp1 - 1));
    std::string version(line.substr(sp2 + 1));
    if (version != "HTTP/1.1" && version != "HTTP/1.0") throw ParseError{400, "unsupported HTTP version"};
    if (r.target.empty() || r.target[0] != '/') throw ParseError{400, "bad request target"};
    std::size_t qm = r.target.find('?');
    r.path = url_decode(std::string_view(r.target).substr(0, qm), false);
    if (qm != std::string::npos) r.query = parse_query(std::string_view(r.target).substr(qm + 1));
    std::size_t pos = line_end == std::string_view::npos ? head.size() : line_end + 2;
    while (pos < head.size()) {
        std::size_t e = head.find("\r\n", pos);
        if (e == std::string_view::npos) e = head.size();
        std::string_view h = head.substr(pos, e - pos);
        std::size_t colon = h.find(':');
        if (colon == std::string_view::npos || colon == 0) throw ParseError{400, "bad header line"};
        r.headers[lower(std::string(h.substr(0, colon)))] = trim(h.substr(colon + 1));
        pos = e + 2;
    }
    r.keep_alive = version == "HTTP/1.1";
    if (auto it = r.headers.find("connection"); it != r.headers.end()) {
        std::string v = lower(it->second);
        if (v == "close") r.keep_alive = false;
        if (v == "keep-alive") r.keep_alive = true;
    }
    if (r.headers.count("transfer-encoding"))
        throw ParseError{411, "chunked bodies are not supported; send Content-Length"};
    std::size_t len = 0;
    if (auto it = r.headers.find("content-length"); it != r.headers.end()) {
        const std::string& v = it->second;
        if (v.empty() || v.size() > 18) throw ParseError{400, "bad Content-Length"};
        for (char c : v)
            if (c < '0' || c > '9') throw ParseError{400, "bad Content-Length"};
        len = std::stoull(v);
        if (len > max_body) throw ParseError{413, "body too large"};
    }
    std::size_t total = head_end + 4 + len;
    if (buf.size() < total) return 0;
    r.body = buf.substr(head_end + 4, len);
    out = std::move(r);
    return total;
}

std::string serialize_response(const Response& r, bool keep_alive) {
    std::string out = "HTTP/1.1 " + std::to_string(r.status) + " " + status_text(r.status) + "\r\n";
    out += "Content-Type: " + r.content_type + "\r\n";
    out += "Content-Length: " + std::to_string(r.body.size()) + "\r\n";
    out += keep_alive ? "Connection: keep-alive\r\n" : "Connection: close\r\n";
    for (const auto& [k, v] : r.headers) out += k + ": " + v + "\r\n";
    out += "\r\n";
    out += r.body;
    return out;
}

// ------------------------------------------------------------------ Server

Server::Server(ServerOptions opt, Handler handler) : opt_(std::move(opt)), handler_(std::move(handler)) {}

Server::~Server() {
    stop();
}

void Server::start() {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) throw Error(std::string("socket: ") + std::strerror(errno));
    int one = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(opt_.port));
    if (::inet_pton(AF_INET, opt_.host.c_str(), &addr.sin_addr) != 1) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        throw Error("bad listen address: " + opt_.host);
    }
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || ::listen(listen_fd_, 128) != 0) {
        std::string err = std::strerror(errno);
        ::close(listen_fd_);
        listen_fd_ = -1;
        throw Error("cannot listen on " + opt_.host + ":" + std::to_string(opt_.port) + ": " + err);
    }
    socklen_t len = sizeof addr;
    ::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len);
    port_ = ntohs(addr.sin_port);
    pool_ = std::make_unique<ThreadPool>(opt_.threads, opt_.max_queue);
    running_ = true;
    acceptor_ = std::thread([this] { accept_loop(); });
}

void Server::stop() {
    if (!running_.exchange(false)) return;
    if (listen_fd_ >= 0) ::shutdown(listen_fd_, SHUT_RDWR);
    if (acceptor_.joinable()) acceptor_.join();
    if (listen_fd_ >= 0) ::close(listen_fd_);
    listen_fd_ = -1;
    if (pool_) pool_->shutdown();
}

void Server::accept_loop() {
    while (running_) {
        pollfd p{listen_fd_, POLLIN, 0};
        int r = ::poll(&p, 1, 200);
        if (r <= 0) continue;
        int fd = ::accept(listen_fd_, nullptr, nullptr);
        if (fd < 0) continue;
        int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
        ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
        if (!pool_->submit([this, fd] { serve_connection(fd); })) {
            Response busy;
            busy.status = 503;
            busy.body = "{\"error\":\"server busy\"}";
            std::string out = serialize_response(busy, false);
            (void)!::send(fd, out.data(), out.size(), 0);
            ::close(fd);
        }
    }
}

namespace {
bool send_all(int fd, const std::string& data) {
    std::size_t off = 0;
    while (off < data.size()) {
#ifdef MSG_NOSIGNAL
        ssize_t n = ::send(fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
#else
        ssize_t n = ::send(fd, data.data() + off, data.size() - off, 0);
#endif
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        off += static_cast<std::size_t>(n);
    }
    return true;
}
}  // namespace

void Server::serve_connection(int fd) {
    std::string buf;
    char tmp[16384];
    for (;;) {
        Request req;
        std::size_t used = 0;
        try {
            used = parse_request(buf, opt_.max_body, req);
        } catch (const ParseError& e) {
            Response r;
            r.status = e.status;
            json::Value err = json::Value::object();
            err.set("error", e.message);
            r.body = json::serialize(err);
            send_all(fd, serialize_response(r, false));
            break;
        }
        if (used == 0) {
            // Wait in short slices so that stop() does not have to wait for
            // idle keep-alive connections to time out.
            int waited = 0;
            int pr = 0;
            while (running_ && waited < opt_.idle_timeout_ms) {
                pollfd p{fd, POLLIN, 0};
                pr = ::poll(&p, 1, 100);
                if (pr != 0) break;
                waited += 100;
            }
            if (pr <= 0) break;  // idle timeout, shutdown or error
            ssize_t n = ::recv(fd, tmp, sizeof tmp, 0);
            if (n <= 0) break;
            buf.append(tmp, static_cast<std::size_t>(n));
            continue;
        }
        buf.erase(0, used);
        Response resp;
        try {
            resp = handler_(req);
        } catch (const std::exception& e) {
            resp.status = 500;
            resp.body = std::string("{\"error\":\"internal error\"}");
            (void)e;
        }
        bool keep = req.keep_alive && running_;
        if (!send_all(fd, serialize_response(resp, keep)) || !keep) break;
    }
    ::close(fd);
}

}  // namespace tarn::http
