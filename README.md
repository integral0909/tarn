# tarn

tarn is a full-text search engine written in C++20. It builds an inverted
index on disk, answers keyword, phrase, fuzzy and range queries ranked with
BM25, and serves a small HTTP/JSON API. It uses only the C++ standard
library and POSIX: the tokenizer, stemmer, compressor, JSON parser, HTTP
server and test framework are all part of the code base.

It is a learning-sized engine (about 10,000 lines of C++ plus 2,600 lines
of tests), not a replacement for Lucene, Tantivy or Elasticsearch.

## Features

* **Analysis:** UTF-8 decoding, a tokenizer based on Unicode letter and
  digit classes (Han and kana are split per character), case folding and
  accent folding for Latin, Greek and Cyrillic, English stop words, and the
  Porter2 (Snowball English) stemmer, checked against all 42,649 words of
  the Snowball test vocabulary. Each text field picks an analyzer.
* **Index:** immutable segments with a front-coded term dictionary,
  postings in 128-document bit-packed blocks with a varint tail, positions,
  skip data with per-block impacts, LZ77-compressed stored documents,
  keyword and numeric doc values, deletes bitmaps, and a CRC-32C on every
  file.
* **Durability:** a write-ahead log, atomic commit points
  (temp file + fsync + rename), crash recovery by log replay, a tiered merge
  policy on a background thread, and near-real-time search over
  reference-counted snapshots.
* **Queries:** terms, phrases with slop, AND/OR/NOT, +/-, groups, field
  prefixes, prefix and fuzzy terms, boosts, numeric and keyword ranges.
  BM25 ranking, top-k with block-max WAND, sorting by doc values, facet
  counts, filters and highlighted snippets with match offsets.
* **Tools:** a `tarn` command (`index`, `search`, `get`, `delete`,
  `stats`, `merge`, `check`, `serve`) and an HTTP/1.1 server with a thread
  pool.

## Building

Requires CMake 3.20+ and a C++20 compiler (tested with Apple clang 15;
CI also builds with GCC and Clang on Ubuntu).

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

CMake options:

| option | default | effect |
|---|---|---|
| `TARN_WERROR` | OFF | treat warnings as errors (`-Wall -Wextra -Wpedantic -Wshadow -Wconversion`) |
| `TARN_SANITIZE` | OFF | build everything with AddressSanitizer and UndefinedBehaviorSanitizer |
| `TARN_BUILD_BENCH` | ON | build `tarn_bench` and `zipf_corpus` |

## Quick start

Documents are JSON objects, one per line. Each needs an `"id"` (string or
integer); adding a document with an existing id replaces it.

```sh
cat > docs.jsonl <<'JSON'
{"id":"1","title":"The quick brown fox","body":"A quick brown fox jumps over the lazy dog","tag":"animal","price":10}
{"id":"2","title":"Lazy dogs","body":"Dogs sleep all day in the sun","tag":"animal","price":5}
{"id":"3","title":"Bread","body":"Brown bread with butter","tag":"food","price":3}
JSON

cat > schema.json <<'JSON'
{"fields": {
  "title": {"type": "text", "analyzer": "english"},
  "body":  {"type": "text", "analyzer": "english"},
  "tag":   {"type": "keyword"},
  "price": {"type": "numeric"}}}
JSON

./build/tarn index my.tarn docs.jsonl --schema schema.json
./build/tarn search my.tarn 'brown OR dog' --highlight body --facet tag
```

```
3 hits in 0.55 ms  (((title:brown body:brown) (title:dog body:dog)))
1              1.6265
    body: A quick <em>brown</em> fox jumps over the lazy <em>dog</em>
2              1.4661
    body: <em>Dogs</em> sleep all day in the sun
3              0.5377
    body: <em>Brown</em> bread with butter
facet tag:
    animal               2
    food                 1
```

More commands:

