#include "index/index.h"

#include <algorithm>
#include <cstdio>
#include <map>

#include "index/merger.h"
#include "util/error.h"

namespace tarn {

namespace {

constexpr const char* kManifest = "manifest";

std::string base36(std::uint64_t v) {
    static const char* digits = "0123456789abcdefghijklmnopqrstuvwxyz";
    std::string s;
    do {
        s.push_back(digits[v % 36]);
        v /= 36;
    } while (v);
    std::reverse(s.begin(), s.end());
    return s;
}

struct Manifest {
    std::uint64_t generation = 0;
    std::uint64_t wal_gen = 1;
    std::uint64_t next_segment = 1;
    std::uint64_t next_del_gen = 1;
    json::Value schema;
    std::vector<SegmentInfo> segments;
};

std::string encode_manifest(const Manifest& m) {
    json::Value v = json::Value::object();
    v.set("generation", m.generation);
    v.set("wal_gen", m.wal_gen);
    v.set("next_segment", m.next_segment);
    v.set("next_del_gen", m.next_del_gen);
    v.set("schema", m.schema);
    json::Value segs = json::Value::array();
    for (const auto& s : m.segments) {
        json::Value o = json::Value::object();
        o.set("name", s.name);
        o.set("docs", s.doc_count);
        o.set("del_gen", s.del_gen);
        o.set("del_count", s.del_count);
        o.set("bytes", s.size_bytes);
        segs.push(std::move(o));
    }
    v.set("segments", std::move(segs));
    return fs::frame("MANF", json::serialize(v, true));
}

Manifest decode_manifest(const std::string& path) {
    std::string data = fs::read_file(path);
    json::Value v = json::parse(fs::unframe(data, "MANF", path));
    Manifest m;
    m.generation = static_cast<std::uint64_t>(v.get_int("generation"));
    m.wal_gen = static_cast<std::uint64_t>(v.get_int("wal_gen", 1));
    m.next_segment = static_cast<std::uint64_t>(v.get_int("next_segment", 1));
    m.next_del_gen = static_cast<std::uint64_t>(v.get_int("next_del_gen", 1));
    if (const auto* s = v.find("schema")) m.schema = *s;
    if (const auto* segs = v.find("segments")) {
        for (const auto& o : segs->as_array()) {
            SegmentInfo si;
            si.name = o.get_string("name");
            si.doc_count = static_cast<std::uint32_t>(o.get_int("docs"));
            si.del_gen = static_cast<std::uint64_t>(o.get_int("del_gen"));
            si.del_count = static_cast<std::uint32_t>(o.get_int("del_count"));
            si.size_bytes = static_cast<std::uint64_t>(o.get_int("bytes"));
            if (si.name.empty() || si.name[0] != '_') throw CorruptionError("manifest: bad segment name");
            m.segments.push_back(si);
        }
    }
    return m;
}

}  // namespace

// ------------------------------------------------------------------ Snapshot

std::uint64_t Snapshot::doc_count() const {
    std::uint64_t n = 0;
    for (const auto& s : segments_) n += s.core->doc_count();
    return n;
}

std::uint64_t Snapshot::live_count() const {
    std::uint64_t n = 0;
    for (const auto& s : segments_) n += s.core->doc_count() - (s.deletes ? s.deletes->count() : 0);
    return n;
}

std::optional<std::string> Snapshot::get(std::string_view id) const {
    for (auto it = segments_.rbegin(); it != segments_.rend(); ++it) {
        auto p = it->core->postings(Schema::kIdField, id, false);
        if (!p) continue;
        for (DocId d = p->next(); d != kNoMoreDocs; d = p->next())
            if (!it->is_deleted(d)) return it->core->stored(d);
    }
    return std::nullopt;
}

std::string Snapshot::stored(std::uint64_t global_doc) const {
    for (const auto& s : segments_)
        if (global_doc >= s.base && global_doc < s.base + s.core->doc_count())
            return s.core->stored(static_cast<DocId>(global_doc - s.base));
    throw Error("doc id out of range");
}

// --------------------------------------------------------------------- Index

Index::Index(std::string dir, IndexOptions opt) : dir_(std::move(dir)), opt_(std::move(opt)) {}

std::unique_ptr<Index> Index::open(const std::string& dir, IndexOptions opt) {
    if (!fs::exists(dir)) {
        if (!opt.create_if_missing) throw Error("index directory does not exist: " + dir);
        fs::create_dirs(dir);
    }
    std::unique_ptr<Index> idx(new Index(dir, std::move(opt)));
    if (idx->opt_.read_only) {
        if (!fs::exists(fs::join(dir, kManifest))) throw Error("no index in " + dir);
        idx->opt_.background_merges = false;
    } else {
        idx->lock_ = std::make_unique<fs::DirLock>(dir);
    }
    idx->load();
    if (idx->opt_.background_merges) idx->merger_ = std::thread([p = idx.get()] { p->merge_thread(); });
    return idx;
}

Index::~Index() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
    }
    merge_cv_.notify_all();
    if (merger_.joinable()) merger_.join();
    try {
        if (wal_) wal_->close();
    } catch (...) {
    }
}

