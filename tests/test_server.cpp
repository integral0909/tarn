#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <chrono>
#include <cstdlib>
#include <memory>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "index/index.h"
#include "server/api.h"
#include "server/http.h"
#include "server/thread_pool.h"
#include "testing.h"

using namespace tarn;

namespace {

// Minimal blocking HTTP client for tests (one connection, keep-alive).
class Client {
public:
    explicit Client(int port) {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(static_cast<std::uint16_t>(port));
        ::inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        timeval tv{5, 0};
        ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        if (::connect(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }
    ~Client() {
        if (fd_ >= 0) ::close(fd_);
    }
    bool ok() const { return fd_ >= 0; }

    struct Reply {
        int status = 0;
        std::string body;
        json::Value json() const { return json::parse(body); }
    };

    void send_raw(const std::string& data) { (void)!::send(fd_, data.data(), data.size(), 0); }

    Reply request(const std::string& method, const std::string& target, const std::string& body = "",
                  bool close = false) {
        std::string req = method + " " + target + " HTTP/1.1\r\nHost: test\r\n";
        if (!body.empty() || method == "POST") req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
        if (close) req += "Connection: close\r\n";
        req += "\r\n" + body;
        send_raw(req);
        return read_reply();
    }

    Reply read_reply() {
        Reply r;
        std::string buf;
        char tmp[8192];
        std::size_t head_end;
        while ((head_end = buf.find("\r\n\r\n")) == std::string::npos) {
            ssize_t n = ::recv(fd_, tmp, sizeof tmp, 0);
            if (n <= 0) return r;
            buf.append(tmp, static_cast<std::size_t>(n));
        }
        r.status = std::atoi(buf.c_str() + 9);
        std::size_t cl = buf.find("Content-Length: ");
        std::size_t len = cl == std::string::npos ? 0 : std::stoul(buf.substr(cl + 16));
        while (buf.size() < head_end + 4 + len) {
            ssize_t n = ::recv(fd_, tmp, sizeof tmp, 0);
            if (n <= 0) break;
            buf.append(tmp, static_cast<std::size_t>(n));
        }
        r.body = buf.substr(head_end + 4, len);
        return r;
    }

private:
    int fd_ = -1;
};

struct Fixture {
    std::string dir;
    std::unique_ptr<Index> index;
    std::unique_ptr<ApiServer> server;
    Fixture() {
        dir = testing::temp_dir("server");
        IndexOptions o;
        o.schema = json::parse(R"({"fields":{"title":{"type":"text","analyzer":"english"},
            "tag":{"type":"keyword"},"price":{"type":"numeric"}}})");
        index = Index::open(dir, o);
        ApiOptions a;
        a.http.port = 0;
        a.http.threads = 4;
        a.refresh_ms = 50;
        server = std::make_unique<ApiServer>(*index, a);
        server->start();
    }
    ~Fixture() { server->stop(); }
};

}  // namespace