```sh
./build/tarn search my.tarn 'price:[4 TO *]' --sort price:desc --json
./build/tarn get my.tarn 2
./build/tarn delete my.tarn 2
./build/tarn stats my.tarn
./build/tarn merge my.tarn --max-segments 1
./build/tarn check my.tarn        # verifies every checksum and structure
./build/tarn serve my.tarn --port 8080
```

`search`, `get` and `stats` open the last commit read-only, so they work
while a server holds the writer lock (they do not see uncommitted changes).
`index` exits with status 2 when some lines were rejected and reports them
on stderr.

### Schema

The schema is used when an index is created. Field types:

| type | indexed as | used for |
|---|---|---|
| `text` | analyzed tokens with positions and field lengths | full-text queries, phrases, highlighting |
| `keyword` | the exact value as one term, plus keyword doc values | exact match, prefix, ranges, sort, facets |
| `numeric` | numeric doc values (doubles) | ranges, sort |

Analyzers: `standard` (case and accent folding), `english` (plus stop
words and Porter2), `simple` (case folding only), `keyword` (no
processing). `default_fields` lists the fields searched by terms without a
field prefix (default: all text fields). With `"dynamic": true` (the
default) unknown fields are added on first use: strings become `text`
fields, numbers `numeric`, booleans `keyword`. Arrays index every element;
doc values keep the first one.

## Query syntax

| syntax | meaning |
|---|---|
| `fox` | term in the default fields |
| `title:fox` | term in one field |
| `"quick brown fox"` | phrase |
| `"quick fox"~2` | phrase, terms within 2 positions of where they are expected |
| `fox AND dog`, `fox && dog` | both |
| `fox OR dog`, `fox dog` | either (OR is the default operator) |
| `NOT cat`, `!cat`, `-cat` | exclude |
| `+fox dog` | fox required, dog optional (adds to the score) |
| `(fox OR wolf) AND title:(red green)` | grouping, also after a field |
| `bro*` | prefix (constant score) |
| `roam~1`, `roam~` | fuzzy, at most 1 or 2 edits (Levenshtein) |
| `fox^2.5`, `(a b)^2` | boost |
| `price:[10 TO 20]`, `price:{10 TO *]` | numeric range, `[` `]` inclusive, `{` `}` exclusive, `*` open |
| `tag:[a TO m}` | keyword range |
| `price:7` | numeric equality |
| `*`, `*:*` | all documents |
| `\:` | escapes a special character |

Precedence: NOT binds tighter than AND, which binds tighter than OR. A word
that the analyzer splits into several tokens (`quick-brown`, `中文`)
becomes a phrase. Stop words in a query are dropped. Prefix and fuzzy
terms are normalized (case and accents) but not stemmed.

## HTTP API

`tarn serve <dir>` listens on `127.0.0.1:8080` by default (`--host`,
`--port`, `--threads`, `--refresh-ms`). Changes become searchable after a
refresh, which the server runs every `--refresh-ms` (1000 ms) when there
are new writes, or when a request passes `refresh=true`. Each write is in
the write-ahead log (fsynced) before the response is sent; `POST /commit`
writes a commit point. On SIGINT or SIGTERM the server stops accepting
requests and commits.

| method and path | body / parameters | response |
|---|---|---|
| `GET /health` | | `{"status":"ok"}` |
| `GET /stats` | | document counts, size, segments |
| `POST /docs` | a JSON object, an array of objects, or NDJSON; `?refresh=true` | `{"indexed":n,"errors":[{"index":i,"error":"..."}]}`, status 400 if any document was rejected |
| `GET /docs/{id}` | | the stored document, or 404 |
| `DELETE /docs/{id}` | `?refresh=true` | `{"deleted":true}` or 404 |
| `GET /search` | `q`, `k`, `offset`, `sort` (`price:desc,tag`), `facet` (`tag` or `tag:20`), `highlight` (`body,title`), `filter`, `exact_total=true`, `source=false`, `fragment_size` | search response |
| `POST /search` | `{"q":..., "k":10, "offset":0, "sort":["price:desc"] or [{"field":"price","order":"desc"}], "facets":["tag"] or [{"field":"tag","size":20}], "highlight":["body"], "filter":"...", "exact_total":false, "source":true}` | search response |
| `POST /refresh` | | `{"ok":true}` |
| `POST /commit` | | `{"ok":true}` |
| `POST /merge` | `?max_segments=1` | `{"ok":true}` |