void Index::load() {
    std::lock_guard<std::mutex> lk(mu_);
    std::string mpath = fs::join(dir_, kManifest);
    if (fs::exists(mpath)) {
        Manifest m = decode_manifest(mpath);
        generation_ = m.generation;
        oldest_wal_ = m.wal_gen;
        next_segment_ = m.next_segment;
        next_del_gen_ = m.next_del_gen;
        schema_ = Schema::from_json(m.schema);
        for (const auto& si : m.segments) {
            WriterSegment ws;
            ws.info = si;
            ws.core = std::make_shared<SegmentCore>(dir_, si.name, si.doc_count, opt_.verify_on_open);
            if (si.del_gen) {
                ws.deletes = std::make_shared<Bitmap>(read_deletes(dir_, si.name, si.del_gen, si.doc_count));
                ws.info.del_count = ws.deletes->count();
                committed_files_.insert(deletes_file(si.name, si.del_gen));
            }
            committed_segments_.insert(si.name);
            segments_.push_back(std::move(ws));
        }
    } else {
        if (opt_.schema) schema_ = Schema::from_json(*opt_.schema);
        oldest_wal_ = 1;
    }
    mem_ = std::make_unique<MemSegment>(schema_);
    if (opt_.read_only) {
        publish_locked();
        return;
    }
    delete_unreferenced_files();

    // Find existing logs and start a new one after the newest.
    std::uint64_t max_gen = oldest_wal_ ? oldest_wal_ - 1 : 0;
    for (const auto& name : fs::list_dir(dir_)) {
        std::uint64_t g;
        if (Wal::parse_name(name, g) && g >= oldest_wal_) max_gen = std::max(max_gen, g);
    }
    replay_wal(oldest_wal_);
    wal_ = std::make_unique<Wal>(dir_, max_gen + 1);
    fs::sync_dir(dir_);
    if (!fs::exists(mpath)) {
        // A brand new index: commit right away so the schema is durable.
        commit_locked();
    }
    flush_locked();
    publish_locked();
}

void Index::replay_wal(std::uint64_t from_gen) {
    std::vector<std::uint64_t> gens;
    for (const auto& name : fs::list_dir(dir_)) {
        std::uint64_t g;
        if (Wal::parse_name(name, g) && g >= from_gen) gens.push_back(g);
    }
    std::sort(gens.begin(), gens.end());
    for (auto g : gens) {
        for (auto& rec : Wal::read(fs::join(dir_, Wal::file_name(g)))) {
            try {
                if (rec.op == Wal::Op::Add)
                    add_locked(json::parse(rec.payload), false);
                else
                    remove_locked(rec.payload, false);
                ++counters_.wal_records_replayed;
            } catch (const fs::InjectedFault&) {
                throw;
            } catch (const Error&) {
                // A record that was valid when logged should replay; skip
                // anything else rather than refusing to open the index.
            }
        }
    }
}

