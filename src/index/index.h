#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "index/merge_policy.h"
#include "index/merger.h"
#include "index/schema.h"
#include "index/segment.h"
#include "index/wal.h"
#include "util/json.h"

namespace tarn {

enum class WalSync {
    EveryWrite,  // fsync the log after every add/remove call (or batch)
    OnCommit,    // the log is only fsynced at commit; a crash may lose recent writes
};

struct IndexOptions {
    std::size_t ram_buffer_bytes = 64ull << 20;  // flush the buffer above this size
    std::uint32_t max_buffered_docs = 0;         // 0 = no limit
    WalSync wal_sync = WalSync::EveryWrite;
    bool background_merges = true;
    MergePolicyOptions merge;
    bool verify_on_open = false;        // checksum every segment file on open
    std::optional<json::Value> schema;  // used when creating a new index
    bool create_if_missing = true;
    // Open the last commit for reading only: no lock, no log replay, no
    // writes. Changes made after the last commit are not visible.
    bool read_only = false;
};

// A point-in-time view of the index. Immutable and safe to share between
// threads; holding it keeps its segment files alive.
class Snapshot {
public:
    struct Segment {
        std::shared_ptr<SegmentCore> core;
        std::shared_ptr<const Bitmap> deletes;  // null when no deletes
        DocId base = 0;                         // first global doc id
        bool is_deleted(DocId d) const { return deletes && deletes->test(d); }
    };

    const std::vector<Segment>& segments() const { return segments_; }
    const Schema& schema() const { return *schema_; }
    std::uint64_t version() const { return version_; }
    std::uint64_t doc_count() const;  // including deleted
    std::uint64_t live_count() const;

    // Stored source of the live document with this id.
    std::optional<std::string> get(std::string_view id) const;
    // Stored source by global doc id.
    std::string stored(std::uint64_t global_doc) const;

private:
    friend class Index;
    std::vector<Segment> segments_;
    std::shared_ptr<const Schema> schema_;
    std::uint64_t version_ = 0;
};

struct IndexStats {
    struct Seg {
        std::string name;
        std::uint32_t docs = 0;
        std::uint32_t deleted = 0;
        std::uint64_t bytes = 0;
        bool committed = false;
    };
    std::vector<Seg> segments;
    std::uint64_t docs = 0;
    std::uint64_t deleted = 0;
    std::uint32_t buffered_docs = 0;
    std::uint64_t bytes = 0;
    std::uint64_t commit_generation = 0;
    std::uint64_t merges_done = 0;
    std::uint64_t flushes = 0;
    std::uint64_t wal_records_replayed = 0;
};

// The index writer and reader manager for one directory.
//
// Writes go to the WAL and an in-memory buffer. refresh() turns the buffer
// into a segment and publishes a new Snapshot (near-real-time search).
// commit() makes the current state durable with a new manifest. A
// background thread merges segments using the tiered merge policy.
class Index {
public:
    static std::unique_ptr<Index> open(const std::string& dir, IndexOptions opt = {});
    ~Index();
    Index(const Index&) = delete;
    Index& operator=(const Index&) = delete;

    // Adds or replaces (by "id") one document.
    void add(const json::Value& doc);
    // Adds or replaces several documents with a single log sync.
    // Documents that fail validation are skipped; their positions and
    // error messages are returned.
    std::vector<std::pair<std::size_t, std::string>> add_batch(const std::vector<json::Value>& docs);
    // Deletes by id. Returns true if a live document was found.
    bool remove(std::string_view id);

    void refresh();
    void commit();
    // Merges until at most max_segments remain. Waits for running merges.
    void force_merge(std::size_t max_segments);
    void wait_for_merges();

    std::shared_ptr<const Snapshot> snapshot() const;
    IndexStats stats() const;
    Schema schema() const;
    const std::string& dir() const { return dir_; }

    // Verifies every committed file (checksums and structure). Returns a
    // list of problems; empty means the index is healthy.
    static std::vector<std::string> check(const std::string& dir);

private:
    struct WriterSegment {
        SegmentInfo info;
        std::shared_ptr<SegmentCore> core;
        std::shared_ptr<Bitmap> deletes;  // shared with snapshots; copied on write
        bool deletes_dirty = false;
        bool merging = false;
    };
    struct RunningMerge {
        std::vector<std::string> names;
        std::vector<MergeSource> sources;
    };

    Index(std::string dir, IndexOptions opt);
    void load();
    void check_writable() const;
    void replay_wal(std::uint64_t from_gen);
    void delete_unreferenced_files();
    void add_locked(const json::Value& doc, bool log);
    bool remove_locked(std::string_view id, bool log);
    bool delete_in_segments(std::string_view id);
    void flush_locked();
    void maybe_flush_locked();
    void publish_locked();
    void commit_locked();
    std::string new_segment_name();
    Bitmap& writable_deletes(WriterSegment& s);
    void retire_segment(WriterSegment& s);
    // Merges
    void merge_thread();
    std::optional<RunningMerge> pick_merge_locked(bool forced, std::size_t max_segments);
    void run_merge(RunningMerge m);
    std::vector<MergeCandidate> candidates_locked() const;

    std::string dir_;
    IndexOptions opt_;
    std::unique_ptr<fs::DirLock> lock_;

    mutable std::mutex mu_;
    Schema schema_;
    bool schema_changed_ = true;
    std::shared_ptr<const Schema> schema_snapshot_;
    std::unique_ptr<MemSegment> mem_;
    std::vector<WriterSegment> segments_;
    std::unique_ptr<Wal> wal_;
    std::uint64_t oldest_wal_ = 1;  // oldest log still needed for recovery
    std::uint64_t next_segment_ = 1;
    std::uint64_t next_del_gen_ = 1;
    std::uint64_t generation_ = 0;
    std::set<std::string> committed_segments_;
    std::set<std::string> committed_files_;
    std::vector<std::pair<std::string, std::weak_ptr<SegmentCore>>> retired_;
    bool dirty_ = false;  // changes since last commit
    IndexStats counters_;

    mutable std::mutex snap_mu_;
    std::shared_ptr<const Snapshot> snapshot_;
    std::uint64_t snapshot_version_ = 0;

    std::condition_variable merge_cv_;
    std::condition_variable merge_done_cv_;
    std::thread merger_;
    bool stop_ = false;
    bool merge_requested_ = false;
    int merges_running_ = 0;
    std::string merge_error_;
};

}  // namespace tarn
