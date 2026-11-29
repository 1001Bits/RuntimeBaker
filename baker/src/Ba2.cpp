// Faster Objects baker: read-only Fallout 4 GNRL BA2 archives (zlib entries).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "Ba2.h"

#include <chrono>
#include <cstring>
#include <fstream>
#include <system_error>

#include <zlib.h>

namespace fobj::bake {

std::string NormalizeArchivePath(std::string_view path) {
    std::string out;
    out.reserve(path.size());
    for (const char c : path) {
        if (c == '\\') {
            out.push_back('/');
        } else if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c - 'A' + 'a'));
        } else {
            out.push_back(c);
        }
    }
    std::size_t start = 0;
    while (start < out.size() && out[start] == '/') {
        ++start;
    }
    return out.substr(start);
}

std::filesystem::path PathFromUtf8(std::string_view utf8) {
    return std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

std::string Utf8FromPath(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

namespace {
constexpr std::uint32_t kLz4FrameMagic = 0x184D2204;
// One unpacked entry. No mesh or material comes near it; a record that says more is treated as damaged, so its size is never
// allocated.
constexpr std::uint32_t kMaxEntryBytes = 256u << 20;

// One LZ4 block, appending at `at`. Matches may reach into earlier blocks of the frame: they are all in `out`.
bool DecodeLz4Block(std::span<const std::uint8_t> in, std::span<std::uint8_t> out, std::size_t& at) {
    std::size_t p = 0;
    const auto extend = [&](std::size_t& length) {
        if (length != 15) {
            return true;
        }
        for (;;) {
            if (p >= in.size()) {
                return false;
            }
            const std::uint8_t more = in[p++];
            length += more;
            if (more != 255) {
                return true;
            }
        }
    };
    while (p < in.size()) {
        const std::uint8_t token = in[p++];
        std::size_t literals = token >> 4;
        if (!extend(literals) || literals > in.size() - p || literals > out.size() - at) {
            return false;
        }
        if (literals) {
            std::memcpy(out.data() + at, in.data() + p, literals);
        }
        p += literals;
        at += literals;
        if (p == in.size()) {
            return true;  // the last sequence has no match
        }
        if (in.size() - p < 2) {
            return false;
        }
        const std::size_t offset = in[p] | (std::size_t{in[p + 1]} << 8);
        p += 2;
        std::size_t match = token & 15;
        if (!extend(match)) {
            return false;
        }
        match += 4;
        if (offset == 0 || offset > at || match > out.size() - at) {
            return false;
        }
        for (std::size_t i = 0; i < match; ++i, ++at) {  // byte by byte: a match may overlap what it writes
            out[at] = out[at - offset];
        }
    }
    return true;
}
}  // namespace

bool DecodeLz4Frame(std::span<const std::uint8_t> in, std::span<std::uint8_t> out, std::string* error) {
    const auto fail = [&](const char* why) {
        if (error) {
            *error = why;
        }
        return false;
    };
    const auto u32At = [&](std::size_t at) {
        std::uint32_t v = 0;
        std::memcpy(&v, in.data() + at, 4);
        return v;
    };
    if (in.size() < 7 || u32At(0) != kLz4FrameMagic) {
        return fail("not an LZ4 frame");
    }
    const std::uint8_t flags = in[4];
    if ((flags >> 6) != 1) {
        return fail("unknown LZ4 frame version");
    }
    std::size_t p = 6 + ((flags & 0x08) ? 8 : 0) + ((flags & 0x01) ? 4 : 0) + 1;  // FLG, BD, content size, dictionary id, header checksum
    const bool blockChecksum = (flags & 0x10) != 0;
    std::size_t at = 0;
    for (;;) {
        if (in.size() < 4 || p > in.size() - 4) {
            return fail("truncated LZ4 frame");
        }
        const std::uint32_t word = u32At(p);
        p += 4;
        if (word == 0) {
            break;  // the end mark; a content checksum may follow
        }
        const std::size_t size = word & 0x7FFFFFFFu;
        if (size > in.size() - p) {
            return fail("an LZ4 block runs past the frame");
        }
        if (word & 0x80000000u) {
            if (size > out.size() - at) {
                return fail("LZ4 data larger than its entry says");
            }
            std::memcpy(out.data() + at, in.data() + p, size);
            at += size;
        } else if (!DecodeLz4Block(in.subspan(p, size), out, at)) {
            return fail("damaged LZ4 block");
        }
        p += size + (blockChecksum ? 4 : 0);
    }
    if (at != out.size()) {
        return fail("LZ4 data smaller than its entry says");
    }
    return true;
}

Ba2Archive::~Ba2Archive() {
    if (file_) {
        std::fclose(file_);
    }
}

namespace {

bool ReadExact(std::FILE* f, void* dst, std::size_t n) { return std::fread(dst, 1, n, f) == n; }

std::int64_t FileMTime(const std::filesystem::path& p) {
    std::error_code ec;
    const auto t = std::filesystem::last_write_time(p, ec);
    if (ec) {
        return 0;
    }
    const auto sys = std::chrono::clock_cast<std::chrono::system_clock>(t);
    return std::chrono::duration_cast<std::chrono::seconds>(sys.time_since_epoch()).count();
}

std::uint32_t Crc32(const std::vector<std::uint8_t>& b) {
    return static_cast<std::uint32_t>(crc32(0L, b.data(), static_cast<uInt>(b.size())));
}

}  // namespace

bool Ba2Archive::Open(const std::string& path, std::string* error) {
    path_ = path;
    // The path is UTF-8: open it through the wide API so non-ASCII install folders work.
    const std::filesystem::path native = PathFromUtf8(path);
    mtime_ = FileMTime(native);
    file_ = _wfopen(native.c_str(), L"rb");
    if (!file_) {
        if (error) {
            *error = "cannot open " + path;
        }
        return false;
    }
    char magic[4], type[4];
    std::uint32_t version = 0, count = 0;
    std::uint64_t nameOffset = 0;
    if (!ReadExact(file_, magic, 4) || !ReadExact(file_, &version, 4) || !ReadExact(file_, type, 4) ||
        !ReadExact(file_, &count, 4) || !ReadExact(file_, &nameOffset, 8)) {
        if (error) {
            *error = "short header in " + path;
        }
        return false;
    }
    if (std::memcmp(magic, "BTDX", 4) != 0 || std::memcmp(type, "GNRL", 4) != 0) {
        if (error) {
            *error = "not a GNRL BA2: " + path;
        }
        return false;
    }
    if (version != 1 && version != 7 && version != 8) {
        if (error) {
            *error = "unsupported BA2 version " + std::to_string(version) + " in " + path;
        }
        return false;
    }
    // The file count is not trusted further than the file: every file has a 36-byte record after the 24-byte header.
    std::error_code sizeError;
    const std::uintmax_t fileSize = std::filesystem::file_size(native, sizeError);
    if (sizeError || fileSize < 24 || count > (fileSize - 24) / 36) {
        if (error) {
            *error = "file count larger than the archive in " + path;
        }
        return false;
    }
    size_ = static_cast<std::uint64_t>(fileSize);
    std::vector<std::uint8_t> records(static_cast<std::size_t>(count) * 36);
    if (!records.empty() && !ReadExact(file_, records.data(), records.size())) {
        if (error) {
            *error = "short record table in " + path;
        }
        return false;
    }
    if (_fseeki64(file_, static_cast<long long>(nameOffset), SEEK_SET) != 0) {
        if (error) {
            *error = "bad name table offset in " + path;
        }
        return false;
    }
    entries_.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint16_t len = 0;
        if (!ReadExact(file_, &len, 2)) {
            if (error) {
                *error = "short name table in " + path;
            }
            return false;
        }
        std::string name(len, '\0');
        if (len && !ReadExact(file_, name.data(), len)) {
            if (error) {
                *error = "short name in " + path;
            }
            return false;
        }
        Entry e;
        const std::uint8_t* r = records.data() + static_cast<std::size_t>(i) * 36;
        std::memcpy(&e.offset, r + 16, 8);
        std::memcpy(&e.packed, r + 24, 4);
        std::memcpy(&e.unpacked, r + 28, 4);
        entries_[NormalizeArchivePath(name)] = e;
    }
    return true;
}

bool Ba2Archive::Read(const Entry& entry, std::vector<std::uint8_t>& out, std::string* error) {
    // Before anything is allocated: the bytes the record names must lie inside the archive, and the unpacked size under the ceiling.
    const std::uint64_t stored = entry.packed ? entry.packed : entry.unpacked;
    if (entry.unpacked > kMaxEntryBytes || entry.offset > size_ || stored > size_ - entry.offset) {
        if (error) {
            *error = "damaged entry record in " + path_;
        }
        return false;
    }
    if (_fseeki64(file_, static_cast<long long>(entry.offset), SEEK_SET) != 0) {
        if (error) {
            *error = "seek failed in " + path_;
        }
        return false;
    }
    out.assign(entry.unpacked, 0);
    if (entry.packed == 0) {
        if (entry.unpacked && !ReadExact(file_, out.data(), entry.unpacked)) {
            if (error) {
                *error = "short entry in " + path_;
            }
            return false;
        }
        return true;
    }
    std::vector<std::uint8_t> packed(entry.packed);
    if (!ReadExact(file_, packed.data(), packed.size())) {
        if (error) {
            *error = "short packed entry in " + path_;
        }
        return false;
    }
    if (packed.size() >= 4 && std::memcmp(packed.data(), &kLz4FrameMagic, 4) == 0) {
        std::string why;
        if (!DecodeLz4Frame(packed, out, &why)) {
            if (error) {
                *error = why + " in " + path_;
            }
            return false;
        }
        return true;
    }
    uLongf destLen = entry.unpacked;
    const int rc = uncompress(out.data(), &destLen, packed.data(), static_cast<uLong>(packed.size()));
    if (rc != Z_OK || destLen != entry.unpacked) {
        if (error) {
            *error = "zlib error " + std::to_string(rc) + " in " + path_;
        }
        return false;
    }
    return true;
}

bool ArchiveSet::Add(const std::string& path, std::string* error) {
    auto archive = std::make_unique<Ba2Archive>();
    if (!archive->Open(path, error)) {
        return false;
    }
    for (const auto& [name, entry] : archive->Entries()) {
        index_[name] = {archive.get(), entry};
    }
    archives_.push_back(std::move(archive));
    return true;
}

void ArchiveSet::SetLooseRoot(const std::filesystem::path& dataRoot) {
    loose_.clear();
    for (const char* sub : {"meshes", "materials"}) {
        const std::filesystem::path dir = dataRoot / sub;
        std::error_code ec;
        if (!std::filesystem::is_directory(dir, ec)) {
            continue;
        }
        for (auto it = std::filesystem::recursive_directory_iterator(
                 dir, std::filesystem::directory_options::skip_permission_denied, ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
            if (it->is_regular_file(ec)) {
                const auto rel = std::filesystem::relative(it->path(), dataRoot, ec);
                if (!ec) {
                    const std::u8string name = rel.generic_u8string();
                    loose_[NormalizeArchivePath(std::string_view(reinterpret_cast<const char*>(name.data()), name.size()))] = it->path();
                }
            }
        }
    }
}

bool ArchiveSet::Contains(std::string_view name) const {
    const std::string n = NormalizeArchivePath(name);
    return loose_.contains(n) || index_.contains(n);
}

bool ArchiveSet::Peek(std::string_view name, SourceIdentity& id) const {
    const std::string n = NormalizeArchivePath(name);
    if (const auto lit = loose_.find(n); lit != loose_.end()) {
        std::error_code ec;
        const std::uintmax_t size = std::filesystem::file_size(lit->second, ec);
        if (ec) {
            return false;
        }
        id = {n, Utf8FromPath(lit->second), true, static_cast<std::uint64_t>(size), FileMTime(lit->second), 0};
        return true;
    }
    const auto it = index_.find(n);
    if (it == index_.end()) {
        return false;
    }
    id = {n, it->second.first->Path(), false, it->second.second.unpacked, it->second.first->MTime(), 0};
    return true;
}

bool ArchiveSet::Read(std::string_view name, std::vector<std::uint8_t>& out, std::string* error, SourceIdentity* id) {
    const std::string n = NormalizeArchivePath(name);
    if (const auto lit = loose_.find(n); lit != loose_.end()) {
        std::ifstream f(lit->second, std::ios::binary);
        if (!f) {
            if (error) {
                *error = "cannot read loose file " + Utf8FromPath(lit->second);
            }
            return false;
        }
        out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        if (id) {
            *id = {n, Utf8FromPath(lit->second), true, out.size(), FileMTime(lit->second), Crc32(out)};
        }
        return true;
    }
    const auto it = index_.find(n);
    if (it == index_.end()) {
        if (error) {
            *error = "not in any archive: " + std::string(name);
        }
        return false;
    }
    if (!it->second.first->Read(it->second.second, out, error)) {
        return false;
    }
    if (id) {
        *id = {n, it->second.first->Path(), false, out.size(), it->second.first->MTime(), Crc32(out)};
    }
    return true;
}

}  // namespace fobj::bake