void Index::delete_unreferenced_files() {
    std::set<std::string> keep = {kManifest, "LOCK"};
    for (const auto& s : segments_) {
        for (const char* ext : kSegmentExtensions) keep.insert(segment_file(s.info.name, ext));
        if (s.info.del_gen) keep.insert(deletes_file(s.info.name, s.info.del_gen));
    }
    for (const auto& name : fs::list_dir(dir_)) {
        if (keep.count(name)) continue;
        std::uint64_t g;
        if (Wal::parse_name(name, g)) {
            if (g < oldest_wal_) std::remove(fs::join(dir_, name).c_str());
            continue;
        }
        if (name[0] == '_' || name == std::string(kManifest) + ".tmp") std::remove(fs::join(dir_, name).c_str());
    }
}

std::string Index::new_segment_name() {
    return "_" + base36(next_segment_++);
}

Bitmap& Index::writable_deletes(WriterSegment& s) {
    if (!s.deletes)
        s.deletes = std::make_shared<Bitmap>(s.info.doc_count);
    else if (s.deletes.use_count() > 1)
        s.deletes = std::make_shared<Bitmap>(*s.deletes);
    return *s.deletes;
}

bool Index::delete_in_segments(std::string_view id) {
    bool found = false;
    for (auto& s : segments_) {
        auto p = s.core->postings(Schema::kIdField, id, false);
        if (!p) continue;
        for (DocId d = p->next(); d != kNoMoreDocs; d = p->next()) {
            if (s.deletes && s.deletes->test(d)) continue;
            writable_deletes(s).set(d);
            s.info.del_count = s.deletes->count();
            s.deletes_dirty = true;
            found = true;
        }
    }
    return found;
}

void Index::add_locked(const json::Value& doc, bool log) {
    std::size_t nfields = schema_.fields().size();
    AnalyzedDoc ad = schema_.analyze(doc);
    if (schema_.fields().size() != nfields) schema_changed_ = true;
    if (log) wal_->append(Wal::Op::Add, ad.source);
    delete_in_segments(ad.id);
    mem_->add(ad);
    dirty_ = true;
    maybe_flush_locked();
}

bool Index::remove_locked(std::string_view id, bool log) {
    if (log) wal_->append(Wal::Op::Delete, id);
    bool found = mem_->remove(id);
    found = delete_in_segments(id) || found;
    dirty_ = true;
    return found;
}

void Index::check_writable() const {
    if (opt_.read_only) throw Error("index is open read-only");
}

void Index::add(const json::Value& doc) {
    check_writable();
    std::lock_guard<std::mutex> lk(mu_);
    add_locked(doc, true);
    if (opt_.wal_sync == WalSync::EveryWrite)
        wal_->sync();
    else
        wal_->flush();
}

std::vector<std::pair<std::size_t, std::string>> Index::add_batch(const std::vector<json::Value>& docs) {
    check_writable();
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<std::pair<std::size_t, std::string>> errors;
    for (std::size_t i = 0; i < docs.size(); ++i) {
        try {
            add_locked(docs[i], true);
        } catch (const fs::InjectedFault&) {
            throw;
        } catch (const CorruptionError&) {
            throw;
        } catch (const Error& e) {
            errors.emplace_back(i, e.what());
        }
    }
    if (opt_.wal_sync == WalSync::EveryWrite)
        wal_->sync();
    else
        wal_->flush();
    return errors;
}

bool Index::remove(std::string_view id) {
    check_writable();
    std::lock_guard<std::mutex> lk(mu_);
    bool found = remove_locked(id, true);
    if (opt_.wal_sync == WalSync::EveryWrite)
        wal_->sync();
    else
        wal_->flush();
    return found;
}

void Index::maybe_flush_locked() {
    if (mem_->ram_bytes() >= opt_.ram_buffer_bytes ||
        (opt_.max_buffered_docs && mem_->doc_count() >= opt_.max_buffered_docs))
        flush_locked();
}

void Index::flush_locked() {
    if (mem_->empty()) return;
    std::string name = new_segment_name();
    Bitmap dels;
    SegmentInfo info = mem_->flush(dir_, name, true, dels);
    WriterSegment ws;
    ws.info = info;
    ws.core = std::make_shared<SegmentCore>(dir_, name, info.doc_count, false);
    if (dels.any()) {
        ws.deletes = std::make_shared<Bitmap>(std::move(dels));
        ws.deletes_dirty = true;
    }
    segments_.push_back(std::move(ws));
    mem_ = std::make_unique<MemSegment>(schema_);
    ++counters_.flushes;
    if (opt_.background_merges) {
        merge_requested_ = true;
        merge_cv_.notify_all();
    }
}

