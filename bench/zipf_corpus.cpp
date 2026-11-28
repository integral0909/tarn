// Generates a synthetic JSONL corpus whose word frequencies follow a Zipf
// distribution. Words are made-up syllable strings so that stemming and
// prefix queries behave somewhat like on real text.
//
//   zipf_corpus --docs 100000 --vocab 50000 --s 1.07 --seed 1 > corpus.jsonl

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

namespace {

const char* kOnsets[] = {"b", "c", "d", "f",  "g",  "h",  "j",  "k",  "l",  "m",  "n",  "p",  "r",  "s", "t",
                         "v", "w", "z", "br", "cl", "dr", "fl", "gr", "pl", "st", "tr", "sh", "ch", "th"};
const char* kVowels[] = {"a", "e", "i", "o", "u", "ai", "ea", "ou", "y"};
const char* kCodas[] = {"", "", "", "n", "r", "s", "t", "l", "m", "nd", "st", "ng"};

template <class T, std::size_t N>
constexpr std::size_t count(T (&)[N]) {
    return N;
}

std::string make_word(std::mt19937_64& rng) {
    int syllables = 1 + static_cast<int>(rng() % 3);
    std::string w;
    for (int i = 0; i < syllables; ++i) {
        w += kOnsets[rng() % count(kOnsets)];
        w += kVowels[rng() % count(kVowels)];
        w += kCodas[rng() % count(kCodas)];
    }
    return w;
}

// Samples ranks 0..n-1 with P(k) proportional to 1/(k+1)^s using a
// precomputed cumulative table.
class Zipf {
public:
    Zipf(std::size_t n, double s) : cdf_(n) {
        double sum = 0;
        for (std::size_t k = 0; k < n; ++k) {
            sum += 1.0 / std::pow(static_cast<double>(k + 1), s);
            cdf_[k] = sum;
        }
        for (auto& c : cdf_) c /= sum;
    }
    std::size_t operator()(std::mt19937_64& rng) const {
        double u = std::uniform_real_distribution<double>(0, 1)(rng);
        auto it = std::lower_bound(cdf_.begin(), cdf_.end(), u);
        return static_cast<std::size_t>(it - cdf_.begin());
    }

private:
    std::vector<double> cdf_;
};

const char* arg(int argc, char** argv, const char* name, const char* def) {
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], name) == 0) return argv[i + 1];
    return def;
}

}  // namespace

int main(int argc, char** argv) {
    long docs = std::atol(arg(argc, argv, "--docs", "100000"));
    std::size_t vocab = static_cast<std::size_t>(std::atol(arg(argc, argv, "--vocab", "50000")));
    double s = std::atof(arg(argc, argv, "--s", "1.07"));
    unsigned long seed = std::strtoul(arg(argc, argv, "--seed", "1"), nullptr, 10);
    double mean_len = std::atof(arg(argc, argv, "--mean-len", "200"));

    std::mt19937_64 rng(seed);
    std::vector<std::string> words;
    words.reserve(vocab);
    for (std::size_t i = 0; i < vocab; ++i) words.push_back(make_word(rng));
    Zipf zipf(vocab, s);
    Zipf tag_zipf(40, 1.0);
    std::lognormal_distribution<double> len_dist(std::log(mean_len) - 0.32, 0.8);

    std::string line;
    for (long d = 0; d < docs; ++d) {
        line.clear();
        line += "{\"id\":\"" + std::to_string(d) + "\",\"title\":\"";
        int tl = 3 + static_cast<int>(rng() % 6);
        for (int i = 0; i < tl; ++i) {
            if (i) line += ' ';
            line += words[zipf(rng)];
        }
        line += "\",\"body\":\"";
        int bl = std::max(5, static_cast<int>(len_dist(rng)));
        for (int i = 0; i < bl; ++i) {
            if (i) line += (rng() % 12 == 0) ? ". " : " ";
            line += words[zipf(rng)];
        }
        line += "\",\"tag\":\"tag" + std::to_string(tag_zipf(rng)) + "\",\"price\":";
        line += std::to_string(static_cast<double>(rng() % 100000) / 100.0);
        line += ",\"year\":" + std::to_string(1950 + rng() % 75) + "}\n";
        std::fwrite(line.data(), 1, line.size(), stdout);
    }
    return 0;
}
