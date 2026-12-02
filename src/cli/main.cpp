// tarn command line tool.

#include <pthread.h>
#include <signal.h>
#include <algorithm>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "index/index.h"
#include "search/searcher.h"
#include "server/api.h"
#include "util/file.h"
#include "util/json.h"

using namespace tarn;

namespace {

const char* kUsage = R"(tarn - a full-text search engine

usage:
  tarn index <dir> <file.jsonl|-> [--schema schema.json] [--batch N] [--no-commit]
  tarn search <dir> <query> [-k N] [--offset N] [--sort field[:desc]] [--facet field]
                            [--highlight field] [--filter query] [--exact] [--json]
  tarn get <dir> <id>
  tarn delete <dir> <id>...
  tarn stats <dir> [--json]
  tarn merge <dir> [--max-segments N]
  tarn check <dir>
  tarn serve <dir> [--host 127.0.0.1] [--port 8080] [--threads N] [--refresh-ms 1000]
             [--schema schema.json]

Documents are JSON objects with a string or integer "id". Run a command
without arguments for details in the README.
)";

struct Args {
    std::vector<std::string> pos;
    std::map<std::string, std::vector<std::string>> opt;

    bool has(const std::string& k) const { return opt.count(k) > 0; }
    std::string get(const std::string& k, const std::string& def = "") const {
        auto it = opt.find(k);
        return it == opt.end() || it->second.empty() ? def : it->second.back();
    }
    std::vector<std::string> all(const std::string& k) const {
        auto it = opt.find(k);
        return it == opt.end() ? std::vector<std::string>{} : it->second;
    }
    long num(const std::string& k, long def) const {
        std::string v = get(k);
        if (v.empty()) return def;
        char* end = nullptr;
        long n = std::strtol(v.c_str(), &end, 10);
        if (!end || *end) throw Error("option --" + k + " expects a number");
        return n;
    }
};

// Options that take a value; everything else starting with - is a flag.
const char* kValued[] = {"schema", "batch",        "k",    "offset", "sort",    "facet",      "highlight",
                         "filter", "max-segments", "host", "port",   "threads", "refresh-ms", "wal-sync"};

Args parse_args(int argc, char** argv, int start) {
    Args a;
    for (int i = start; i < argc; ++i) {
        std::string s = argv[i];
        if (s.size() > 1 && s[0] == '-' && s != "-") {
            std::string key = s.substr(s[1] == '-' ? 2 : 1);
            bool valued = false;
            for (const char* v : kValued)
                if (key == v) valued = true;
            if (valued) {
                if (i + 1 >= argc) throw Error("option " + s + " needs a value");
                a.opt[key].push_back(argv[++i]);
            } else {
                a.opt[key].push_back("");
            }
        } else {
            a.pos.push_back(s);
        }
    }
    return a;
}

IndexOptions writer_options(const Args& a) {
    IndexOptions o;
    if (a.has("schema")) o.schema = json::parse(fs::read_file(a.get("schema")));
    if (a.get("wal-sync") == "commit") o.wal_sync = WalSync::OnCommit;
    return o;
}

IndexOptions reader_options() {
    IndexOptions o;
    o.read_only = true;
    o.create_if_missing = false;
    return o;
}

double seconds_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

int cmd_index(const Args& a) {
    if (a.pos.size() < 2) throw Error("usage: tarn index <dir> <file.jsonl|->");
    IndexOptions o = writer_options(a);
    o.wal_sync = WalSync::OnCommit;  // bulk load: one sync per commit
    if (a.get("wal-sync") == "write") o.wal_sync = WalSync::EveryWrite;
    auto idx = Index::open(a.pos[0], o);
    std::size_t batch = static_cast<std::size_t>(a.num("batch", 1000));
    std::ifstream file;
    std::istream* in = &std::cin;
    if (a.pos[1] != "-") {
        file.open(a.pos[1]);
        if (!file) throw Error("cannot open " + a.pos[1]);
        in = &file;
    }
    auto t0 = std::chrono::steady_clock::now();
    std::vector<json::Value> docs;
    std::string line;
    std::size_t lineno = 0, ok = 0, bad = 0, bytes = 0;
    std::vector<std::size_t> linenos;
    auto flush = [&] {
        auto errors = idx->add_batch(docs);
        for (const auto& [i, msg] : errors) std::cerr << "line " << linenos[i] << ": " << msg << "\n";
        bad += errors.size();
        ok += docs.size() - errors.size();
        docs.clear();
        linenos.clear();
    };
    while (std::getline(*in, line)) {
        ++lineno;
        bytes += line.size() + 1;
        if (line.find_first_not_of(" \t\r") == std::string::npos) continue;
        try {
            docs.push_back(json::parse(line));
            linenos.push_back(lineno);
        } catch (const json::ParseError& e) {
            std::cerr << "line " << lineno << ": " << e.what() << "\n";
            ++bad;
            continue;
        }
        if (docs.size() >= batch) flush();
    }
    flush();
    if (!a.has("no-commit")) idx->commit();
    double secs = seconds_since(t0);
    std::printf("indexed %zu documents (%zu rejected) in %.2f s, %.0f docs/s, %.1f MB/s\n", ok, bad, secs,
                static_cast<double>(ok) / std::max(secs, 1e-9),
                static_cast<double>(bytes) / 1e6 / std::max(secs, 1e-9));
    return bad ? 2 : 0;
}