void Index::publish_locked() {
    auto snap = std::make_shared<Snapshot>();
    if (schema_changed_ || !schema_snapshot_) {
        schema_snapshot_ = std::make_shared<const Schema>(schema_);
        schema_changed_ = false;
    }
    snap->schema_ = schema_snapshot_;
    DocId base = 0;
    for (const auto& s : segments_) {
        Snapshot::Segment seg;
        seg.core = s.core;
        if (s.deletes && s.deletes->any()) seg.deletes = s.deletes;
        seg.base = base;
        base += s.info.doc_count;
        snap->segments_.push_back(std::move(seg));
    }
    std::lock_guard<std::mutex> sl(snap_mu_);
    snap->version_ = ++snapshot_version_;
    snapshot_ = std::move(snap);
}

void Index::refresh() {
    if (opt_.read_only) return;
    std::lock_guard<std::mutex> lk(mu_);
    flush_locked();
    publish_locked();
}

std::shared_ptr<const Snapshot> Index::snapshot() const {
    std::lock_guard<std::mutex> sl(snap_mu_);
    return snapshot_;
}

void Index::commit() {
    check_writable();
    std::lock_guard<std::mutex> lk(mu_);
    commit_locked();
}

void Index::retire_segment(WriterSegment& s) {
    if (committed_segments_.count(s.info.name))
        retired_.emplace_back(s.info.name, s.core);
    else
        s.core->mark_obsolete();
}

void Index::commit_locked() {
    flush_locked();
    std::set<std::string> files;
    for (auto& s : segments_) {
        if (s.deletes_dirty) {
            if (s.deletes && s.deletes->any()) {
                std::uint64_t gen = next_del_gen_++;
                write_deletes(dir_, s.info.name, gen, *s.deletes, true);
                s.info.del_gen = gen;
            } else {
                s.info.del_gen = 0;
            }
            s.deletes_dirty = false;
        }
        if (s.info.del_gen) files.insert(deletes_file(s.info.name, s.info.del_gen));
    }

    std::uint64_t new_wal = wal_ ? wal_->gen() + 1 : 1;
    auto next_wal = std::make_unique<Wal>(dir_, new_wal);
    fs::sync_dir(dir_);

    Manifest m;
    m.generation = generation_ + 1;
    m.wal_gen = new_wal;
    m.next_segment = next_segment_;
    m.next_del_gen = next_del_gen_;
    m.schema = schema_.to_json();
    for (const auto& s : segments_) m.segments.push_back(s.info);
    fs::write_atomic(fs::join(dir_, kManifest), encode_manifest(m));

    // The new commit point is durable. Clean up what it no longer needs.
    generation_ = m.generation;
    if (wal_) wal_->close();
    wal_ = std::move(next_wal);
    for (const auto& name : fs::list_dir(dir_)) {
        std::uint64_t g;
        if (Wal::parse_name(name, g) && g < new_wal) fs::remove(fs::join(dir_, name));
    }
    oldest_wal_ = new_wal;
    for (const auto& f : committed_files_)
        if (!files.count(f)) fs::remove(fs::join(dir_, f));
    committed_files_ = files;
    std::set<std::string> live;
    for (const auto& s : segments_) live.insert(s.info.name);
    for (auto& [name, weak] : retired_) {
        if (live.count(name)) continue;
        if (auto core = weak.lock()) {
            core->mark_obsolete();
        } else {
            for (const char* ext : kSegmentExtensions) fs::remove(fs::join(dir_, segment_file(name, ext)));
        }
    }
    retired_.clear();
    committed_segments_ = live;
    dirty_ = false;
}

