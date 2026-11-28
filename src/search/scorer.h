#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

#include "index/docvalues.h"
#include "index/norms.h"
#include "index/postings.h"
#include "index/types.h"
#include "util/bitmap.h"

namespace tarn {

// BM25 with the classic (k1 + 1) numerator and exact field lengths.
struct Bm25 {
    double k1 = 1.2;
    double b = 0.75;

    static double idf(double doc_count, double df) { return std::log(1.0 + (doc_count - df + 0.5) / (df + 0.5)); }
    double tf_norm(double freq, double len, double avg_len) const {
        double norm = avg_len > 0 ? (1.0 - b + b * len / avg_len) : 1.0;
        return freq * (k1 + 1.0) / (freq + k1 * norm);
    }
};

// Iterates matching documents of one segment in increasing order and
// scores them. next()/advance() must be called before doc() is valid.
class Scorer {
public:
    virtual ~Scorer() = default;
    virtual DocId doc() const = 0;
    virtual DocId next() = 0;
    virtual DocId advance(DocId target) = 0;
    virtual double score() = 0;
    // Upper bound of score() over all documents.
    virtual double max_score() const = 0;
    // Block-max support: after shallow_advance(t), block_end() is the last
    // doc of a range starting at or before t where block_max() bounds the
    // score. The default is one block covering everything.
    virtual void shallow_advance(DocId) {}
    virtual DocId block_end() const { return kNoMoreDocs; }
    virtual double block_max() const { return max_score(); }
    virtual std::uint64_t cost() const = 0;
};

using ScorerPtr = std::unique_ptr<Scorer>;

class TermScorer : public Scorer {
public:
    TermScorer(std::unique_ptr<PostingsIterator> it, double weight, double avg_len, NormsView norms, Bm25 bm25);
    DocId doc() const override { return it_->doc(); }
    DocId next() override { return it_->next(); }
    DocId advance(DocId t) override { return it_->advance(t); }
    double score() override;
    double max_score() const override { return max_; }
    void shallow_advance(DocId t) override { it_->shallow_advance(t); }
    DocId block_end() const override { return it_->block_last_doc(); }
    double block_max() const override;
    std::uint64_t cost() const override { return it_->df(); }
    std::uint32_t freq() const { return it_->freq(); }

private:
    std::unique_ptr<PostingsIterator> it_;
    double weight_;
    double avg_len_;
    NormsView norms_;
    Bm25 bm25_;
    double max_;
};

class PhraseScorer : public Scorer {
public:
    PhraseScorer(std::vector<std::unique_ptr<PostingsIterator>> its, std::vector<std::uint32_t> offsets,
                 std::uint32_t slop, double weight, double avg_len, NormsView norms, Bm25 bm25);
    DocId doc() const override { return doc_; }
    DocId next() override;
    DocId advance(DocId t) override;
    double score() override;
    double max_score() const override { return weight_ * (bm25_.k1 + 1.0); }
    std::uint64_t cost() const override;
    std::uint32_t phrase_freq() const { return freq_; }

private:
    DocId align(DocId target);
    std::uint32_t compute_freq();
    std::vector<std::unique_ptr<PostingsIterator>> its_;
    std::vector<std::uint32_t> offsets_;
    std::uint32_t slop_;
    double weight_;
    double avg_len_;
    NormsView norms_;
    Bm25 bm25_;
    DocId doc_ = 0;
    std::uint32_t freq_ = 0;
    bool first_ = true;
    std::vector<std::size_t> order_;
    std::vector<const std::vector<std::uint32_t>*> pos_;
};

// Constant-score iteration over a precomputed bit set.
class BitsetScorer : public Scorer {
public:
    BitsetScorer(Bitmap bits, double score);
    DocId doc() const override { return doc_; }
    DocId next() override;
    DocId advance(DocId t) override;
    double score() override { return score_; }
    double max_score() const override { return score_; }
    std::uint64_t cost() const override { return bits_.count(); }

private:
    Bitmap bits_;
    double score_;
    DocId doc_ = 0;
    bool started_ = false;
};

// Every document in [0, n).
class AllScorer : public Scorer {
public:
    AllScorer(std::uint32_t n, double score) : n_(n), score_(score) {}
    DocId doc() const override { return doc_; }
    DocId next() override { return doc_ = (started_ ? (doc_ + 1 < n_ ? doc_ + 1 : kNoMoreDocs) : first()); }
    DocId advance(DocId t) override {
        started_ = true;
        return doc_ = t < n_ ? std::max(t, doc_) : kNoMoreDocs;
    }
    double score() override { return score_; }
    double max_score() const override { return score_; }
    std::uint64_t cost() const override { return n_; }

private:
    DocId first() {
        started_ = true;
        return n_ > 0 ? 0 : kNoMoreDocs;
    }
    std::uint32_t n_;
    double score_;
    DocId doc_ = 0;
    bool started_ = false;
};

// Numeric or keyword range over doc values, evaluated lazily.
class RangeScorer : public Scorer {
public:
    RangeScorer(std::uint32_t n, const NumericValues* nv, double lo, double hi, bool lo_incl, bool hi_incl,
                double score);
    RangeScorer(std::uint32_t n, const KeywordValues* kv, std::int64_t lo_ord, std::int64_t hi_ord, double score);
    DocId doc() const override { return doc_; }
    DocId next() override { return advance(started_ ? doc_ + 1 : 0); }
    DocId advance(DocId t) override;
    double score() override { return score_; }
    double max_score() const override { return score_; }
    std::uint64_t cost() const override { return n_; }

private:
    bool matches(DocId d) const;
    std::uint32_t n_;
    const NumericValues* nv_ = nullptr;
    const KeywordValues* kv_ = nullptr;
    double lo_ = 0, hi_ = 0;
    bool lo_incl_ = true, hi_incl_ = true;
    std::int64_t lo_ord_ = 0, hi_ord_ = -1;
    double score_;
    DocId doc_ = 0;
    bool started_ = false;
};

// All required scorers must match; filters must match but do not score.
class ConjunctionScorer : public Scorer {
public:
    ConjunctionScorer(std::vector<ScorerPtr> required, std::vector<ScorerPtr> filters);
    DocId doc() const override { return doc_; }
    DocId next() override;
    DocId advance(DocId t) override;
    double score() override;
    double max_score() const override;
    void shallow_advance(DocId t) override;
    DocId block_end() const override;
    double block_max() const override;
    std::uint64_t cost() const override;

private:
    DocId align(DocId target);
    std::vector<ScorerPtr> required_;
    std::vector<ScorerPtr> filters_;
    std::vector<Scorer*> all_;  // sorted by cost
    DocId doc_ = 0;
    bool started_ = false;
};

// At least one sub-scorer matches; scores are summed.
class DisjunctionScorer : public Scorer {
public:
    explicit DisjunctionScorer(std::vector<ScorerPtr> subs);
    DocId doc() const override { return doc_; }
    DocId next() override;
    DocId advance(DocId t) override;
    double score() override;
    double max_score() const override;
    void shallow_advance(DocId t) override;
    DocId block_end() const override;
    double block_max() const override;
    std::uint64_t cost() const override;

private:
    DocId current_min() const;
    std::vector<ScorerPtr> subs_;
    DocId doc_ = 0;
    bool started_ = false;
};

// Matches of req that are not matches of excl.
class ReqExclScorer : public Scorer {
public:
    ReqExclScorer(ScorerPtr req, ScorerPtr excl) : req_(std::move(req)), excl_(std::move(excl)) {}
    DocId doc() const override { return req_->doc(); }
    DocId next() override { return skip_excluded(req_->next()); }
    DocId advance(DocId t) override { return skip_excluded(req_->advance(t)); }
    double score() override { return req_->score(); }
    double max_score() const override { return req_->max_score(); }
    void shallow_advance(DocId t) override { req_->shallow_advance(t); }
    DocId block_end() const override { return req_->block_end(); }
    double block_max() const override { return req_->block_max(); }
    std::uint64_t cost() const override { return req_->cost(); }

private:
    DocId skip_excluded(DocId d);
    ScorerPtr req_;
    ScorerPtr excl_;
    bool excl_started_ = false;
};

// Matches of req; opt adds to the score where it also matches.
class ReqOptScorer : public Scorer {
public:
    ReqOptScorer(ScorerPtr req, ScorerPtr opt) : req_(std::move(req)), opt_(std::move(opt)) {}
    DocId doc() const override { return req_->doc(); }
    DocId next() override { return req_->next(); }
    DocId advance(DocId t) override { return req_->advance(t); }
    double score() override;
    double max_score() const override { return req_->max_score() + opt_->max_score(); }
    void shallow_advance(DocId t) override {
        req_->shallow_advance(t);
        opt_->shallow_advance(t);
    }
    DocId block_end() const override { return std::min(req_->block_end(), opt_->block_end()); }
    double block_max() const override { return req_->block_max() + opt_->block_max(); }
    std::uint64_t cost() const override { return req_->cost(); }

private:
    ScorerPtr req_;
    ScorerPtr opt_;
    bool opt_started_ = false;
};

}  // namespace tarn