void print_hits_text(const SearchResult& res, double ms) {
    std::printf("%llu%s hits in %.2f ms  (%s)\n", static_cast<unsigned long long>(res.total),
                res.total_exact ? "" : " or more", ms, res.parsed_query.c_str());
    for (const auto& h : res.hits) {
        std::printf("%-12s %8.4f", h.id.c_str(), h.score);
        for (const auto& v : h.sort_values) std::printf("  %s", json::serialize(v).c_str());
        std::printf("\n");
        for (const auto& [field, hl] : h.highlights) std::printf("    %s: %s\n", field.c_str(), hl.snippet.c_str());
    }
    for (const auto& f : res.facets) {
        std::printf("facet %s:\n", f.field.c_str());
        for (const auto& [v, n] : f.values)
            std::printf("    %-20s %llu\n", v.c_str(), static_cast<unsigned long long>(n));
        if (f.other) std::printf("    (other)              %llu\n", static_cast<unsigned long long>(f.other));
        if (f.missing) std::printf("    (missing)            %llu\n", static_cast<unsigned long long>(f.missing));
    }
}

int cmd_search(const Args& a) {
    if (a.pos.size() < 2) throw Error("usage: tarn search <dir> <query>");
    auto idx = Index::open(a.pos[0], reader_options());
    SearchRequest r;
    r.query = a.pos[1];
    for (std::size_t i = 2; i < a.pos.size(); ++i) r.query += " " + a.pos[i];
    r.k = static_cast<std::size_t>(a.num("k", 10));
    r.offset = static_cast<std::size_t>(a.num("offset", 0));
    r.filter = a.get("filter");
    r.exact_total = a.has("exact");
    for (const auto& s : a.all("sort")) r.sort.push_back(parse_sort_key(s));
    for (const auto& f : a.all("facet")) r.facets.push_back(FacetRequest{f, 10});
    r.highlight = a.all("highlight");
    auto t0 = std::chrono::steady_clock::now();
    Searcher s(idx->snapshot());
    SearchResult res = s.search(r);
    double ms = seconds_since(t0) * 1000;
    if (a.has("json"))
        std::printf("%s\n", json::serialize(search_result_to_json(res, ms, true), true).c_str());
    else
        print_hits_text(res, ms);
    return 0;
}

int cmd_get(const Args& a) {
    if (a.pos.size() < 2) throw Error("usage: tarn get <dir> <id>");
    auto idx = Index::open(a.pos[0], reader_options());
    auto doc = idx->snapshot()->get(a.pos[1]);
    if (!doc) {
        std::fprintf(stderr, "no document with id '%s'\n", a.pos[1].c_str());
        return 1;
    }
    std::printf("%s\n", doc->c_str());
    return 0;
}

int cmd_delete(const Args& a) {
    if (a.pos.size() < 2) throw Error("usage: tarn delete <dir> <id>...");
    auto idx = Index::open(a.pos[0], writer_options(a));
    int missing = 0;
    for (std::size_t i = 1; i < a.pos.size(); ++i)
        if (!idx->remove(a.pos[i])) {
            std::fprintf(stderr, "no document with id '%s'\n", a.pos[i].c_str());
            ++missing;
        }
    idx->commit();
    return missing ? 1 : 0;
}

