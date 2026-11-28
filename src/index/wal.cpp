#include "index/wal.h"

#include <cstdlib>

#include "util/bytes.h"
#include "util/crc32.h"

namespace tarn {

std::string Wal::file_name(std::uint64_t gen) {
    return "wal_" + std::to_string(gen) + ".log";
}

bool Wal::parse_name(const std::string& name, std::uint64_t& gen) {
    if (name.size() < 9 || name.rfind("wal_", 0) != 0 || name.substr(name.size() - 4) != ".log") return false;
    std::string num = name.substr(4, name.size() - 8);
    if (num.empty()) return false;
    for (char c : num)
        if (c < '0' || c > '9') return false;
    gen = std::strtoull(num.c_str(), nullptr, 10);
    return true;
}

Wal::Wal(const std::string& dir, std::uint64_t gen) : gen_(gen) {
    file_ = std::make_unique<fs::FileWriter>(fs::join(dir, file_name(gen)), "");
}

void Wal::append(Op op, std::string_view payload) {
    ByteWriter rec;
    rec.put_u8(static_cast<std::uint8_t>(op));
    rec.put_bytes(payload);
    ByteWriter head;
    head.put_u32(static_cast<std::uint32_t>(rec.size()));
    head.put_u32(crc32c(rec.data().data(), rec.size()));
    file_->write(head.data());
    file_->write(rec.data());
}

void Wal::flush() {
    if (file_) file_->flush();
}

void Wal::sync() {
    if (file_) file_->sync();
}

void Wal::close() {
    if (file_) file_->close(false);
    file_.reset();
}

std::vector<Wal::Record> Wal::read(const std::string& path, std::size_t* ignored) {
    std::string data = fs::read_file(path);
    std::vector<Record> out;
    std::size_t pos = 0;
    while (data.size() - pos >= 8) {
        ByteReader h(data.data() + pos, 8);
        std::uint32_t len = h.get_u32();
        std::uint32_t crc = h.get_u32();
        if (len == 0 || len > data.size() - pos - 8) break;
        const char* body = data.data() + pos + 8;
        if (crc32c(body, len) != crc) break;
        Record r;
        auto op = static_cast<std::uint8_t>(body[0]);
        if (op != 1 && op != 2) break;
        r.op = static_cast<Op>(op);
        r.payload.assign(body + 1, len - 1);
        out.push_back(std::move(r));
        pos += 8 + len;
    }
    if (ignored) *ignored = data.size() - pos;
    return out;
}

}  // namespace tarn
