#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "index/schema.h"
#include "index/segment.h"
#include "util/bitmap.h"

namespace tarn {

struct MergeSource {
    std::shared_ptr<SegmentCore> core;
    std::shared_ptr<const Bitmap> deletes;  // may be null
};

struct MergeResult {
    SegmentInfo info;
    // docmap[s][old] = new doc id, or -1 if the doc was deleted.
    std::vector<std::vector<std::int64_t>> docmap;
};

// Writes a new segment containing the live documents of all sources, in
// source order. Postings are merged term by term without re-analysis.
MergeResult merge_segments(const std::string& dir, const std::string& name, const std::vector<MergeSource>& sources,
                           const Schema& schema, bool sync);

}  // namespace tarn