IndexStats Index::stats() const {
    std::lock_guard<std::mutex> lk(mu_);
    IndexStats st = counters_;
    for (const auto& s : segments_) {
        IndexStats::Seg x;
        x.name = s.info.name;
        x.docs = s.info.doc_count;
        x.deleted = s.deletes ? s.deletes->count() : 0;
        x.bytes = s.core->size_bytes();
        x.committed = committed_segments_.count(s.info.name) > 0;
        st.docs += x.docs;
        st.deleted += x.deleted;
        st.bytes += x.bytes;
        st.segments.push_back(x);
    }
    st.buffered_docs = mem_->doc_count();
    st.commit_generation = generation_;
    return st;
}

Schema Index::schema() const {
    std::lock_guard<std::mutex> lk(mu_);
    return schema_;
}

// ------------------------------------------------------------------- merges

std::vector<MergeCandidate> Index::candidates_locked() const {
    std::vector<MergeCandidate> out;
    for (const auto& s : segments_) {
        if (s.merging) continue;
        MergeCandidate c;
        c.name = s.info.name;
        c.size_bytes = s.core->size_bytes();
        c.doc_count = s.info.doc_count;
        c.del_count = s.deletes ? s.deletes->count() : 0;
        out.push_back(c);
    }
    return out;
}

std::optional<Index::RunningMerge> Index::pick_merge_locked(bool forced, std::size_t max_segments) {
    std::vector<std::string> names;
    if (forced) {
        // Forced merges consider every segment; none may be merging.
        names = find_forced_merge(candidates_locked(), max_segments);
    } else {
        auto merges = find_merges(candidates_locked(), opt_.merge);
        if (!merges.empty()) names = merges.front();
    }
    if (names.empty()) return std::nullopt;
    RunningMerge m;
    m.names = names;
    for (const auto& n : names) {
        for (auto& s : segments_) {
            if (s.info.name != n) continue;
            s.merging = true;
            MergeSource src;
            src.core = s.core;
            if (s.deletes) src.deletes = s.deletes;
            m.sources.push_back(src);
        }
    }
    // Keep sources in index order so doc order is preserved.
    std::vector<std::pair<std::size_t, std::size_t>> order;
    for (std::size_t i = 0; i < m.names.size(); ++i)
        for (std::size_t k = 0; k < segments_.size(); ++k)
            if (segments_[k].info.name == m.names[i]) order.emplace_back(k, i);
    std::sort(order.begin(), order.end());
    RunningMerge sorted;
    for (auto& [k, i] : order) {
        sorted.names.push_back(m.names[i]);
        sorted.sources.push_back(m.sources[i]);
    }
    return sorted;
}

void Index::run_merge(RunningMerge m) {
    std::string name;
    std::shared_ptr<const Schema> schema;
    {
        std::lock_guard<std::mutex> lk(mu_);
        name = new_segment_name();
        schema = std::make_shared<const Schema>(schema_);
    }
    MergeResult res;
    try {
        res = merge_segments(dir_, name, m.sources, *schema, true);
    } catch (...) {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& s : segments_)
            if (std::find(m.names.begin(), m.names.end(), s.info.name) != m.names.end()) s.merging = false;
        throw;
    }
    std::shared_ptr<SegmentCore> core;
    if (res.info.doc_count > 0) core = std::make_shared<SegmentCore>(dir_, name, res.info.doc_count, false);

    std::lock_guard<std::mutex> lk(mu_);
    // Carry over deletes that happened while the merge ran.
    Bitmap nb(res.info.doc_count);
    std::size_t insert_at = segments_.size();
    for (std::size_t i = 0; i < m.names.size(); ++i) {
        for (std::size_t k = 0; k < segments_.size(); ++k) {
            auto& s = segments_[k];
            if (s.info.name != m.names[i]) continue;
            insert_at = std::min(insert_at, k);
            const Bitmap* now = s.deletes.get();
            const Bitmap* then = m.sources[i].deletes.get();
            if (now) {
                for (DocId d = 0; d < s.info.doc_count; ++d) {
                    if (now->test(d) && !(then && then->test(d))) {
                        std::int64_t nd = res.docmap[i][d];
                        if (nd >= 0) nb.set(static_cast<DocId>(nd));
                    }
                }
            }
        }
    }
    std::vector<WriterSegment> kept;
    for (auto& s : segments_) {
        if (std::find(m.names.begin(), m.names.end(), s.info.name) != m.names.end())
            retire_segment(s);
        else
            kept.push_back(std::move(s));
    }
    if (core) {
        WriterSegment ws;
        ws.info = res.info;
        ws.core = core;
        if (nb.any()) {
            ws.deletes = std::make_shared<Bitmap>(std::move(nb));
            ws.info.del_count = ws.deletes->count();
            ws.deletes_dirty = true;
        }
        // insert_at counted positions in the old list; recompute in kept.
        std::size_t before = 0;
        for (std::size_t k = 0; k < insert_at; ++k)
            if (std::find(m.names.begin(), m.names.end(), segments_[k].info.name) == m.names.end()) ++before;
        kept.insert(kept.begin() + static_cast<std::ptrdiff_t>(std::min(before, kept.size())), std::move(ws));
    } else {
        // Everything was deleted: nothing to add. Remove the empty files.
        for (const char* ext : kSegmentExtensions) std::remove(fs::join(dir_, segment_file(name, ext)).c_str());
    }
    segments_ = std::move(kept);
    dirty_ = true;
    ++counters_.merges_done;
}