Errors use status 400 (bad JSON, bad query, bad parameters), 404, 405,
411 (chunked bodies are not supported), 413 (body over 64 MB) or 500, with
`{"error":"..."}`.

Example:

```sh
curl -s -X POST 'localhost:8080/docs?refresh=true' --data-binary @docs.jsonl
curl -s 'localhost:8080/search?q=brown&highlight=body&facet=tag&k=2'
```

```json
{"total":2,"total_relation":"eq","took_ms":0.125,"query":"(title:brown body:brown)",
 "hits":[{"id":"1","score":1.220379196999923,
          "highlight":{"body":{"snippet":"A quick <em>brown</em> fox jumps over the lazy dog","offsets":[[8,13]]}},
          "source":{"id":"1","title":"The quick brown fox", "...": "..."}},
         {"id":"3","score":0.5376841518571216, "...": "..."}],
 "facets":{"tag":{"values":[{"value":"animal","count":1},{"value":"food","count":1}],"other":0,"missing":0}}}
```

`offsets` are byte offsets of each match in the field value. `total` is
exact (`"eq"`) unless block-max WAND skipped documents (`"gte"`); pass
`exact_total=true` to count every match.

## Architecture

```
                 tarn CLI                      HTTP clients
                    |                               |
                    |                    server/http (acceptor + thread pool)
                    |                               |
                    +-------------+   +-------------+
                                  |   |  server/api (JSON <-> requests)
                                  v   v
   writes  ----------------->  index/Index  <------------  searches
                                  |                            |
          +-----------+-----------+-----------+                |
          |           |           |           |                |
     analysis/    index/wal   index/      merge thread         |
     Analyzer    (append,    MemSegment   (merge_policy,       |
     (tokenize,   fsync)     (buffer)      merger)             |
      fold, stem)             | flush         |                |
                              v               v                |
                     index/SegmentWriter  -> segment files     |
                                              (.tim .pst .pos   |
                                               .nrm .sto .dvs   |
                                               .del)            |
                                                 |              |
                         commit: manifest        | mmap         |
                         (tmp+fsync+rename)      v              v
                                         index/SegmentCore <- Snapshot
                                                  |       (shared_ptr list
                                                  |        of segments +
                                                  v        deletes)
                                       search/Searcher: parse -> rewrite
                                       (fuzzy expansion) -> per-segment
                                       scorers -> block-max WAND or
                                       exhaustive collection -> sort,
                                       facets, highlight
```

| directory | contents |
|---|---|
| `src/util` | errors, UTF-8, CRC-32C, byte buffers and varints, bit packing, bitmaps, LZ77 codec, files with fault injection, JSON |
| `src/analysis` | Unicode tables (generated by `tools/gen_unicode_tables.py`), tokenizer, Porter2 stemmer, analyzers |
| `src/index` | schema, postings, term dictionary, stored fields, doc values, segments, write-ahead log, merge policy, merger, `Index` |
| `src/search` | query tree, parser, Levenshtein automaton, scorers, block-max WAND, searcher, highlighter |
| `src/server` | thread pool, HTTP/1.1 server, JSON API |
| `src/cli` | the `tarn` command |
| `bench` | corpus generator and benchmark |
| `tests` | test framework, unit, model-based, crash, stress, HTTP and CLI tests |
| `tools` | Unicode table generator, Gutenberg to JSONL converter |
| `docs` | [internals.md](docs/internals.md): file formats, commit protocol, merge policy, WAND |

## Testing

`ctest` runs 75 C++ test cases in 17 groups plus a shell test of the CLI.
The test framework is in `tests/testing.h`; `build/tarn_tests <group>`
runs one group and `--list` lists the cases.

