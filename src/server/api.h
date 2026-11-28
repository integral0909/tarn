#pragma once

#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "index/index.h"
#include "search/searcher.h"
#include "server/http.h"
#include "util/json.h"

namespace tarn {

// Converts search results and requests to and from JSON. Shared by the
// HTTP API and the CLI.
json::Value search_result_to_json(const SearchResult& r, double took_ms, bool include_source);
// Reads a search request from a JSON object (POST /search body).
SearchRequest search_request_from_json(const json::Value& v);
// Reads a search request from URL parameters (GET /search).
SearchRequest search_request_from_params(const std::map<std::string, std::string>& p);
json::Value stats_to_json(const IndexStats& st);
// Parses "field", "field:desc", "-field" into a sort key.
SortKey parse_sort_key(std::string_view s);

struct ApiOptions {
    http::ServerOptions http;
    int refresh_ms = 1000;  // 0 disables periodic refresh
};

// JSON API over HTTP:
//   GET  /health                 liveness
//   GET  /stats                  segment and document counts
//   POST /docs                   index one doc, an array, or NDJSON lines
//   GET  /docs/{id}              stored document
//   DELETE /docs/{id}            delete by id
//   GET  /search?q=...           search with URL parameters
//   POST /search                 search with a JSON body
//   POST /refresh                make recent changes searchable
//   POST /commit                 make recent changes durable
//   POST /merge?max_segments=N   force merge
class ApiServer {
public:
    ApiServer(Index& index, ApiOptions opt);
    ~ApiServer();
    void start();
    void stop();
    int port() const { return server_.port(); }
    http::Response handle(const http::Request& req);

private:
    http::Response docs_post(const http::Request& req);
    http::Response search(const http::Request& req);
    void refresh_loop();

    Index& index_;
    ApiOptions opt_;
    http::Server server_;
    std::atomic<bool> dirty_{false};
    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::thread refresher_;
};

}  // namespace tarn
