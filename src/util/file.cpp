#include "util/file.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>

#include "util/bytes.h"
#include "util/crc32.h"

namespace tarn::fs {

namespace {

std::atomic<long> g_countdown{-1};
std::atomic<long> g_ops{0};
std::atomic<bool> g_tripped{false};

[[noreturn]] void sys_error(const std::string& what, const std::string& path) {
    throw Error(what + " " + path + ": " + std::strerror(errno));
}

}  // namespace

void FaultInjector::arm(long ops_before_fault) {
    g_ops = 0;
    g_tripped = false;
    g_countdown = ops_before_fault;
}

void FaultInjector::disarm() {
    g_countdown = -1;
    g_tripped = false;
    g_ops = 0;
}

bool FaultInjector::tripped() {
    return g_tripped.load();
}
long FaultInjector::ops() {
    return g_ops.load();
}

bool FaultInjector::allow(const char*) {
    ++g_ops;
    if (g_tripped) return false;
    long c = g_countdown.load();
    if (c < 0) return true;
    if (c == 0) {
        g_tripped = true;
        return false;
    }
    g_countdown = c - 1;
    return true;
}

// ---------------------------------------------------------------- FileWriter

FileWriter::FileWriter(std::string path, std::string_view kind) : path_(std::move(path)) {
    fd_ = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd_ < 0) sys_error("open", path_);
    if (!kind.empty()) {
        ByteWriter h;
        h.put_bytes("TARN");
        std::string k(kind);
        k.resize(4, ' ');
        h.put_bytes(k);
        h.put_u32(kFormatVersion);
        write(h.data());
    }
}

FileWriter::~FileWriter() {
    if (fd_ >= 0) ::close(fd_);
}

void FileWriter::write(const void* p, std::size_t n) {
    crc_ = crc32c(p, n, crc_);
    offset_ += n;
    buf_.append(static_cast<const char*>(p), n);
    if (buf_.size() >= (1u << 16)) flush();
}

void FileWriter::raw_write(const char* p, std::size_t n) {
    if (!FaultInjector::allow("write")) {
        // Torn write: only a prefix reaches the file.
        std::size_t part = n / 2;
        if (part) {
            ssize_t r = ::write(fd_, p, part);
            (void)r;
        }
        throw InjectedFault("write " + path_);
    }
    while (n > 0) {
        ssize_t r = ::write(fd_, p, n);
        if (r < 0) {
            if (errno == EINTR) continue;
            sys_error("write", path_);
        }
        p += r;
        n -= static_cast<std::size_t>(r);
    }
}

void FileWriter::flush() {
    if (buf_.empty()) return;
    std::string tmp;
    tmp.swap(buf_);
    raw_write(tmp.data(), tmp.size());
}

void FileWriter::sync() {
    flush();
    if (!FaultInjector::allow("fsync")) throw InjectedFault("fsync " + path_);
    if (::fsync(fd_) != 0) sys_error("fsync", path_);
}

void FileWriter::finish(bool do_sync) {
    ByteWriter f;
    f.put_u64(offset_);
    write(f.data());
    ByteWriter c;
    c.put_u32(crc_);
    c.put_bytes("TEND");
    buf_.append(c.data());
    offset_ += c.size();
    close(do_sync);
}

void FileWriter::close(bool do_sync) {
    if (do_sync)
        sync();
    else
        flush();
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
}

// ---------------------------------------------------------------- MappedFile

MappedFile::MappedFile(const std::string& path) : path_(path) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) sys_error("open", path);
    struct stat st;
    if (::fstat(fd, &st) != 0) {
        ::close(fd);
        sys_error("stat", path);
    }
    size_ = static_cast<std::size_t>(st.st_size);
    if (size_ > 0) {
        void* p = ::mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd, 0);
        if (p == MAP_FAILED) {
            ::close(fd);
            sys_error("mmap", path);
        }
        data_ = static_cast<const unsigned char*>(p);
    }
    ::close(fd);
}

MappedFile::~MappedFile() {
    if (data_) ::munmap(const_cast<unsigned char*>(data_), size_);
}

// ----------------------------------------------------------------- framing

namespace {

std::string_view check_frame(std::string_view d, std::string_view kind, const std::string& name, bool verify_crc) {
    if (d.size() < kHeaderSize + kFooterSize) throw CorruptionError(name + ": file too short");
    if (d.substr(0, 4) != "TARN") throw CorruptionError(name + ": bad header magic");
    std::string k(kind);
    k.resize(4, ' ');
    if (!kind.empty() && d.substr(4, 4) != k) throw CorruptionError(name + ": wrong file kind");
    ByteReader h(d.substr(8, 4));
    if (h.get_u32() != kFormatVersion) throw CorruptionError(name + ": unsupported version");
    ByteReader f(d.substr(d.size() - kFooterSize));
    std::uint64_t body_end = f.get_u64();
    std::uint32_t crc = f.get_u32();
    if (f.get_bytes(4) != "TEND") throw CorruptionError(name + ": bad footer magic");
    if (body_end != d.size() - kFooterSize) throw CorruptionError(name + ": length mismatch");
    if (verify_crc && crc32c(d.data(), d.size() - 8) != crc) throw CorruptionError(name + ": checksum mismatch");
    return d.substr(kHeaderSize, d.size() - kHeaderSize - kFooterSize);
}

}  // namespace