* **Codecs:** bit packing at every width, packed integers, LZ77 round
  trips and corrupted input, bitmaps, file frames with flipped bits and
  truncation, postings with random lists around the 128-document block
  boundary (iteration, `advance`, positions, impacts), term dictionary
  lookups and `seek_ceil` against `std::map`, stored fields, doc values.
* **Analysis:** tokenizer cases (apostrophes, decimals, offsets, Greek,
  Cyrillic, Han, kana, combining marks, invalid UTF-8), case and accent
  folding, analyzers, and the full Snowball English vocabulary
  (`tests/data/porter2_vocabulary.tsv`, 42,649 words).
* **Query parser:** operators, precedence, phrases, slop, prefix, fuzzy,
  boosts, ranges, stop words and error positions.
* **Scoring:** BM25 values for terms, phrases, disjunctions and boosts
  compared with values computed by hand from the formula.
* **Model-based test:** 400 random adds and deletes over several segments,
  then 700 random queries (nested AND/OR/NOT, phrases with slop, prefix,
  fuzzy, ranges, boosts). Every match set is compared with a brute-force
  evaluator over the raw JSON documents (`tests/reference.h`); after a
  force merge the scores and the top-5 hits (through the WAND path) are
  compared too.
* **WAND:** top-10 results from block-max WAND equal exhaustive
  evaluation on a 3,000-document Zipf corpus.
* **Crash recovery:** a sequence of adds, deletes, refreshes and commits
  is interrupted at every durable operation in turn (writes are torn in
  half), the index is reopened, and its content must equal the state
  before or after the interrupted operation. A second test crashes during
  merges and commits.
* **Concurrency:** one writer (adds, updates, deletes, refreshes, commits,
  background merges) and four readers checking that every snapshot is
  consistent. The concurrency, merge and HTTP groups also pass under
  ThreadSanitizer (run by hand, not in CI).
* **HTTP:** request parsing edge cases, all endpoints, error statuses,
  keep-alive, six concurrent clients and periodic refresh.
* **CLI:** `tests/cli_test.sh` indexes, searches, deletes, merges and
  checks an index, then corrupts a byte and expects `check` to fail.

All tests pass with `-DTARN_SANITIZE=ON` (ASan + UBSan).

## Performance

Measured on an Apple M1 laptop (8 cores, 16 GB, macOS 26.2), Apple clang
15, `-DCMAKE_BUILD_TYPE=Release`. Other programs were running during the
measurement (load average around 14 on 8 cores), so the numbers are noisy
and probably pessimistic; they come from a single run.

Corpus: `zipf_corpus --docs 100000 --vocab 50000 --s 1.07 --seed 1`, which
produces 100,000 documents (200 MB of JSONL) with a title of 3 to 8 words,
a body of about 200 words on average (log-normal), a keyword tag, a price
and a year. Word frequencies follow a Zipf distribution over 50,000
made-up words. Title and body use the `english` analyzer.

```sh
./build/zipf_corpus --docs 100000 --vocab 50000 --seed 1 > /tmp/zipf.jsonl
./build/tarn_bench --corpus /tmp/zipf.jsonl --dir /tmp/bench.tarn --queries 300
```

Indexing (one thread, `WalSync::OnCommit`, 64 MB buffer, background
merges on):

| metric | value |
|---|---|
| documents | 100,000 |
| index + commit time | 16.1 s |
| throughput | 6,228 docs/s, 12.5 MB/s of JSON |
| segments after background merges | 7 |
| index size | 155.6 MB (78% of the input JSON, stored documents included) |
| force merge to one segment | 2.2 s, 152.2 MB |
| `tarn check` (all checksums and structures) | 0.7 s |

Query latency, single thread, one segment, warm page cache, 300 queries
per row, top 10 hits with stored documents loaded (except where noted).
Words are sampled from the corpus by document frequency: "common" is the
top 1% of the sampled vocabulary, "medium" 5-20%, "rare" 50-90%.

