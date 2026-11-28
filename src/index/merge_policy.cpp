#include "index/merge_policy.h"

#include <algorithm>
#include <cmath>

namespace tarn {

namespace {

std::uint64_t live_size(const MergeCandidate& c) {
    if (c.doc_count == 0) return 0;
    double ratio = 1.0 - static_cast<double>(c.del_count) / c.doc_count;
    return static_cast<std::uint64_t>(static_cast<double>(c.size_bytes) * ratio);
}

}  // namespace

std::vector<std::vector<std::string>> find_merges(const std::vector<MergeCandidate>& segments,
                                                  const MergePolicyOptions& opt) {
    std::vector<std::vector<std::string>> out;
    std::vector<MergeCandidate> segs;
    for (const auto& s : segments) {
        if (s.doc_count > 0 && s.del_count == s.doc_count) {
            out.push_back({s.name});  // fully deleted: drop by "merging" alone
            continue;
        }
        segs.push_back(s);
    }
    // Sort by live size, largest first.
    std::sort(segs.begin(), segs.end(), [](const auto& a, const auto& b) {
        std::uint64_t la = live_size(a), lb = live_size(b);
        return la != lb ? la > lb : a.name < b.name;
    });

    // Segments larger than half the max size are left alone unless they
    // carry many deletes.
    std::vector<MergeCandidate> eligible;
    for (const auto& s : segs) {
        double del_pct = s.doc_count ? 100.0 * s.del_count / s.doc_count : 0.0;
        if (live_size(s) > opt.max_segment_bytes / 2) {
            if (del_pct > opt.deletes_pct_allowed) out.push_back({s.name});
            continue;
        }
        eligible.push_back(s);
    }

    std::uint64_t total = 0;
    for (const auto& s : eligible) total += std::max(live_size(s), opt.floor_segment_bytes);

    // How many segments the tiers allow for this total size.
    double allowed = 0;
    double level = static_cast<double>(opt.floor_segment_bytes);
    double remaining = static_cast<double>(total);
    for (;;) {
        double count = remaining / level;
        if (count < static_cast<double>(opt.segments_per_tier)) {
            allowed += std::ceil(count);
            break;
        }
        allowed += static_cast<double>(opt.segments_per_tier);
        remaining -= static_cast<double>(opt.segments_per_tier) * level;
        level *= static_cast<double>(opt.max_merge_at_once);
    }
    allowed = std::max(allowed, static_cast<double>(opt.segments_per_tier));

    std::vector<bool> used(eligible.size(), false);
    while (true) {
        std::size_t free_count = 0;
        for (bool u : used)
            if (!u) ++free_count;
        if (static_cast<double>(free_count) <= allowed) break;

        // Score every window of consecutive (by size) unused segments.
        double best_score = 0;
        std::vector<std::size_t> best;
        for (std::size_t start = 0; start < eligible.size(); ++start) {
            if (used[start]) continue;
            std::vector<std::size_t> cand;
            std::uint64_t sum = 0;
            std::uint64_t sum_floored = 0;
            std::uint64_t biggest = 0;
            for (std::size_t i = start; i < eligible.size() && cand.size() < opt.max_merge_at_once; ++i) {
                if (used[i]) continue;
                std::uint64_t sz = live_size(eligible[i]);
                if (sum + sz > opt.max_segment_bytes) continue;
                cand.push_back(i);
                sum += sz;
                sum_floored += std::max(sz, opt.floor_segment_bytes);
                biggest = std::max(biggest, std::max(sz, opt.floor_segment_bytes));
            }
            if (cand.size() < 2) continue;
            // Lower is better: prefer merges of equal sized segments
            // (low skew) and small results.
            double skew = static_cast<double>(biggest) / static_cast<double>(sum_floored);
            double score = skew * std::pow(static_cast<double>(std::max<std::uint64_t>(sum, 1)), 0.05);
            if (best.empty() || score < best_score) {
                best_score = score;
                best = cand;
            }
        }
        if (best.empty()) break;
        std::vector<std::string> merge;
        for (auto i : best) {
            used[i] = true;
            merge.push_back(eligible[i].name);
        }
        out.push_back(std::move(merge));
    }

    // Singleton merges to expunge deletes.
    for (std::size_t i = 0; i < eligible.size(); ++i) {
        if (used[i]) continue;
        const auto& s = eligible[i];
        double del_pct = s.doc_count ? 100.0 * s.del_count / s.doc_count : 0.0;
        if (del_pct > opt.deletes_pct_allowed) out.push_back({s.name});
    }
    return out;
}

std::vector<std::string> find_forced_merge(const std::vector<MergeCandidate>& segments, std::size_t max_segments) {
    if (max_segments == 0) max_segments = 1;
    bool has_deletes = false;
    for (const auto& s : segments)
        if (s.del_count) has_deletes = true;
    if (segments.size() <= max_segments && !(max_segments == 1 && segments.size() == 1 && has_deletes)) return {};
    std::vector<MergeCandidate> segs = segments;
    std::sort(segs.begin(), segs.end(), [](const auto& a, const auto& b) { return live_size(a) < live_size(b); });
    std::size_t n = segs.size() - max_segments + 1;
    if (segments.size() <= max_segments) n = 1;
    std::vector<std::string> out;
    for (std::size_t i = 0; i < n && i < segs.size(); ++i) out.push_back(segs[i].name);
    return out;
}

}  // namespace tarn