TEST(http, parse_request_cases) {
    http::Request r;
    std::string partial = "GET /search?q=a%20b&k=5 HTTP/1.1\r\nHost: x\r\n";
    CHECK_EQ(http::parse_request(partial, 1000, r), 0u);
    std::string full = partial + "X-Thing:  value \r\n\r\n";
    CHECK_EQ(http::parse_request(full, 1000, r), full.size());
    CHECK_EQ(r.method, std::string("GET"));
    CHECK_EQ(r.path, std::string("/search"));
    CHECK_EQ(r.param("q"), std::string("a b"));
    CHECK_EQ(r.param("k"), std::string("5"));
    CHECK_EQ(r.headers["x-thing"], std::string("value"));
    CHECK(r.keep_alive);
    std::string post = "POST /docs HTTP/1.1\r\nContent-Length: 5\r\nConnection: close\r\n\r\nhel";
    CHECK_EQ(http::parse_request(post, 1000, r), 0u);
    post += "lo";
    CHECK_EQ(http::parse_request(post, 1000, r), post.size());
    CHECK_EQ(r.body, std::string("hello"));
    CHECK(!r.keep_alive);
    auto status_of = [](const std::string& s, std::size_t max) {
        http::Request x;
        try {
            http::parse_request(s, max, x);
        } catch (const http::ParseError& e) {
            return e.status;
        }
        return 0;
    };
    CHECK_EQ(status_of("GARBAGE\r\n\r\n", 100), 400);
    CHECK_EQ(status_of("GET / HTTP/2.0\r\n\r\n", 100), 400);
    CHECK_EQ(status_of("POST / HTTP/1.1\r\nContent-Length: abc\r\n\r\n", 100), 400);
    CHECK_EQ(status_of("POST / HTTP/1.1\r\nContent-Length: 101\r\n\r\n", 100), 413);
    CHECK_EQ(status_of("POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n", 100), 411);
    CHECK_EQ(status_of(std::string(70000, 'a'), 100), 431);
    CHECK_EQ(http::url_decode("a+b%2Fc%zz", true), std::string("a b/c%zz"));
}

TEST(http, thread_pool_runs_tasks) {
    std::atomic<int> n{0};
    {
        ThreadPool pool(3, 1000);
        for (int i = 0; i < 500; ++i) CHECK(pool.submit([&] { ++n; }));
        pool.shutdown();
        CHECK(!pool.submit([&] { ++n; }));
    }
    CHECK_EQ(n.load(), 500);
}

TEST(http, api_index_search_delete) {
    Fixture f;
    Client c(f.server->port());
    REQUIRE(c.ok());
    auto r = c.request("GET", "/health");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.json().get_string("status"), std::string("ok"));

    r = c.request("POST", "/docs?refresh=true",
                  R"([{"id":"1","title":"Red apples","tag":"fruit","price":3},
                      {"id":"2","title":"Green apple pie","tag":"dessert","price":8},
                      {"id":"3","title":"Carrots","tag":"vegetable","price":1}])");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.json().get_int("indexed"), 3);

    // NDJSON with one bad line.
    r = c.request("POST", "/docs?refresh=true",
                  "{\"id\":\"4\",\"title\":\"apple juice\",\"tag\":\"fruit\"}\n"
                  "{\"title\":\"no id\"}\n");
    CHECK_EQ(r.status, 400);
    CHECK_EQ(r.json().get_int("indexed"), 1);
    CHECK_EQ(r.json().find("errors")->size(), 1u);

    r = c.request("GET", "/search?q=apple&k=10&facet=tag&highlight=title&sort=price:desc");
    REQUIRE_EQ(r.status, 200);
    json::Value v = r.json();
    CHECK_EQ(v.get_int("total"), 3);
    const auto& hits = v.find("hits")->as_array();
    REQUIRE_EQ(hits.size(), 3u);
    CHECK_EQ(hits[0].get_string("id"), std::string("2"));
    CHECK(hits[0].find("highlight")->find("title")->get_string("snippet").find("<em>apple</em>") != std::string::npos);
    CHECK(hits[2].find("sort")->as_array()[0].is_null());  // doc 4 has no price
    const auto* tag = v.find("facets")->find("tag");
    REQUIRE(tag != nullptr);
    CHECK_EQ(tag->find("values")->as_array()[0].get_string("value"), std::string("fruit"));
    CHECK_EQ(tag->find("values")->as_array()[0].get_int("count"), 2);

    r = c.request("POST", "/search", R"({"q":"apple","filter":"price:[* TO 5]","k":1,"source":false})");
    REQUIRE_EQ(r.status, 200);
    v = r.json();
    CHECK_EQ(v.find("hits")->size(), 1u);
    CHECK_EQ(v.find("hits")->as_array()[0].get_string("id"), std::string("1"));
    CHECK(v.find("hits")->as_array()[0].find("source") == nullptr);

    r = c.request("GET", "/docs/2");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.json().get_int("price"), 8);
    r = c.request("DELETE", "/docs/2?refresh=true");
    CHECK_EQ(r.status, 200);
    r = c.request("GET", "/docs/2");
    CHECK_EQ(r.status, 404);
    r = c.request("DELETE", "/docs/2");
    CHECK_EQ(r.status, 404);

    CHECK_EQ(c.request("POST", "/commit").status, 200);
    CHECK_EQ(c.request("POST", "/merge?max_segments=1").status, 200);
    r = c.request("GET", "/stats");
    CHECK_EQ(r.json().get_int("docs"), 3);
    CHECK_EQ(r.json().find("segments")->size(), 1u);
}

