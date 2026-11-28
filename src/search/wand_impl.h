#pragma once

// Block-max WAND (Ding and Suel, 2011). See docs/internals.md.

#include <algorithm>
#include <vector>

namespace tarn {

template <class Collect, class Threshold>
void block_max_wand(std::vector<Scorer*>& subs, Collect&& collect, Threshold&& threshold) {
    // Bounds are padded slightly so floating point rounding can never make
    // a bound smaller than a real score.
    auto pad = [](double x) { return x * (1.0 + 1e-9) + 1e-12; };
    std::vector<Scorer*> s;
    for (Scorer* x : subs)
        if (x->next() != kNoMoreDocs) s.push_back(x);
    std::vector<double> ub;
    for (;;) {
        s.erase(std::remove_if(s.begin(), s.end(), [](Scorer* x) { return x->doc() == kNoMoreDocs; }), s.end());
        if (s.empty()) return;
        std::sort(s.begin(), s.end(), [](Scorer* a, Scorer* b) { return a->doc() < b->doc(); });
        double theta = threshold();
        double acc = 0;
        std::size_t p = s.size();
        for (std::size_t i = 0; i < s.size(); ++i) {
            acc += pad(s[i]->max_score());
            if (acc > theta) {
                p = i;
                break;
            }
        }
        if (p == s.size()) return;  // nothing left can beat the threshold
        DocId d = s[p]->doc();
        while (p + 1 < s.size() && s[p + 1]->doc() == d) ++p;

        // Block-max check over the scorers that can contribute to d.
        double bsum = 0;
        DocId end = kNoMoreDocs;
        for (std::size_t i = 0; i <= p; ++i) {
            s[i]->shallow_advance(d);
            bsum += pad(s[i]->block_max());
            end = std::min(end, s[i]->block_end());
        }
        if (bsum <= theta) {
            DocId next = end == kNoMoreDocs ? kNoMoreDocs : end + 1;
            if (p + 1 < s.size()) next = std::min(next, s[p + 1]->doc());
            if (next <= d) next = d + 1;
            for (std::size_t i = 0; i <= p; ++i)
                if (s[i]->doc() < next) s[i]->advance(next);
            continue;
        }
        if (s[0]->doc() == d) {
            double score = 0;
            for (std::size_t i = 0; i <= p; ++i) score += s[i]->score();
            collect(d, score);
            for (std::size_t i = 0; i <= p; ++i) s[i]->next();
        } else {
            for (std::size_t i = 0; i < p; ++i)
                if (s[i]->doc() < d) s[i]->advance(d);
        }
    }
}

}  // namespace tarn
