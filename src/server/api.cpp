#include "server/api.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <vector>

#include "search/query_parser.h"

namespace tarn {

namespace {

http::Response json_response(int status, const json::Value& v) {
    http::Response r;
    r.status = status;
    r.body = json::serialize(v);
    r.body.push_back('\n');
    return r;
}

http::Response error(int status, const std::string& msg) {
    json::Value v = json::Value::object();
    v.set("error", msg);
    return json_response(status, v);
}

std::size_t to_size(const std::string& s, std::size_t def) {
    if (s.empty()) return def;
    char* end = nullptr;
    unsigned long long v = std::strtoull(s.c_str(), &end, 10);
    if (!end || *end != '\0') throw Error("expected a non-negative integer, got '" + s + "'");
    return static_cast<std::size_t>(v);
}

std::vector<std::string> split_commas(const std::string& s) {
    std::vector<std::string> out;
    std::size_t pos = 0;
    while (pos <= s.size()) {
        std::size_t c = s.find(',', pos);
        if (c == std::string::npos) c = s.size();
        if (c > pos) out.push_back(s.substr(pos, c - pos));
        pos = c + 1;
    }
    return out;
}

}  // namespace

SortKey parse_sort_key(std::string_view s) {
    SortKey k;
    if (!s.empty() && s[0] == '-') {
        k.descending = true;
        s.remove_prefix(1);
    }
    std::size_t c = s.rfind(':');
    if (c != std::string_view::npos) {
        std::string_view dir = s.substr(c + 1);
        if (dir == "desc")
            k.descending = true;
        else if (dir == "asc")
            k.descending = false;
        else
            throw Error("bad sort direction '" + std::string(dir) + "'");
        s = s.substr(0, c);
    }
    if (s.empty()) throw Error("empty sort field");
    k.field = std::string(s);
    return k;
}

json::Value search_result_to_json(const SearchResult& r, double took_ms, bool include_source) {
    json::Value v = json::Value::object();
    v.set("total", r.total);
    v.set("total_relation", r.total_exact ? "eq" : "gte");
    v.set("took_ms", std::round(took_ms * 1000) / 1000);
    v.set("query", r.parsed_query);
    json::Value hits = json::Value::array();
    for (const auto& h : r.hits) {
        json::Value o = json::Value::object();
        o.set("id", h.id);
        o.set("score", h.score);
        if (!h.sort_values.empty()) o.set("sort", json::Value(json::Array(h.sort_values.begin(), h.sort_values.end())));
        if (!h.highlights.empty()) {
            json::Value hl = json::Value::object();
            for (const auto& [field, x] : h.highlights) {
                json::Value f = json::Value::object();
                f.set("snippet", x.snippet);
                json::Value offs = json::Value::array();
                for (auto [a, b] : x.offsets) offs.push(json::Value(json::Array{json::Value(a), json::Value(b)}));
                f.set("offsets", std::move(offs));
                hl.set(field, std::move(f));
            }
            o.set("highlight", std::move(hl));
        }
        if (include_source && !h.source.empty()) o.set("source", json::parse(h.source));
        hits.push(std::move(o));
    }
    v.set("hits", std::move(hits));
    if (!r.facets.empty()) {
        json::Value facets = json::Value::object();
        for (const auto& f : r.facets) {
            json::Value fo = json::Value::object();
            json::Value vals = json::Value::array();
            for (const auto& [val, n] : f.values) {
                json::Value e = json::Value::object();
                e.set("value", val);
                e.set("count", n);
                vals.push(std::move(e));
            }
            fo.set("values", std::move(vals));
            fo.set("other", f.other);
            fo.set("missing", f.missing);
            facets.set(f.field, std::move(fo));
        }
        v.set("facets", std::move(facets));
    }
    return v;
}

SearchRequest search_request_from_json(const json::Value& v) {
    if (!v.is_object()) throw Error("search body must be a JSON object");
    SearchRequest r;
    r.query = v.get_string("q", v.get_string("query"));
    r.k = static_cast<std::size_t>(std::max<std::int64_t>(0, v.get_int("k", 10)));
    r.offset = static_cast<std::size_t>(std::max<std::int64_t>(0, v.get_int("offset", 0)));
    r.filter = v.get_string("filter");
    r.exact_total = v.get_bool("exact_total", false);
    r.fragment_size = static_cast<std::size_t>(std::max<std::int64_t>(20, v.get_int("fragment_size", 160)));
    r.load_source = v.get_bool("source", true);
    if (const auto* s = v.find("sort")) {
        if (s->is_string()) {
            for (const auto& part : split_commas(s->as_string())) r.sort.push_back(parse_sort_key(part));
        } else if (s->is_array()) {
            for (const auto& e : s->as_array()) {
                if (e.is_string()) {
                    r.sort.push_back(parse_sort_key(e.as_string()));
                } else if (e.is_object()) {
                    SortKey k;
                    k.field = e.get_string("field");
                    k.descending = e.get_string("order", "asc") == "desc";
                    if (k.field.empty()) throw Error("sort entry needs a field");
                    r.sort.push_back(k);
                } else {
                    throw Error("bad sort entry");
                }
            }
        }
    }
    if (const auto* f = v.find("facets")) {
        if (!f->is_array()) throw Error("facets must be an array");
        for (const auto& e : f->as_array()) {
            FacetRequest fr;
            if (e.is_string()) {
                fr.field = e.as_string();
            } else if (e.is_object()) {
                fr.field = e.get_string("field");
                fr.size = static_cast<std::size_t>(std::max<std::int64_t>(1, e.get_int("size", 10)));
            } else {
                throw Error("bad facet entry");
            }
            r.facets.push_back(fr);
        }
    }
    if (const auto* h = v.find("highlight")) {
        if (h->is_string()) {
            r.highlight = split_commas(h->as_string());
        } else if (h->is_array()) {
            for (const auto& e : h->as_array()) r.highlight.push_back(e.as_string());
        }
    }
    return r;
}

SearchRequest search_request_from_params(const std::map<std::string, std::string>& p) {
    auto get = [&](const char* k, const char* def = "") {
        auto it = p.find(k);
        return it == p.end() ? std::string(def) : it->second;
    };
    SearchRequest r;
    r.query = get("q");
    r.k = to_size(get("k"), 10);
    r.offset = to_size(get("offset"), 0);
    r.filter = get("filter");
    r.exact_total = get("exact_total") == "true";
    r.fragment_size = std::max<std::size_t>(20, to_size(get("fragment_size"), 160));
    r.load_source = get("source", "true") != "false";
    for (const auto& s : split_commas(get("sort"))) r.sort.push_back(parse_sort_key(s));
    for (const auto& f : split_commas(get("facet"))) {
        FacetRequest fr;
        std::size_t c = f.find(':');
        fr.field = f.substr(0, c);
        if (c != std::string::npos) fr.size = to_size(f.substr(c + 1), 10);
        r.facets.push_back(fr);
    }
    r.highlight = split_commas(get("highlight"));
    return r;
}

json::Value stats_to_json(const IndexStats& st) {
    json::Value v = json::Value::object();
    v.set("docs", st.docs - st.deleted);
    v.set("deleted", st.deleted);
    v.set("buffered", st.buffered_docs);
    v.set("bytes", st.bytes);
    v.set("commit_generation", st.commit_generation);
    v.set("merges", st.merges_done);
    v.set("flushes", st.flushes);
    json::Value segs = json::Value::array();
    for (const auto& s : st.segments) {
        json::Value o = json::Value::object();
        o.set("name", s.name);
        o.set("docs", s.docs);
        o.set("deleted", s.deleted);
        o.set("bytes", s.bytes);
        o.set("committed", s.committed);
        segs.push(std::move(o));
    }
    v.set("segments", std::move(segs));
    return v;
}

// -------------------------------------------------------------- ApiServer

ApiServer::ApiServer(Index& index, ApiOptions opt)
    : index_(index), opt_(std::move(opt)), server_(opt_.http, [this](const http::Request& r) { return handle(r); }) {}

ApiServer::~ApiServer() {
    stop();
}

void ApiServer::start() {
    server_.start();
    if (opt_.refresh_ms > 0) refresher_ = std::thread([this] { refresh_loop(); });
}

void ApiServer::stop() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    if (refresher_.joinable()) refresher_.join();
    server_.stop();
}