TEST(http, api_errors) {
    Fixture f;
    Client c(f.server->port());
    REQUIRE(c.ok());
    CHECK_EQ(c.request("GET", "/nope").status, 404);
    CHECK_EQ(c.request("PUT", "/docs").status, 405);
    CHECK_EQ(c.request("POST", "/docs", "{bad json").status, 400);
    CHECK_EQ(c.request("POST", "/docs", "").status, 400);
    auto r = c.request("GET", "/search?q=title:(unclosed");
    CHECK_EQ(r.status, 400);
    CHECK(r.json().get_string("error").find("query") != std::string::npos);
    CHECK_EQ(c.request("GET", "/search?q=x&sort=title").status, 400);
    CHECK_EQ(c.request("GET", "/search?q=x&k=abc").status, 400);
    CHECK_EQ(c.request("POST", "/search", "[1]").status, 400);
    // The connection is still usable after errors.
    CHECK_EQ(c.request("GET", "/health").status, 200);
    // Malformed request line closes the connection with 400.
    Client raw(f.server->port());
    raw.send_raw("HELLO\r\n\r\n");
    CHECK_EQ(raw.read_reply().status, 400);
}

TEST(http, auto_refresh_and_concurrent_clients) {
    Fixture f;
    const int threads = 6;
    const int per = 40;
    std::vector<std::thread> ts;
    std::atomic<int> failures{0};
    for (int t = 0; t < threads; ++t) {
        ts.emplace_back([&, t] {
            Client c(f.server->port());
            if (!c.ok()) {
                ++failures;
                return;
            }
            for (int i = 0; i < per; ++i) {
                std::string id = std::to_string(t * 1000 + i);
                auto r = c.request("POST", "/docs",
                                   "{\"id\":\"" + id + "\",\"title\":\"word" + std::to_string(i % 5) +
                                       " common\",\"tag\":\"t" + std::to_string(t) + "\"}");
                if (r.status != 200) ++failures;
                auto s = c.request("GET", "/search?q=common&k=3");
                if (s.status != 200) ++failures;
            }
        });
    }
    for (auto& t : ts) t.join();
    CHECK_EQ(failures.load(), 0);
    // The periodic refresh makes everything visible without an explicit call.
    Client c(f.server->port());
    long total = 0;
    for (int attempt = 0; attempt < 100 && total != threads * per; ++attempt) {
        auto r = c.request("GET", "/search?q=common&exact_total=true&k=0");
        total = static_cast<long>(r.json().get_int("total"));
        if (total != threads * per) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK_EQ(total, threads * per);
    auto r = c.request("GET", "/search?q=*&facet=tag:10&k=0");
    CHECK_EQ(r.json().find("facets")->find("tag")->find("values")->size(), static_cast<std::size_t>(threads));
}

TEST(http, stop_does_not_wait_for_idle_connections) {
    Fixture f;
    Client idle(f.server->port());
    REQUIRE(idle.ok());
    CHECK_EQ(idle.request("GET", "/health").status, 200);  // connection stays open
    auto t0 = std::chrono::steady_clock::now();
    f.server->stop();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(ms < 2000);
}
