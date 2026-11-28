# tarn internals

This document describes how tarn stores an index on disk, how it keeps the
index consistent across crashes, how segments are merged, and how queries
are executed. Byte layouts are given for format version 1.

All integers are little-endian. "varint" is the usual unsigned LEB128
encoding (7 bits per byte, high bit set on all but the last byte). Offsets
called "absolute" count from the first byte of the file, header included.

## Contents

1. [Directory layout](#directory-layout)
2. [Common file frame](#common-file-frame)
3. [Segment files](#segment-files)
4. [Manifest](#manifest)
5. [Write-ahead log](#write-ahead-log)
6. [Writing, committing and recovery](#writing-committing-and-recovery)
7. [Merge policy](#merge-policy)
8. [Query execution](#query-execution)
9. [Scoring](#scoring)
10. [Block-max WAND](#block-max-wand)

## Directory layout

An index directory contains:

| file | purpose |
|---|---|
| `manifest` | the current commit point |
| `LOCK` | advisory `flock` held by the single writer process |
| `wal_<gen>.log` | write-ahead logs not yet covered by a commit |
| `_<name>.tim` | term dictionary of a segment |
| `_<name>.pst` | doc ids, frequencies and skip data |
| `_<name>.pos` | positions |
| `_<name>.nrm` | field lengths ("norms") |
| `_<name>.sto` | stored documents |
| `_<name>.dvs` | doc values (per-document column values) |
| `_<name>_<gen>.del` | deleted documents of a segment, one file per generation |

Segment names are `_` followed by a base-36 counter. A segment is never
modified after it is written; only its deletes file changes, and a new
generation gets a new file name.

## Common file frame

Every segment file and deletes file has a 12-byte header and a 16-byte
footer:

```
offset  size  field
0       4     magic "TARN"
4       4     kind, ASCII padded with spaces: "TIM ", "PST ", "POS ", "NRM ",
              "STO ", "DVS ", "DEL "
8       4     format version (u32) = 1
12      ...   body
end-16  8     body_end (u64): absolute offset where the footer starts
end-8   4     CRC-32C (Castagnoli) of every byte before this field
end-4   4     magic "TEND"
```

When a segment is opened, tarn checks the magic values, kind, version and
that `body_end` matches the file size. The CRC is checked by `tarn check`,
by `Index::open` with `verify_on_open`, and always for small files (the
manifest and deletes files). Readers use `mmap`.

## Segment files

### Term dictionary (`.tim`)

Terms are grouped by field (in increasing field id) and sorted by byte
value within a field. They are stored in blocks of at most 32 entries.
Inside a block, each entry is front-coded against the previous entry:

```
varint  shared prefix length with the previous term in the block
varint  suffix length
bytes   suffix
varint  df                     (documents containing the term)
varint  ttf - df               (total occurrences minus df)
varint  pst offset delta       (from the previous entry, or the block base)
varint  pos offset delta
```

After the blocks comes the block index, then an 8-byte pointer to it:

```
varint  number of fields
per field:
  varint  field id
  varint  doc_count            (documents with at least one term)
  varint  sum_ttf              (tokens in the field over all documents)
  varint  term count
  varint  number of blocks
  per block:
    varint + bytes  first term of the block (full)
    varint  absolute offset of the block
    varint  number of entries
    varint  pst base offset    (absolute .pst offset of the first entry)
    varint  pos base offset
u64     absolute offset of the block index
```

The reader keeps the block index in memory. A lookup binary searches the
first terms, decodes one block (at most 32 entries) and binary searches
it. `TermsEnum` iterates blocks in order; `seek_ceil` finds the first term
greater than or equal to a target, which prefix and fuzzy queries use.

### Postings (`.pst`)

Each term's postings start at the absolute offset in its dictionary entry.
Doc ids are stored as gaps: `doc - previous_doc - 1`, with
`previous_doc = -1` before the first document, so the first gap of a list
starting at doc 0 is 0.

Documents are split into blocks of 128. If `df < 128` the term has a
single "tail" block and no skip table. Otherwise the postings start with a
skip table of `ceil(df / 128)` entries:

```
varint  last doc id of the block minus the last doc id of the previous
        block (the previous value starts at -1)
varint  byte length of the block in .pst
varint  byte length of the block's positions in .pos
varint  max_tf:  largest term frequency in the block
varint  min_len: smallest field length of a document in the block
```

The blocks follow. A full block of 128 documents is:

```
u8      bit width bd of the doc gaps
bd*16   128 gaps, bit-packed
u8      bit width bf of (freq - 1)
bf*16   128 values (freq - 1), bit-packed
```

Bit packing writes value `i` at bits `[i*b, (i+1)*b)` of a little-endian
bit stream, so 128 values of width `b` take exactly `16*b` bytes. A width
of 0 takes no bytes (all values are zero).

The last block of a list with `df % 128 != 0`, and the only block when
`df < 128`, is a varint tail:

```
per document:
  varint  (gap << 1) | (freq == 1 ? 1 : 0)
  varint  freq                  only when freq != 1
```

`max_tf` and `min_len` are a block's "impact". Since BM25 grows with term
frequency and falls with field length, `bm25(max_tf, min_len)` bounds the
score of every document in the block. For tail-only terms the reader
decodes the tail when the iterator is created and computes the impact
then.

### Positions (`.pos`)

For each term, in the order of its postings: for each document, `freq`
varints with the position gaps within the document (the first position is
stored as is). The skip table records the byte length of each block's
positions, so an iterator that skips to block `k` can start reading
positions at the right place. Inside a block, positions of documents that
were passed over are skipped by decoding their varints.

Positions are token indexes. Stop words leave gaps, so "dogs and cats"
indexes "dog" at 0 and "cat" at 2. Values of an array field are separated
by 100 positions, so a phrase with a small slop does not match across two values.

### Field lengths (`.nrm`)

```
u32     doc count n
u32     number of fields
per field (text fields only):
  u32     field id
  u32     bit width b
  ...     n lengths, bit-packed into 64-bit little-endian words,
          ceil(n*b/64) words
```

Field length is the number of indexed tokens. Lengths are exact (not
quantized), which makes the scores easy to check by hand. Keyword fields
have no lengths and count as length 1.

### Stored documents (`.sto`)

Each document's compact JSON source is appended to a chunk. A chunk is
closed when it reaches 16 KB of raw data:

```
varint  number of documents in the chunk
varint  length of each document (one per document)
varint  raw size of the chunk
varint  compressed size
bytes   compressed data
```

The chunk index follows, then its 8-byte offset:

```
varint  total document count
varint  number of chunks
per chunk: varint first doc id, varint absolute offset
u64     absolute offset of the chunk index
```

The compressor is a small LZ77 codec in the style of the LZ4 block
format. A sequence is:

```
u8      token: (literal length << 4) | (match length - 4)
...     more literal length bytes when the nibble is 15 (255 = continue)
bytes   literals
u16     match offset (1..65535)        not present in the last sequence
...     more match length bytes when the nibble is 15
```

The last sequence has literals only. The decoder checks every length and
offset against the input and the expected output size.

### Doc values (`.dvs`)

```
u32     doc count n
u32     number of columns
per column:
  u32     field id
  u8      type: 1 = keyword, 2 = numeric
  keyword:
    u32     number of distinct values v
    u32     (v + 1) offsets into the value bytes
    bytes   values, sorted, concatenated
    0..7    zero bytes so the next field starts at a multiple of 8
            (relative to the start of the body)
    u32     bit width b
    u32     reserved (0)
    ...     n entries (ordinal + 1, 0 = no value), bit-packed as in .nrm
  numeric:
    ceil(n/8) bytes   presence bitmap (bit d % 8 of byte d / 8)
    n * 8 bytes       IEEE 754 doubles (0 when absent)
```

Keyword doc values hold the first value of a keyword field. Field 0
("id") is a keyword field, so hits get their id from doc values without
reading the stored document.

### Deletes (`_<name>_<gen>.del`)

```
u32     doc count n
u32     number of deleted documents
...     ceil(n/64) u64 words, bit d set when doc d is deleted
```

The reader checks the stored count against the popcount.

## Manifest

`manifest` is a framed file (kind `MANF`) whose body is a JSON object:

```json
{
  "generation": 7,
  "wal_gen": 8,
  "next_segment": 12,
  "next_del_gen": 5,
  "schema": { "dynamic": true, "fields": [ ... ], "default_fields": [] },
  "segments": [
    {"name": "_a", "docs": 1000, "del_gen": 3, "del_count": 12, "bytes": 81234}
  ]
}
```

`wal_gen` is the oldest log that must be replayed on open. The manifest is
replaced with the usual sequence: write `manifest.tmp`, `fsync` it,
`rename` it over `manifest`, `fsync` the directory.

## Write-ahead log

`wal_<gen>.log` is a sequence of records without a file frame:

```
u32     length of type + payload
u32     CRC-32C of type + payload
u8      type: 1 = add (payload: document JSON), 2 = delete (payload: id)
bytes   payload
```

Replay stops at the first record that is truncated or fails its CRC. That
is how a torn write at the end of the log after a crash is handled;
`tarn check` reports such a tail.

With `WalSync::EveryWrite` (the default for the server) the log is
`fsync`ed before `add`, `add_batch` or `remove` returns. With
`WalSync::OnCommit` (used by `tarn index`) records are handed to the OS
after each call but only `fsync`ed at commit.

## Writing, committing and recovery

**Adding a document.** The writer analyzes the document, appends it to
the log, marks older versions with the same id as deleted (in segments
and in the buffer), and adds it to the in-memory buffer. The buffer keeps,
per field, a hash map from term to doc ids, frequencies and positions.

**Flush and refresh.** When the buffer passes its RAM limit, or on
`refresh()`, it is written as a new segment (terms sorted per field) and
its files are `fsync`ed. `refresh()` then publishes a new `Snapshot`: a
list of `(segment, deletes bitmap, doc id base)` entries held by
`shared_ptr`. Readers that hold an older snapshot keep seeing exactly
that state; deletes bitmaps are copied on write when a snapshot shares
them.

**Commit.** Under the writer lock:

1. flush the buffer,
2. write a new deletes file for every segment whose deletes changed,
3. create the next log file and `fsync` the directory,
4. write the manifest (temp, `fsync`, rename, `fsync` directory),
5. delete logs older than the new `wal_gen`, deletes files of the
   previous commit that are no longer referenced, and files of segments
   that were merged away. A merged-away segment still used by a snapshot
   is only marked; its files are removed when the last reference is
   dropped.

A crash before step 4 completes leaves the previous manifest and all logs
it refers to, so recovery replays them. A crash after step 4 leaves the
new manifest; leftover files are cleaned up on the next open.

**Open.** Read the manifest, open its segments and deletes, delete
unreferenced segment files and old logs, replay every log with generation
`>= wal_gen` into the buffer, start a new log, and publish a snapshot.

**Fault injection.** All durable operations (write, fsync, rename,
unlink) go through a counter. Tests arm it to fail the k-th operation; a
failing write first writes half of its buffer. After the first failure
every later operation fails as well, so nothing after the simulated crash
reaches the disk. The crash test runs a fixed sequence of adds, deletes,
refreshes and commits once for every k, reopens the index, and checks that
its content equals either the state before or the state after the
operation that was interrupted.

## Merge policy

The policy is modeled on the idea behind Lucene's TieredMergePolicy:

* A segment's size is its file size scaled by its live-document ratio.
  Sizes below `floor_segment_bytes` (2 MB) count as the floor.
* The allowed number of segments is computed from the total size: the
  first tier holds `segments_per_tier` (10) segments of floor size, the
  next tier segments `max_merge_at_once` (10) times larger, and so on.
* While there are more segments than allowed, the policy looks at every
  window of up to `max_merge_at_once` consecutive segments (sorted by
  size) and picks the one with the lowest score
  `(largest / total) * total^0.05`. This prefers merging segments of
  similar size, and smaller merges.
* Segments larger than half of `max_segment_bytes` (5 GB) are not merged,
  except to remove deletes.
* A segment with more than 33% deleted documents is rewritten on its own.

Merges run on a background thread. The merge reads the source segments
through their snapshot of deletes, writes a new segment by walking all
term dictionaries together (a k-way merge on terms) and remapping doc ids,
and copies stored documents, lengths and doc values. Postings are not
re-analyzed. When the merge finishes, the writer compares each source's
current deletes with the snapshot it merged from and applies documents
deleted in the meantime to the new segment. `force_merge(n)` runs merges
of the smallest segments in the calling thread until `n` remain.

## Query execution

The parser turns the query string into a tree of `Query` nodes: term,
phrase, boolean (must, should, must not, filter), prefix, fuzzy, range
and match-all. Words are analyzed with the field's analyzer; a word that
yields several tokens becomes a phrase. Purely negative queries match all
documents except the excluded ones.

Before execution, fuzzy terms are expanded once per snapshot: a lazy
Levenshtein DFA (built from the classic NFA with states `(offset, edits)`)
runs over each segment's term dictionary. When a prefix leads to a dead
state, the enumeration seeks past every term with that prefix. At most 50
terms are kept, preferring smaller edit distance, then higher df. The
expansion becomes a disjunction of term queries.

Each segment gets a tree of scorers:

* `TermScorer` wraps a postings iterator.
* `PhraseScorer` intersects the terms' postings and checks positions: for
  every position `s` of the first term, every other term `i` needs a
  position within `slop` of `s + offset_i`. The number of such `s` is the
  phrase frequency.
* `ConjunctionScorer` leapfrogs its children in order of cost.
* `DisjunctionScorer` sums the scores of children on the current doc.
* `ReqExclScorer` and `ReqOptScorer` handle must-not and optional
  clauses next to required ones.
* Prefix queries collect matching documents of all expanded terms into a
  bitmap and score a constant. Range queries scan numeric or keyword doc
  values and also score a constant.

Collection keeps a heap of the best `k + offset` hits. Ties in score are
broken by lower doc id. Sorting by doc values uses the same heap with a
different order (missing values last). Facets count keyword ordinals per
segment and merge counts by value.

## Scoring

Scores use BM25 with `k1 = 1.2` and `b = 0.75`:

```
score(term, doc) = boost * idf * tf * (k1 + 1) / (tf + k1 * (1 - b + b * len / avg_len))
idf = ln(1 + (N - df + 0.5) / (df + 0.5))
```

`N` is the number of documents with the field, `df` the number of
documents with the term, `len` the field length of the document and
`avg_len = sum_ttf / N`. All statistics are summed over the segments of
the snapshot and include deleted documents that have not been merged away
yet (as in Lucene). A phrase uses the sum of its terms' idf and the
phrase frequency as `tf`. A boolean query adds the scores of its matching
must and should clauses.

## Block-max WAND

For top-k queries that are a pure disjunction (only should clauses, or a
single term or phrase), sorted by score, without facets, tarn uses
block-max WAND (Ding and Suel, 2011). Each child scorer exposes:

* `max_score()`: an upper bound over all its documents,
* `shallow_advance(t)`, `block_end()` and `block_max()`: an upper bound
  for the block that contains `t`, taken from the skip table impacts.

The loop keeps the children sorted by current doc id and uses the score
of the k-th best hit so far as the threshold θ:

1. Add up `max_score()` of the children in doc order until the sum
   exceeds θ. The child where that happens is the pivot; its doc `d` is
   the first document that could still make it into the top k.
2. Move every child up to the pivot to the block containing `d` (without
   decoding it) and add up their block maxima. If that sum is not above
   θ, no document before the end of the shortest of these blocks can
   qualify: advance those children past it (but not past the next
   child's current doc) and start again.
3. If all children up to the pivot are on `d`, score `d` fully and offer
   it to the heap. Otherwise advance the children before the pivot to
   `d`.

Bounds are padded by a relative 1e-9 so that floating point rounding can
never prune a document whose real score is above θ. Because skipped
documents are never counted, the total hit count from this path is a
lower bound; responses mark it with `"total_relation": "gte"` unless
fewer than k documents matched. Setting `exact_total` turns WAND off.
