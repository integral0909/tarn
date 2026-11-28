#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "util/error.h"

namespace tarn::fs {

// ------------------------------------------------------------ fault injection
//
// Tests simulate a crash by arming a countdown over "durable operations"
// (write, fsync, rename, unlink). When the countdown reaches zero the
// operation fails with InjectedFault. A failing write first writes a prefix
// of its buffer, like a torn write after power loss. All later operations
// fail too, until the injector is disarmed, so that no cleanup code can
// "repair" the simulated crash.

class InjectedFault : public Error {
public:
    explicit InjectedFault(const std::string& what) : Error("injected fault at " + what) {}
};

class FaultInjector {
public:
    static void arm(long ops_before_fault);
    static void disarm();
    static bool tripped();
    // Number of operations observed since the last arm/disarm.
    static long ops();
    // Called before every durable operation. Returns false if the
    // operation should fail (a write may still write a prefix).
    static bool allow(const char* what);
};

// -------------------------------------------------------------- file format
//
// Every index file has a 12-byte header and a 16-byte footer:
//   header: "TARN" kind[4] version(u32)
//   footer: body_end(u64) crc32c(u32) "TEND"
// The CRC covers every byte before the CRC field.

constexpr std::size_t kHeaderSize = 12;
constexpr std::size_t kFooterSize = 16;
constexpr std::uint32_t kFormatVersion = 1;

// Buffered sequential writer for one file.
class FileWriter {
public:
    // Creates (truncates) path. If kind is non-empty a header is written.
    FileWriter(std::string path, std::string_view kind);
    ~FileWriter();
    FileWriter(const FileWriter&) = delete;
    FileWriter& operator=(const FileWriter&) = delete;

    void write(const void* p, std::size_t n);
    void write(std::string_view s) { write(s.data(), s.size()); }
    std::uint64_t offset() const { return offset_; }

    // Writes the footer, flushes, optionally fsyncs and closes.
    void finish(bool sync);
    // Flush, fsync and close without a footer (used for logs).
    void close(bool sync);
    // Flushes buffered bytes to the OS.
    void flush();
    void sync();
    const std::string& path() const { return path_; }

private:
    void raw_write(const char* p, std::size_t n);
    std::string path_;
    int fd_ = -1;
    std::string buf_;
    std::uint64_t offset_ = 0;
    std::uint32_t crc_ = 0;
};

// Read-only memory mapping of a whole file.
class MappedFile {
public:
    explicit MappedFile(const std::string& path);
    ~MappedFile();
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

    const unsigned char* data() const { return data_; }
    std::size_t size() const { return size_; }
    const std::string& path() const { return path_; }

private:
    std::string path_;
    const unsigned char* data_ = nullptr;
    std::size_t size_ = 0;
};

// A mapped index file whose header and footer were validated. body()
// excludes header and footer.
class IndexFile {
public:
    // Checks magic, kind, version and length. If verify_crc is set the CRC
    // of the whole file is also checked.
    IndexFile(const std::string& path, std::string_view kind, bool verify_crc);
    std::string_view body() const { return body_; }
    const unsigned char* body_ptr() const { return reinterpret_cast<const unsigned char*>(body_.data()); }
    std::size_t file_size() const { return map_.size(); }
    // Recomputes the CRC; throws CorruptionError on mismatch.
    void verify() const;

private:
    MappedFile map_;
    std::string_view body_;
};

// Checks the header/footer/CRC of any tarn index file. Returns the kind.
std::string verify_file(const std::string& path);

// Builds header + body + footer in memory.
std::string frame(std::string_view kind, std::string_view body);
// Validates a framed buffer and returns its body.
std::string_view unframe(std::string_view data, std::string_view kind, const std::string& name);

// Writes data to path via path.tmp, fsync, rename and directory fsync.
void write_atomic(const std::string& path, std::string_view data);

std::string read_file(const std::string& path);
bool exists(const std::string& path);
std::uint64_t file_size(const std::string& path);
void remove(const std::string& path);  // ignores missing files
void rename(const std::string& from, const std::string& to);
void sync_dir(const std::string& dir);
void create_dirs(const std::string& dir);
std::vector<std::string> list_dir(const std::string& dir);
std::string join(const std::string& dir, const std::string& name);

// Exclusive advisory lock on a file inside dir (held while the object lives).
class DirLock {
public:
    explicit DirLock(const std::string& dir);
    ~DirLock();
    DirLock(const DirLock&) = delete;
    DirLock& operator=(const DirLock&) = delete;

private:
    int fd_ = -1;
};

}  // namespace tarn::fs