| query type | p50 ms | p90 ms | p99 ms | mean hits |
|---|---|---|---|---|
| term, common word | 0.445 | 1.132 | 2.462 | 18,958 |
| term, medium word | 0.146 | 0.169 | 0.440 | 575 |
| term, rare word | 0.129 | 0.137 | 0.302 | 86 |
| term, rare word, ids only (no stored documents) | 0.012 | 0.026 | 0.041 | 51 |
| OR, 2 words, block-max WAND | 0.249 | 0.376 | 0.820 | ≥ 1,045 |
| OR, 2 words, exhaustive | 0.540 | 1.593 | 3.071 | 20,909 |
| OR, 4 words, block-max WAND | 0.338 | 0.474 | 0.827 | ≥ 938 |
| OR, 4 words, exhaustive | 0.650 | 1.848 | 3.151 | 22,883 |
| AND, 2 words | 0.200 | 0.330 | 0.671 | 198 |
| phrase, 2 words | 1.900 | 13.298 | 34.624 | 4,747 |
| prefix, 3 characters | 0.739 | 1.495 | 1.718 | 29,272 |
| fuzzy, 1 edit | 0.576 | 5.221 | 8.250 | 925 |
| term + range filter + sort by price | 0.797 | 2.196 | 2.897 | 5,998 |
| term + facet on tag | 0.380 | 1.260 | 2.062 | 21,399 |

Observations:

* Loading the 10 stored documents (decompressing a 16 KB chunk each)
  costs about 0.12 ms; the search itself for a rare term takes about
  12 µs.
* Block-max WAND roughly halves the latency of disjunctions compared with
  scoring every match, and the gap grows with the number of matches.
* Phrases over two frequent words are the slowest query type: every
  candidate document decodes positions, and there is no position-level
  skipping or phrase-specific bound.
* The synthetic corpus has no real language structure, so these numbers
  say little about relevance and only roughly predict behavior on real
  text.

A Project Gutenberg book makes a small real-text test. The download site
returned HTTP 503 from this machine, so no numbers are reported for it.
To try it:

```sh
curl -o /tmp/pg2701.txt https://www.gutenberg.org/cache/epub/2701/pg2701.txt
python3 tools/gutenberg_to_jsonl.py /tmp/pg2701.txt > /tmp/moby.jsonl
./build/tarn_bench --corpus /tmp/moby.jsonl --dir /tmp/moby.tarn
```

## Status and limitations

Working and tested: everything listed under Features. Known limitations:

* One writer process per index (enforced with a lock file); readers in
  other processes see only committed data.
* Numeric ranges scan doc values; there is no points index, so a range
  query costs a pass over the segment.
* Term statistics include deleted documents until they are merged away.
* Doc values keep one value per document (the first element of an array).
* The fuzzy expansion keeps at most 50 terms; prefix queries score a
  constant.
* The HTTP server has no TLS, no authentication and no chunked request
  bodies, and binds to 127.0.0.1 by default.
* `fsync` on macOS does not force the drive cache to flush
  (`F_FULLFSYNC` is not used), so durability there is that of `fsync`.
* No query cache and no compression of the term dictionary beyond front
  coding.

## Roadmap

1. **Replication:** ship the write-ahead log and segment files to
   read replicas.
2. **Vector search and hybrid ranking:** an HNSW index per segment and
   score fusion with BM25.
3. **More languages:** stemmers for other Snowball languages and a
   dictionary-based segmenter for Chinese and Japanese.
4. **Distributed shards:** partition documents by id hash and merge top-k
   results across nodes.
5. **Faster numeric ranges:** a block KD-tree (points) index instead of
   scanning doc values.

## License

MIT, see [LICENSE](LICENSE). The Porter2 test vocabulary in `tests/data`
comes from the Snowball project (BSD 3-clause); see
[tests/data/README.md](tests/data/README.md).