void ApiServer::refresh_loop() {
    std::unique_lock<std::mutex> lk(mu_);
    while (!stop_) {
        cv_.wait_for(lk, std::chrono::milliseconds(opt_.refresh_ms));
        if (stop_) break;
        if (dirty_.exchange(false)) {
            lk.unlock();
            try {
                index_.refresh();
            } catch (...) {
                dirty_ = true;
            }
            lk.lock();
        }
    }
}

http::Response ApiServer::docs_post(const http::Request& req) {
    std::vector<json::Value> docs;
    std::vector<std::size_t> positions;  // input position of each parsed doc
    std::vector<std::pair<std::size_t, std::string>> errors;
    std::string_view body = req.body;
    std::size_t first = body.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return error(400, "empty body");
    if (body[first] == '[') {
        json::Value arr = json::parse(body);
        for (const auto& d : arr.as_array()) {
            positions.push_back(docs.size());
            docs.push_back(d);
        }
    } else {
        // One object, or newline-delimited objects. Lines that are not
        // valid JSON are reported and skipped.
        std::size_t pos = 0;
        std::size_t n = 0;
        while (pos < body.size()) {
            std::size_t nl = body.find('\n', pos);
            if (nl == std::string_view::npos) nl = body.size();
            std::string_view line = body.substr(pos, nl - pos);
            pos = nl + 1;
            if (line.find_first_not_of(" \t\r") == std::string_view::npos) continue;
            try {
                docs.push_back(json::parse(line));
                positions.push_back(n);
            } catch (const json::ParseError& e) {
                errors.emplace_back(n, e.what());
            }
            ++n;
        }
    }
    auto rejected = index_.add_batch(docs);
    for (const auto& [i, msg] : rejected) errors.emplace_back(positions[i], msg);
    std::sort(errors.begin(), errors.end());
    std::size_t indexed = docs.size() - rejected.size();
    dirty_ = true;
    if (req.param("refresh") == "true") {
        index_.refresh();
        dirty_ = false;
    }
    json::Value v = json::Value::object();
    v.set("indexed", indexed);
    json::Value errs = json::Value::array();
    for (const auto& [i, msg] : errors) {
        json::Value e = json::Value::object();
        e.set("index", i);
        e.set("error", msg);
        errs.push(std::move(e));
    }
    v.set("errors", std::move(errs));
    return json_response(errors.empty() ? 200 : 400, v);
}