int cmd_stats(const Args& a) {
    if (a.pos.empty()) throw Error("usage: tarn stats <dir>");
    auto idx = Index::open(a.pos[0], reader_options());
    IndexStats st = idx->stats();
    if (a.has("json")) {
        std::printf("%s\n", json::serialize(stats_to_json(st), true).c_str());
        return 0;
    }
    std::printf("documents   %llu live, %llu deleted\n", static_cast<unsigned long long>(st.docs - st.deleted),
                static_cast<unsigned long long>(st.deleted));
    std::printf("size        %.2f MB in %zu segments\n", static_cast<double>(st.bytes) / 1e6, st.segments.size());
    std::printf("commit      generation %llu\n", static_cast<unsigned long long>(st.commit_generation));
    std::printf("\n%-10s %10s %10s %12s\n", "segment", "docs", "deleted", "bytes");
    for (const auto& s : st.segments)
        std::printf("%-10s %10u %10u %12llu\n", s.name.c_str(), s.docs, s.deleted,
                    static_cast<unsigned long long>(s.bytes));
    Schema schema = idx->schema();
    std::printf("\n%-20s %-8s %s\n", "field", "type", "analyzer");
    for (const auto& f : schema.fields())
        std::printf("%-20s %-8s %s\n", f.name.c_str(), std::string(field_type_name(f.type)).c_str(),
                    f.type == FieldType::Text ? f.analyzer.c_str() : "-");
    return 0;
}

int cmd_merge(const Args& a) {
    if (a.pos.empty()) throw Error("usage: tarn merge <dir>");
    IndexOptions o = writer_options(a);
    o.background_merges = false;
    auto idx = Index::open(a.pos[0], o);
    auto t0 = std::chrono::steady_clock::now();
    std::size_t before = idx->stats().segments.size();
    idx->force_merge(static_cast<std::size_t>(a.num("max-segments", 1)));
    idx->commit();
    std::printf("merged %zu segments into %zu in %.2f s\n", before, idx->stats().segments.size(), seconds_since(t0));
    return 0;
}

int cmd_check(const Args& a) {
    if (a.pos.empty()) throw Error("usage: tarn check <dir>");
    auto t0 = std::chrono::steady_clock::now();
    auto problems = Index::check(a.pos[0]);
    for (const auto& p : problems) std::printf("problem: %s\n", p.c_str());
    if (problems.empty()) std::printf("ok: all files verified in %.2f s\n", seconds_since(t0));
    return problems.empty() ? 0 : 1;
}

int cmd_serve(const Args& a) {
    if (a.pos.empty()) throw Error("usage: tarn serve <dir>");
    // Block termination signals in every thread; the main thread waits
    // for them with sigwait and shuts down cleanly.
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &set, nullptr);
    signal(SIGPIPE, SIG_IGN);

    auto idx = Index::open(a.pos[0], writer_options(a));
    ApiOptions o;
    o.http.host = a.get("host", "127.0.0.1");
    o.http.port = static_cast<int>(a.num("port", 8080));
    o.http.threads = static_cast<std::size_t>(a.num("threads", 8));
    o.refresh_ms = static_cast<int>(a.num("refresh-ms", 1000));
    ApiServer server(*idx, o);
    server.start();
    std::printf("tarn listening on http://%s:%d (index %s)\n", o.http.host.c_str(), server.port(), a.pos[0].c_str());
    std::fflush(stdout);
    int sig = 0;
    sigwait(&set, &sig);
    std::printf("signal %d: stopping\n", sig);
    server.stop();
    idx->commit();
    std::printf("committed, bye\n");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2 || std::strcmp(argv[1], "help") == 0 || std::strcmp(argv[1], "--help") == 0) {
        std::fputs(kUsage, argc < 2 ? stderr : stdout);
        return argc < 2 ? 1 : 0;
    }
    std::string cmd = argv[1];
    try {
        Args a = parse_args(argc, argv, 2);
        if (cmd == "index") return cmd_index(a);
        if (cmd == "search") return cmd_search(a);
        if (cmd == "get") return cmd_get(a);
        if (cmd == "delete") return cmd_delete(a);
        if (cmd == "stats") return cmd_stats(a);
        if (cmd == "merge") return cmd_merge(a);
        if (cmd == "check") return cmd_check(a);
        if (cmd == "serve") return cmd_serve(a);
        if (cmd == "version" || cmd == "--version") {
            std::printf("tarn 0.1.0\n");
            return 0;
        }
        std::fprintf(stderr, "unknown command '%s'\n\n%s", cmd.c_str(), kUsage);
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