std::string frame(std::string_view kind, std::string_view body) {
    ByteWriter w;
    w.put_bytes("TARN");
    std::string k(kind);
    k.resize(4, ' ');
    w.put_bytes(k);
    w.put_u32(kFormatVersion);
    w.put_bytes(body);
    w.put_u64(w.size());
    std::uint32_t crc = crc32c(w.data().data(), w.size());
    w.put_u32(crc);
    w.put_bytes("TEND");
    return w.data();
}

std::string_view unframe(std::string_view data, std::string_view kind, const std::string& name) {
    return check_frame(data, kind, name, true);
}

IndexFile::IndexFile(const std::string& path, std::string_view kind, bool verify_crc) : map_(path) {
    std::string_view d(reinterpret_cast<const char*>(map_.data()), map_.size());
    body_ = check_frame(d, kind, path, verify_crc);
}

void IndexFile::verify() const {
    std::string_view d(reinterpret_cast<const char*>(map_.data()), map_.size());
    check_frame(d, "", map_.path(), true);
}

std::string verify_file(const std::string& path) {
    MappedFile m(path);
    std::string_view d(reinterpret_cast<const char*>(m.data()), m.size());
    check_frame(d, "", path, true);
    return std::string(d.substr(4, 4));
}

// ------------------------------------------------------------------ helpers

void write_atomic(const std::string& path, std::string_view data) {
    std::string tmp = path + ".tmp";
    {
        FileWriter w(tmp, "");
        w.write(data);
        w.close(true);
    }
    rename(tmp, path);
    auto parent = std::filesystem::path(path).parent_path().string();
    sync_dir(parent.empty() ? "." : parent);
}

std::string read_file(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) sys_error("open", path);
    std::string out;
    char buf[1 << 16];
    for (;;) {
        ssize_t r = ::read(fd, buf, sizeof buf);
        if (r < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            sys_error("read", path);
        }
        if (r == 0) break;
        out.append(buf, static_cast<std::size_t>(r));
    }
    ::close(fd);
    return out;
}

bool exists(const std::string& path) {
    struct stat st;
    return ::stat(path.c_str(), &st) == 0;
}

std::uint64_t file_size(const std::string& path) {
    struct stat st;
    if (::stat(path.c_str(), &st) != 0) sys_error("stat", path);
    return static_cast<std::uint64_t>(st.st_size);
}

void remove(const std::string& path) {
    if (!FaultInjector::allow("unlink")) throw InjectedFault("unlink " + path);
    if (::unlink(path.c_str()) != 0 && errno != ENOENT) sys_error("unlink", path);
}

void rename(const std::string& from, const std::string& to) {
    if (!FaultInjector::allow("rename")) throw InjectedFault("rename " + from);
    if (::rename(from.c_str(), to.c_str()) != 0) sys_error("rename", from);
}

void sync_dir(const std::string& dir) {
    if (!FaultInjector::allow("fsync-dir")) throw InjectedFault("fsync " + dir);
    int fd = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) sys_error("open", dir);
    ::fsync(fd);
    ::close(fd);
}

void create_dirs(const std::string& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) throw Error("mkdir " + dir + ": " + ec.message());
}

std::vector<std::string> list_dir(const std::string& dir) {
    std::vector<std::string> out;
    DIR* d = ::opendir(dir.c_str());
    if (!d) sys_error("opendir", dir);
    while (struct dirent* e = ::readdir(d)) {
        std::string n = e->d_name;
        if (n == "." || n == "..") continue;
        out.push_back(n);
    }
    ::closedir(d);
    return out;
}

std::string join(const std::string& dir, const std::string& name) {
    if (dir.empty()) return name;
    if (dir.back() == '/') return dir + name;
    return dir + "/" + name;
}

DirLock::DirLock(const std::string& dir) {
    std::string p = join(dir, "LOCK");
    fd_ = ::open(p.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd_ < 0) sys_error("open", p);
    if (::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd_);
        fd_ = -1;
        throw Error("index " + dir + " is locked by another writer");
    }
}

DirLock::~DirLock() {
    if (fd_ >= 0) {
        ::flock(fd_, LOCK_UN);
        ::close(fd_);
    }
}

}  // namespace tarn::fs