http::Response ApiServer::search(const http::Request& req) {
    SearchRequest sr =
        req.method == "POST" ? search_request_from_json(json::parse(req.body)) : search_request_from_params(req.query);
    auto t0 = std::chrono::steady_clock::now();
    Searcher s(index_.snapshot());
    SearchResult res = s.search(sr);
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return json_response(200, search_result_to_json(res, ms, sr.load_source));
}

http::Response ApiServer::handle(const http::Request& req) {
    try {
        const std::string& p = req.path;
        const std::string& m = req.method;
        if (p == "/health") {
            json::Value v = json::Value::object();
            v.set("status", "ok");
            return json_response(200, v);
        }
        if (p == "/stats") {
            if (m != "GET") return error(405, "use GET");
            return json_response(200, stats_to_json(index_.stats()));
        }
        if (p == "/search") {
            if (m != "GET" && m != "POST") return error(405, "use GET or POST");
            return search(req);
        }
        if (p == "/docs") {
            if (m != "POST") return error(405, "use POST");
            return docs_post(req);
        }
        if (p.rfind("/docs/", 0) == 0) {
            std::string id = p.substr(6);
            if (id.empty()) return error(400, "missing id");
            if (m == "GET") {
                auto doc = index_.snapshot()->get(id);
                if (!doc) return error(404, "no document with id '" + id + "'");
                http::Response r;
                r.body = *doc + "\n";
                return r;
            }
            if (m == "DELETE") {
                bool found = index_.remove(id);
                dirty_ = true;
                if (req.param("refresh") == "true") {
                    index_.refresh();
                    dirty_ = false;
                }
                json::Value v = json::Value::object();
                v.set("deleted", found);
                return json_response(found ? 200 : 404, v);
            }
            return error(405, "use GET or DELETE");
        }
        if (p == "/refresh" || p == "/commit" || p == "/merge") {
            if (m != "POST") return error(405, "use POST");
            if (p == "/refresh") {
                index_.refresh();
                dirty_ = false;
            } else if (p == "/commit") {
                index_.commit();
            } else {
                index_.force_merge(to_size(req.param("max_segments", "1"), 1));
                index_.refresh();
            }
            json::Value v = json::Value::object();
            v.set("ok", true);
            return json_response(200, v);
        }
        if (p == "/") {
            json::Value v = json::Value::object();
            v.set("name", "tarn");
            v.set("endpoints", json::Value(json::Array{"GET /health", "GET /stats", "POST /docs", "GET /docs/{id}",
                                                       "DELETE /docs/{id}", "GET /search", "POST /search",
                                                       "POST /refresh", "POST /commit", "POST /merge"}));
            return json_response(200, v);
        }
        return error(404, "no route for " + p);
    } catch (const json::ParseError& e) {
        return error(400, e.what());
    } catch (const QueryParseError& e) {
        return error(400, e.what());
    } catch (const CorruptionError& e) {
        return error(500, e.what());
    } catch (const Error& e) {
        return error(400, e.what());
    }
}

}  // namespace tarn
