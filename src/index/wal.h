#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "util/file.h"

namespace tarn {

// Write-ahead log. Each record is
//   length(u32) crc32c(u32) type(u8) payload[length-1]
// where the CRC covers type and payload. Replay stops at the first record
// that is truncated or fails its CRC (a torn tail after a crash).
class Wal {
public:
    enum class Op : std::uint8_t { Add = 1, Delete = 2 };

    struct Record {
        Op op;
        std::string payload;  // JSON source for Add, id for Delete
    };

    static std::string file_name(std::uint64_t gen);
    // Parses "wal_<gen>.log"; returns false for other names.
    static bool parse_name(const std::string& name, std::uint64_t& gen);

    // Creates a new, empty log file.
    Wal(const std::string& dir, std::uint64_t gen);
    std::uint64_t gen() const { return gen_; }

    void append(Op op, std::string_view payload);
    // Hands buffered records to the OS (survives a process crash).
    void flush();
    // Makes everything appended so far durable (survives power loss).
    void sync();
    void close();

    // Reads all intact records of a log file. Returns the number of bytes
    // of trailing garbage that were ignored in *ignored if given.
    static std::vector<Record> read(const std::string& path, std::size_t* ignored = nullptr);

private:
    std::uint64_t gen_;
    std::unique_ptr<fs::FileWriter> file_;
};

}  // namespace tarn