void Index::merge_thread() {
    std::unique_lock<std::mutex> lk(mu_);
    while (!stop_) {
        merge_cv_.wait(lk, [&] { return stop_ || merge_requested_; });
        if (stop_) break;
        merge_requested_ = false;
        while (!stop_) {
            auto m = pick_merge_locked(false, 0);
            if (!m) break;
            ++merges_running_;
            lk.unlock();
            try {
                run_merge(std::move(*m));
            } catch (const std::exception& e) {
                lk.lock();
                merge_error_ = e.what();
                --merges_running_;
                break;
            }
            lk.lock();
            --merges_running_;
        }
        merge_done_cv_.notify_all();
    }
    merge_done_cv_.notify_all();
}

void Index::wait_for_merges() {
    std::unique_lock<std::mutex> lk(mu_);
    if (!opt_.background_merges) return;
    merge_done_cv_.wait(lk, [&] { return stop_ || (merges_running_ == 0 && !merge_requested_); });
}

void Index::force_merge(std::size_t max_segments) {
    check_writable();
    std::unique_lock<std::mutex> lk(mu_);
    for (;;) {
        merge_done_cv_.wait(lk, [&] { return merges_running_ == 0; });
        auto m = pick_merge_locked(true, max_segments);
        if (!m) break;
        ++merges_running_;
        lk.unlock();
        try {
            run_merge(std::move(*m));
        } catch (...) {
            lk.lock();
            --merges_running_;
            merge_done_cv_.notify_all();
            throw;
        }
        lk.lock();
        --merges_running_;
        merge_done_cv_.notify_all();
    }
}

// -------------------------------------------------------------------- check

std::vector<std::string> Index::check(const std::string& dir) {
    std::vector<std::string> problems;
    std::string mpath = fs::join(dir, kManifest);
    if (!fs::exists(mpath)) {
        problems.push_back("no manifest in " + dir);
        return problems;
    }
    Manifest m;
    try {
        m = decode_manifest(mpath);
        Schema::from_json(m.schema);
    } catch (const std::exception& e) {
        problems.push_back(std::string("manifest: ") + e.what());
        return problems;
    }
    for (const auto& si : m.segments) {
        try {
            SegmentCore core(dir, si.name, si.doc_count, true);
            core.verify();
            if (si.del_gen) {
                Bitmap b = read_deletes(dir, si.name, si.del_gen, si.doc_count);
                if (b.count() != si.del_count) problems.push_back(si.name + ": delete count differs from manifest");
            }
        } catch (const std::exception& e) {
            problems.push_back(si.name + ": " + e.what());
        }
    }
    for (const auto& name : fs::list_dir(dir)) {
        std::uint64_t g;
        if (!Wal::parse_name(name, g) || g < m.wal_gen) continue;
        std::size_t ignored = 0;
        try {
            Wal::read(fs::join(dir, name), &ignored);
            if (ignored)
                problems.push_back(name + ": " + std::to_string(ignored) + " bytes of torn records at the end");
        } catch (const std::exception& e) {
            problems.push_back(name + ": " + e.what());
        }
    }
    return problems;
}

}  // namespace tarn
