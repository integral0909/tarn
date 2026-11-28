#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "index/types.h"
#include "util/file.h"

namespace tarn {

// Stored documents (.sto): documents are appended to chunks of about
// kChunkBytes, each compressed with the LZ77 codec. A chunk index at the
// end maps the first doc id of every chunk to its file offset.
class StoredWriter {
public:
    static constexpr std::size_t kChunkBytes = 16 * 1024;

    explicit StoredWriter(fs::FileWriter& out) : out_(out) {}
    void add(std::string_view doc);
    void finish();
    std::uint32_t count() const { return count_; }

private:
    void flush_chunk();
    fs::FileWriter& out_;
    std::string buf_;
    std::vector<std::uint32_t> lens_;
    std::uint32_t chunk_first_ = 0;
    std::uint32_t count_ = 0;
    std::vector<std::pair<std::uint32_t, std::uint64_t>> index_;
};

class StoredReader {
public:
    // file_data points at the whole mapped file (header included).
    StoredReader(const unsigned char* file_data, std::size_t body_end);
    std::string get(DocId doc) const;
    std::uint32_t count() const { return count_; }
    void verify() const;  // decompresses every chunk

private:
    struct Chunk {
        std::uint32_t first;
        std::uint64_t offset;
    };
    // Decompresses chunk c into data; offsets gets n + 1 entries.
    void read_chunk(std::size_t c, std::string& data, std::vector<std::size_t>& offsets) const;
    const unsigned char* data_;
    std::size_t end_;
    std::uint32_t count_ = 0;
    std::vector<Chunk> chunks_;
    // One-chunk cache: consecutive lookups often hit the same chunk.
    mutable std::mutex mu_;
    mutable std::size_t cached_ = static_cast<std::size_t>(-1);
    mutable std::string cache_;
    mutable std::vector<std::size_t> cache_offsets_;
};

}  // namespace tarn
