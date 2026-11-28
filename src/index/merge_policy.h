#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace tarn {

struct MergePolicyOptions {
    std::size_t segments_per_tier = 10;
    std::size_t max_merge_at_once = 10;
    std::uint64_t floor_segment_bytes = 2ull << 20;
    std::uint64_t max_segment_bytes = 5ull << 30;
    double deletes_pct_allowed = 33.0;
};

struct MergeCandidate {
    std::string name;
    std::uint64_t size_bytes = 0;
    std::uint32_t doc_count = 0;
    std::uint32_t del_count = 0;
};

// Tiered merge policy, modeled on the idea behind Lucene's
// TieredMergePolicy: segments are grouped into size tiers that grow by
// max_merge_at_once; when the index has more segments than the tiers
// allow, the cheapest set of similar sized segments is merged. Segments
// with too many deleted documents are rewritten on their own.
//
// Returns zero or more disjoint merges (each a list of segment names).
std::vector<std::vector<std::string>> find_merges(const std::vector<MergeCandidate>& segments,
                                                  const MergePolicyOptions& opt);

// Merges for force_merge(max_segments): merges the smallest segments until
// at most max_segments remain (one merge per call, at most
// max_merge_at_once segments, or all when max_segments == 1).
std::vector<std::string> find_forced_merge(const std::vector<MergeCandidate>& segments, std::size_t max_segments);

}  // namespace tarn
