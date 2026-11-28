#include "search/scorer.h"

#include <algorithm>

namespace tarn {

// --------------------------------------------------------------- TermScorer

TermScorer::TermScorer(std::unique_ptr<PostingsIterator> it, double weight, double avg_len, NormsView norms, Bm25 bm25)
    : it_(std::move(it)), weight_(weight), avg_len_(avg_len), norms_(norms), bm25_(bm25) {
    max_ = weight_ * bm25_.tf_norm(it_->term_max_tf(), it_->term_min_len(), avg_len_);
}

double TermScorer::score() {
    return weight_ * bm25_.tf_norm(it_->freq(), norms_.get(it_->doc()), avg_len_);
}

double TermScorer::block_max() const {
    if (it_->block_last_doc() == kNoMoreDocs) return 0;
    return weight_ * bm25_.tf_norm(it_->block_max_tf(), it_->block_min_len(), avg_len_);
}

// ------------------------------------------------------------- PhraseScorer

PhraseScorer::PhraseScorer(std::vector<std::unique_ptr<PostingsIterator>> its, std::vector<std::uint32_t> offsets,
                           std::uint32_t slop, double weight, double avg_len, NormsView norms, Bm25 bm25)
    : its_(std::move(its)),
      offsets_(std::move(offsets)),
      slop_(slop),
      weight_(weight),
      avg_len_(avg_len),
      norms_(norms),
      bm25_(bm25) {}

std::uint64_t PhraseScorer::cost() const {
    std::uint64_t c = ~0ull;
    for (const auto& it : its_) c = std::min<std::uint64_t>(c, it->df());
    return c;
}

DocId PhraseScorer::align(DocId target) {
    if (order_.empty()) {
        // Lead with the rarest term.
        for (std::size_t i = 0; i < its_.size(); ++i) order_.push_back(i);
        std::sort(order_.begin(), order_.end(),
                  [&](std::size_t a, std::size_t b) { return its_[a]->df() < its_[b]->df(); });
    }
    // Leapfrog until all iterators agree, then check positions.
    for (;;) {
        DocId d = its_[order_[0]]->advance(target);
        if (d == kNoMoreDocs) return doc_ = kNoMoreDocs;
        bool agree = true;
        for (std::size_t k = 1; k < its_.size(); ++k) {
            DocId o = its_[order_[k]]->advance(d);
            if (o == kNoMoreDocs) return doc_ = kNoMoreDocs;
            if (o != d) {
                target = o;
                agree = false;
                break;
            }
        }
        if (!agree) continue;
        doc_ = d;
        freq_ = compute_freq();
        if (freq_ > 0) return doc_;
        target = d + 1;
    }
}

DocId PhraseScorer::next() {
    if (doc_ == kNoMoreDocs) return doc_;
    if (first_) {
        first_ = false;
        return align(0);
    }
    return align(doc_ + 1);
}

DocId PhraseScorer::advance(DocId t) {
    if (doc_ == kNoMoreDocs) return doc_;
    if (!first_ && doc_ >= t) return doc_;
    first_ = false;
    return align(t);
}

std::uint32_t PhraseScorer::compute_freq() {
    // Positions of the first term anchor the phrase; every other term needs
    // an occurrence within slop of its expected position.
    // positions() returns a reference that stays valid until the same
    // iterator moves, so no copies are needed.
    pos_.resize(its_.size());
    for (std::size_t i = 0; i < its_.size(); ++i) pos_[i] = &its_[i]->positions();
    const auto& pos = pos_;
    std::uint32_t freq = 0;
    for (std::uint32_t s : *pos[0]) {
        bool ok = true;
        for (std::size_t i = 1; i < its_.size() && ok; ++i) {
            std::int64_t want = static_cast<std::int64_t>(s) + offsets_[i] - offsets_[0];
            std::int64_t lo = want - slop_;
            std::int64_t hi = want + slop_;
            if (hi < 0) {
                ok = false;
                break;
            }
            auto it = std::lower_bound(pos[i]->begin(), pos[i]->end(),
                                       static_cast<std::uint32_t>(std::max<std::int64_t>(lo, 0)));
            ok = it != pos[i]->end() && static_cast<std::int64_t>(*it) <= hi;
        }
        if (ok) ++freq;
    }
    return freq;
}

double PhraseScorer::score() {
    return weight_ * bm25_.tf_norm(freq_, norms_.get(doc_), avg_len_);
}

// ------------------------------------------------------------- BitsetScorer

BitsetScorer::BitsetScorer(Bitmap bits, double score) : bits_(std::move(bits)), score_(score) {}

DocId BitsetScorer::next() {
    return advance(started_ ? doc_ + 1 : 0);
}

DocId BitsetScorer::advance(DocId t) {
    if (started_ && doc_ == kNoMoreDocs) return doc_;
    if (started_ && doc_ >= t) return doc_;
    started_ = true;
    for (DocId d = t; d < bits_.size(); ++d)
        if (bits_.test(d)) return doc_ = d;
    return doc_ = kNoMoreDocs;
}

// -------------------------------------------------------------- RangeScorer

RangeScorer::RangeScorer(std::uint32_t n, const NumericValues* nv, double lo, double hi, bool lo_incl, bool hi_incl,
                         double score)
    : n_(n), nv_(nv), lo_(lo), hi_(hi), lo_incl_(lo_incl), hi_incl_(hi_incl), score_(score) {}

RangeScorer::RangeScorer(std::uint32_t n, const KeywordValues* kv, std::int64_t lo_ord, std::int64_t hi_ord,
                         double score)
    : n_(n), kv_(kv), lo_ord_(lo_ord), hi_ord_(hi_ord), score_(score) {}

bool RangeScorer::matches(DocId d) const {
    if (nv_) {
        if (!nv_->has(d)) return false;
        double v = nv_->get(d);
        if (lo_incl_ ? v < lo_ : v <= lo_) return false;
        if (hi_incl_ ? v > hi_ : v >= hi_) return false;
        return true;
    }
    std::int64_t o = kv_->ord(d);
    return o >= 0 && o >= lo_ord_ && o <= hi_ord_;
}

DocId RangeScorer::advance(DocId t) {
    if (started_ && doc_ == kNoMoreDocs) return doc_;
    if (started_ && doc_ >= t) return doc_;
    started_ = true;
    for (DocId d = t; d < n_; ++d)
        if (matches(d)) return doc_ = d;
    return doc_ = kNoMoreDocs;
}

// -------------------------------------------------------- ConjunctionScorer

ConjunctionScorer::ConjunctionScorer(std::vector<ScorerPtr> required, std::vector<ScorerPtr> filters)
    : required_(std::move(required)), filters_(std::move(filters)) {
    for (auto& s : required_) all_.push_back(s.get());
    for (auto& s : filters_) all_.push_back(s.get());
    std::sort(all_.begin(), all_.end(), [](Scorer* a, Scorer* b) { return a->cost() < b->cost(); });
}

DocId ConjunctionScorer::align(DocId target) {
    for (;;) {
        DocId d = all_[0]->advance(target);
        if (d == kNoMoreDocs) return doc_ = kNoMoreDocs;
        bool agree = true;
        for (std::size_t i = 1; i < all_.size(); ++i) {
            DocId o = all_[i]->advance(d);
            if (o == kNoMoreDocs) return doc_ = kNoMoreDocs;
            if (o != d) {
                target = o;
                agree = false;
                break;
            }
        }
        if (agree) return doc_ = d;
    }
}

DocId ConjunctionScorer::next() {
    if (doc_ == kNoMoreDocs) return doc_;
    return align(started_ ? doc_ + 1 : (started_ = true, 0));
}

DocId ConjunctionScorer::advance(DocId t) {
    if (doc_ == kNoMoreDocs) return doc_;
    if (started_ && doc_ >= t) return doc_;
    started_ = true;
    return align(t);
}

double ConjunctionScorer::score() {
    double s = 0;
    for (auto& r : required_) s += r->score();
    return s;
}

double ConjunctionScorer::max_score() const {
    double s = 0;
    for (const auto& r : required_) s += r->max_score();
    return s;
}

void ConjunctionScorer::shallow_advance(DocId t) {
    for (auto& r : required_) r->shallow_advance(t);
}

DocId ConjunctionScorer::block_end() const {
    DocId e = kNoMoreDocs;
    for (const auto& r : required_) e = std::min(e, r->block_end());
    return e;
}

double ConjunctionScorer::block_max() const {
    double s = 0;
    for (const auto& r : required_) s += r->block_max();
    return s;
}

std::uint64_t ConjunctionScorer::cost() const {
    return all_.empty() ? 0 : all_[0]->cost();
}

// -------------------------------------------------------- DisjunctionScorer

DisjunctionScorer::DisjunctionScorer(std::vector<ScorerPtr> subs) : subs_(std::move(subs)) {}

DocId DisjunctionScorer::current_min() const {
    DocId m = kNoMoreDocs;
    for (const auto& s : subs_) m = std::min(m, s->doc());
    return m;
}

DocId DisjunctionScorer::next() {
    if (!started_) {
        started_ = true;
        for (auto& s : subs_) s->next();
        return doc_ = current_min();
    }
    if (doc_ == kNoMoreDocs) return doc_;
    for (auto& s : subs_)
        if (s->doc() == doc_) s->next();
    return doc_ = current_min();
}

DocId DisjunctionScorer::advance(DocId t) {
    if (started_ && (doc_ == kNoMoreDocs || doc_ >= t)) return doc_;
    started_ = true;
    for (auto& s : subs_) s->advance(t);
    return doc_ = current_min();
}

double DisjunctionScorer::score() {
    double sum = 0;
    for (auto& s : subs_)
        if (s->doc() == doc_) sum += s->score();
    return sum;
}

double DisjunctionScorer::max_score() const {
    double sum = 0;
    for (const auto& s : subs_) sum += s->max_score();
    return sum;
}

void DisjunctionScorer::shallow_advance(DocId t) {
    for (auto& s : subs_) s->shallow_advance(t);
}

DocId DisjunctionScorer::block_end() const {
    DocId e = kNoMoreDocs;
    for (const auto& s : subs_) e = std::min(e, s->block_end());
    return e;
}

double DisjunctionScorer::block_max() const {
    double sum = 0;
    for (const auto& s : subs_) sum += s->block_max();
    return sum;
}

std::uint64_t DisjunctionScorer::cost() const {
    std::uint64_t c = 0;
    for (const auto& s : subs_) c += s->cost();
    return c;
}

// ------------------------------------------------------------ ReqExcl/ReqOpt

DocId ReqExclScorer::skip_excluded(DocId d) {
    while (d != kNoMoreDocs) {
        DocId e;
        if (!excl_started_ || excl_->doc() < d) {
            excl_started_ = true;
            e = excl_->advance(d);
        } else {
            e = excl_->doc();
        }
        if (e != d) return d;
        d = req_->next();
    }
    return d;
}

double ReqOptScorer::score() {
    double s = req_->score();
    DocId d = req_->doc();
    DocId o;
    if (!opt_started_ || opt_->doc() < d) {
        opt_started_ = true;
        o = opt_->advance(d);
    } else {
        o = opt_->doc();
    }
    if (o == d) s += opt_->score();
    return s;
}

}  // namespace tarn
