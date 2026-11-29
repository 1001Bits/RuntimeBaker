// Faster Objects baker: minimal Havok 2014 packfile reader (bhkPhysicsSystem blobs).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "Havok.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <stdexcept>
#include <tuple>

namespace fobj::bake {

namespace {

class Reader {
public:
    explicit Reader(std::span<const std::uint8_t> b) : b_(b) {}
    template <class T>
    T At(std::size_t off) const {
        if (off > b_.size() || b_.size() - off < sizeof(T)) {  // never off + size: an offset made from the blob can wrap it
            throw std::runtime_error("packfile read past end");
        }
        T v;
        std::memcpy(&v, b_.data() + off, sizeof(T));
        return v;
    }
    std::size_t Size() const noexcept { return b_.size(); }
    std::span<const std::uint8_t> Bytes() const noexcept { return b_; }

private:
    std::span<const std::uint8_t> b_;
};

struct Section {
    std::string tag;
    std::uint32_t start = 0, local = 0, global = 0, virt = 0, exports = 0, imports = 0, end = 0;
};

// Limits on what a blob may say about itself. Offsets in a packfile are signed 32-bit, so a larger blob is not one; the
// longest real class name is under 64 characters; a blob holds one physics system (a few at most) with a handful of bodies.
// A blob outside them is "cannot parse", never an out-of-bounds read, a long loop or a large allocation.
constexpr std::size_t kMaxPackfileBytes = 0x7FFFFFFF;
constexpr std::size_t kMaxClassNameLength = 251;
constexpr std::size_t kMaxPhysicsSystems = 64;
constexpr std::size_t kMaxBodies = 65536;

}  // namespace

namespace {

struct Pack {
    std::vector<Section> secs;
    std::int32_t contentsSec = 0;
    std::size_t dataHeader = 0;  // offset of the contents section header in the blob
    std::vector<std::pair<std::int32_t, std::int32_t>> local;                  // table order
    std::vector<std::tuple<std::int32_t, std::int32_t, std::int32_t>> global;  // src, section, dst
    std::vector<std::tuple<std::int32_t, std::int32_t, std::int32_t>> virt;    // src, section, class name offset
    std::map<std::uint32_t, std::string> classNames;
};

Pack ParsePack(std::span<const std::uint8_t> blob) {
    const Reader r(blob);
    if (blob.size() > kMaxPackfileBytes) {
        throw std::runtime_error("packfile too large");
    }
    if (r.At<std::uint32_t>(0) != 0x57E0E057 || r.At<std::uint32_t>(4) != 0x10C0C010) {
        throw std::runtime_error("not a Havok packfile");
    }
    const auto version = r.At<std::int32_t>(12);
    if (r.At<std::uint8_t>(16) != 8 || r.At<std::uint8_t>(17) != 1) {
        throw std::runtime_error("packfile is not 64-bit little endian");
    }
    Pack pk;
    const auto nsec = r.At<std::int32_t>(20);
    pk.contentsSec = r.At<std::int32_t>(24);
    const auto classSec = r.At<std::int32_t>(32);
    if (nsec <= 0 || nsec > 16 || pk.contentsSec < 0 || pk.contentsSec >= nsec || classSec < 0 || classSec >= nsec) {
        throw std::runtime_error("bad packfile section table");
    }
    const std::int16_t predPad = version >= 11 ? r.At<std::int16_t>(62) : std::int16_t{0};
    if (predPad < 0) {
        throw std::runtime_error("bad packfile section table");
    }
    std::size_t p = 64 + static_cast<std::size_t>(predPad);
    for (int i = 0; i < nsec; ++i) {
        if (p > blob.size() || blob.size() - p < 48) {  // the tag and the seven offsets read below
            throw std::runtime_error("bad packfile section table");
        }
        Section s;
        for (std::size_t k = 0; k < 19 && blob[p + k]; ++k) {
            s.tag.push_back(static_cast<char>(blob[p + k]));
        }
        s.start = r.At<std::uint32_t>(p + 20);
        s.local = r.At<std::uint32_t>(p + 24);
        s.global = r.At<std::uint32_t>(p + 28);
        s.virt = r.At<std::uint32_t>(p + 32);
        s.exports = r.At<std::uint32_t>(p + 36);
        s.imports = r.At<std::uint32_t>(p + 40);
        s.end = r.At<std::uint32_t>(p + 44);
        // start + end in 64 bits: in 32 an end of 0xFFFFFFFF wraps and passes.
        if (s.start > blob.size() || std::uint64_t{s.start} + s.end > blob.size() || s.local > s.global || s.global > s.virt ||
            s.virt > s.exports || s.exports > s.end) {
            throw std::runtime_error("bad packfile section header");
        }
        if (i == pk.contentsSec) {
            pk.dataHeader = p;
        }
        pk.secs.push_back(s);
        p += version >= 11 ? 0x40 : 0x30;
    }
    const Section& cs = pk.secs[static_cast<std::size_t>(classSec)];
    const std::size_t classEnd = std::min(static_cast<std::size_t>(cs.start) + cs.local, blob.size());
    for (std::size_t q = cs.start; q + 5 < classEnd && blob[q + 4] == 0x09;) {
        std::size_t z = q + 5;
        while (z < blob.size() && blob[z]) {
            ++z;
        }
        if (z - (q + 5) > kMaxClassNameLength) {
            throw std::runtime_error("bad packfile class name");
        }
        pk.classNames[static_cast<std::uint32_t>(q + 5 - cs.start)] =
            std::string(reinterpret_cast<const char*>(blob.data() + q + 5), z - (q + 5));
        q = z + 1;
    }
    // Fixups are offsets: -1 marks padding, any other negative value is damage (it would index in front of the data).
    const Section& ds = pk.secs[static_cast<std::size_t>(pk.contentsSec)];
    const std::size_t d0 = ds.start;
    for (std::size_t q = d0 + ds.local; q + 8 <= d0 + ds.global; q += 8) {
        const auto src = r.At<std::int32_t>(q);
        if (src != -1) {
            const auto dst = r.At<std::int32_t>(q + 4);
            if (src < 0 || dst < 0) {
                throw std::runtime_error("bad packfile fixup");
            }
            pk.local.emplace_back(src, dst);
        }
    }
    for (std::size_t q = d0 + ds.global; q + 12 <= d0 + ds.virt; q += 12) {
        const auto src = r.At<std::int32_t>(q);
        if (src != -1) {
            const auto dst = r.At<std::int32_t>(q + 8);
            if (src < 0 || dst < 0) {
                throw std::runtime_error("bad packfile fixup");
            }
            pk.global.emplace_back(src, r.At<std::int32_t>(q + 4), dst);
        }
    }
    for (std::size_t q = d0 + ds.virt; q + 12 <= d0 + ds.exports; q += 12) {
        const auto src = r.At<std::int32_t>(q);
        if (src != -1) {
            if (src < 0) {
                throw std::runtime_error("bad packfile fixup");
            }
            pk.virt.emplace_back(src, r.At<std::int32_t>(q + 4), r.At<std::int32_t>(q + 8));
        }
    }
    return pk;
}

constexpr std::size_t kMotionCinfoSize = 0x70;  // sizeof(hknpMotionCinfo), hk_2014 64-bit
constexpr std::size_t kBodyCinfoSize = 0x60;

std::size_t Pad16(std::size_t n) { return (n + 15) & ~std::size_t{15}; }

}  // namespace

std::optional<std::vector<std::uint8_t>> HavokStripMotion(std::span<const std::uint8_t> blob, std::string* error) {
    try {
        const Pack pk = ParsePack(blob);
        const Section& ds = pk.secs[static_cast<std::size_t>(pk.contentsSec)];
        const std::size_t d0 = ds.start;
        // The contents section's header is patched in place at the end: it must lie in front of the data it describes.
        if (pk.dataHeader + 48 > d0) {
            throw std::runtime_error("packfile section table inside its data");
        }
        std::vector<std::uint8_t> data(blob.begin() + static_cast<std::ptrdiff_t>(d0),
                                       blob.begin() + static_cast<std::ptrdiff_t>(d0 + ds.local));
        auto u32 = [&](std::size_t off) {
            if (off > data.size() || data.size() - off < 4) {
                throw std::runtime_error("packfile data read past end");
            }
            std::uint32_t v;
            std::memcpy(&v, data.data() + off, 4);
            return v;
        };
        auto put32 = [&](std::size_t off, std::uint32_t v) {
            if (off > data.size() || data.size() - off < 4) {
                throw std::runtime_error("packfile data write past end");
            }
            std::memcpy(data.data() + off, &v, 4);
        };
        auto localTarget = [&](std::int32_t src) -> std::optional<std::int32_t> {
            for (const auto& [s, d] : pk.local) {
                if (s == src) {
                    return d;
                }
            }
            return std::nullopt;
        };
        std::vector<std::pair<std::size_t, std::size_t>> removed;
        std::vector<std::int32_t> dropLocal;
        bool motion = false;
        std::size_t systems = 0;
        for (const auto& [src, sec, cls] : pk.virt) {
            const auto it = pk.classNames.find(static_cast<std::uint32_t>(cls));
            if (it == pk.classNames.end() || it->second != "hknpPhysicsSystemData") {
                continue;
            }
            // The object with its two arrays (motion cinfos at +0x30, body cinfos at +0x40, 16 bytes each) must lie inside the
            // data: everything below reads and writes at offsets from it. ParsePack refused negative fixups.
            const std::size_t o = static_cast<std::size_t>(src);
            if (o > data.size() || data.size() - o < 0x50 || ++systems > kMaxPhysicsSystems) {
                throw std::runtime_error("bad physics system data in the packfile");
            }
            if (const auto bodies = localTarget(src + 0x40)) {
                const auto nb = static_cast<std::int32_t>(u32(o + 0x48));
                for (std::int32_t i = 0; i < nb; ++i) {
                    const std::size_t q = static_cast<std::size_t>(*bodies) + kBodyCinfoSize * static_cast<std::size_t>(i);
                    if (u32(q + 12) != 0x7FFFFFFF) {
                        motion = true;
                        put32(q + 12, 0x7FFFFFFF);
                    }
                }
            }
            const auto mc = localTarget(src + 0x30);
            const auto nm = static_cast<std::int32_t>(u32(o + 0x38));
            if (mc && nm > 0) {
                motion = true;
                const std::size_t a = static_cast<std::size_t>(*mc);
                removed.emplace_back(a, a + Pad16(kMotionCinfoSize * static_cast<std::size_t>(nm)));
                dropLocal.push_back(src + 0x30);
                std::memset(data.data() + o + 0x30, 0, 8);
                put32(o + 0x38, 0);
                put32(o + 0x3C, 0x80000000u);
            }
        }
        if (!motion) {
            return std::vector<std::uint8_t>(blob.begin(), blob.end());
        }
        std::sort(removed.begin(), removed.end());
        auto moved = [&](std::int32_t off) -> std::optional<std::int32_t> {
            std::size_t d = 0;
            for (const auto& [a, b] : removed) {
                if (static_cast<std::size_t>(off) >= b) {
                    d += b - a;
                } else if (static_cast<std::size_t>(off) >= a) {
                    return std::nullopt;
                }
            }
            return off - static_cast<std::int32_t>(d);
        };
        std::vector<std::uint8_t> out(blob.begin(), blob.begin() + static_cast<std::ptrdiff_t>(d0));
        std::size_t pos = 0;
        for (const auto& [a, b] : removed) {
            if (b > data.size()) {
                throw std::runtime_error("motion cinfo array past the data");
            }
            if (a < pos) {  // sorted: a range that starts inside the one before it
                throw std::runtime_error("motion cinfo arrays overlap");
            }
            out.insert(out.end(), data.begin() + static_cast<std::ptrdiff_t>(pos), data.begin() + static_cast<std::ptrdiff_t>(a));
            pos = b;
        }
        out.insert(out.end(), data.begin() + static_cast<std::ptrdiff_t>(pos), data.end());
        const std::size_t newLocal = out.size() - d0;
        auto pad = [&]() {
            while ((out.size() - d0) % 16) {
                out.push_back(0xFF);
            }
        };
        auto put = [&](std::int32_t v) {
            const auto* b = reinterpret_cast<const std::uint8_t*>(&v);
            out.insert(out.end(), b, b + 4);
        };
        for (const auto& [src, dst] : pk.local) {
            if (std::find(dropLocal.begin(), dropLocal.end(), src) != dropLocal.end()) {
                continue;
            }
            const auto s2 = moved(src), d2 = moved(dst);
            if (s2 && d2) {
                put(*s2);
                put(*d2);
            }
        }
        pad();
        const std::size_t newGlobal = out.size() - d0;
        for (const auto& [src, sec, dst] : pk.global) {
            const auto s2 = moved(src);
            const auto d2 = sec == pk.contentsSec ? moved(dst) : std::optional<std::int32_t>(dst);
            if (s2 && d2) {
                put(*s2);
                put(sec);
                put(*d2);
            }
        }
        pad();
        const std::size_t newVirt = out.size() - d0;
        for (const auto& [src, sec, cls] : pk.virt) {
            if (const auto s2 = moved(src)) {
                put(*s2);
                put(sec);
                put(cls);
            }
        }
        pad();
        const std::size_t newExports = out.size() - d0;
        out.insert(out.end(), blob.begin() + static_cast<std::ptrdiff_t>(d0 + ds.exports),
                   blob.begin() + static_cast<std::ptrdiff_t>(d0 + ds.end));
        const std::size_t newImports = newExports + (ds.imports - ds.exports);
        const std::size_t newEnd = out.size() - d0;
        const std::uint32_t fields[6] = {static_cast<std::uint32_t>(newLocal), static_cast<std::uint32_t>(newGlobal),
                                         static_cast<std::uint32_t>(newVirt), static_cast<std::uint32_t>(newExports),
                                         static_cast<std::uint32_t>(newImports), static_cast<std::uint32_t>(newEnd)};
        std::memcpy(out.data() + pk.dataHeader + 24, fields, sizeof fields);
        return out;
    } catch (const std::exception& e) {
        if (error) {
            *error = e.what();
        }
        return std::nullopt;
    }
}

bool HavokSummary::AllStatic() const noexcept {
    return std::all_of(bodies.begin(), bodies.end(), [](const HavokBody& b) { return b.Static(); });
}

bool HavokSummary::AllLayer(std::uint32_t layer) const noexcept {
    return std::all_of(bodies.begin(), bodies.end(), [&](const HavokBody& b) { return b.Layer() == layer; });
}

std::optional<HavokSummary> ReadHavokSummary(std::span<const std::uint8_t> blob, std::string* error) {
    try {
        const Reader r(blob);
        if (blob.size() > kMaxPackfileBytes) {
            throw std::runtime_error("packfile too large");
        }
        if (r.At<std::uint32_t>(0) != 0x57E0E057 || r.At<std::uint32_t>(4) != 0x10C0C010) {
            throw std::runtime_error("not a Havok packfile");
        }
        const auto version = r.At<std::int32_t>(12);
        if (r.At<std::uint8_t>(16) != 8 || r.At<std::uint8_t>(17) != 1) {
            throw std::runtime_error("packfile is not 64-bit little endian");
        }
        const auto nsec = r.At<std::int32_t>(20);
        const auto contentsSec = r.At<std::int32_t>(24);
        const auto classSec = r.At<std::int32_t>(32);
        HavokSummary out;
        const auto predPad = r.At<std::int16_t>(62);  // read first: it proves the 64 header bytes the version text lies in
        for (std::size_t i = 40; i < 56 && blob[i]; ++i) {
            out.contentsVersion.push_back(static_cast<char>(blob[i]));
        }
        if (version >= 11 && predPad < 0) {
            throw std::runtime_error("bad packfile section table");
        }
        std::size_t p = 64 + (version >= 11 ? static_cast<std::size_t>(predPad) : 0);
        if (nsec <= 0 || nsec > 16 || contentsSec < 0 || contentsSec >= nsec || classSec < 0 || classSec >= nsec) {
            throw std::runtime_error("bad packfile section table");
        }
        std::vector<Section> secs;
        for (int i = 0; i < nsec; ++i) {
            if (p > blob.size() || blob.size() - p < 48) {  // the tag and the seven offsets read below
                throw std::runtime_error("bad packfile section table");
            }
            Section s;
            for (std::size_t k = 0; k < 19 && blob[p + k]; ++k) {
                s.tag.push_back(static_cast<char>(blob[p + k]));
            }
            s.start = r.At<std::uint32_t>(p + 20);
            s.local = r.At<std::uint32_t>(p + 24);
            s.global = r.At<std::uint32_t>(p + 28);
            s.virt = r.At<std::uint32_t>(p + 32);
            s.exports = r.At<std::uint32_t>(p + 36);
            s.imports = r.At<std::uint32_t>(p + 40);
            s.end = r.At<std::uint32_t>(p + 44);
            // start + end in 64 bits: in 32 an end of 0xFFFFFFFF wraps and passes.
            if (s.start > blob.size() || std::uint64_t{s.start} + s.end > blob.size() || s.local > s.global || s.global > s.virt ||
                s.virt > s.exports) {
                throw std::runtime_error("bad packfile section header");
            }
            secs.push_back(s);
            p += version >= 11 ? 0x40 : 0x30;
        }
        // Class names: {u32 signature, 0x09, name, NUL} entries.
        std::map<std::uint32_t, std::string> classNames;
        {
            const Section& cs = secs[static_cast<std::size_t>(classSec)];
            const std::size_t classEnd = std::min(static_cast<std::size_t>(cs.start) + cs.local, blob.size());
            std::size_t q = cs.start;
            while (q + 5 < classEnd && blob[q + 4] == 0x09) {
                std::size_t z = q + 5;
                while (z < blob.size() && blob[z]) {
                    ++z;
                }
                if (z - (q + 5) > kMaxClassNameLength) {
                    throw std::runtime_error("bad packfile class name");
                }
                classNames[static_cast<std::uint32_t>(q + 5 - cs.start)] =
                    std::string(reinterpret_cast<const char*>(blob.data() + q + 5), z - (q + 5));
                q = z + 1;
            }
        }
        const Section& ds = secs[static_cast<std::size_t>(contentsSec)];
        const std::size_t d0 = ds.start;
        std::map<std::int32_t, std::int32_t> local;
        for (std::size_t q = d0 + ds.local; q + 8 <= d0 + ds.global; q += 8) {
            const auto src = r.At<std::int32_t>(q);
            if (src != -1) {
                local[src] = r.At<std::int32_t>(q + 4);
            }
        }
        std::vector<std::pair<std::int32_t, std::string>> objects;
        for (std::size_t q = d0 + ds.virt; q + 12 <= d0 + ds.exports; q += 12) {
            const auto src = r.At<std::int32_t>(q);
            if (src == -1) {
                continue;
            }
            const auto cls = r.At<std::uint32_t>(q + 8);
            const auto it = classNames.find(cls);
            objects.emplace_back(src, it != classNames.end() ? it->second : std::string("?"));
            out.objectClasses.push_back(objects.back().second);
        }
        for (const auto& [off, cls] : objects) {
            if (cls == "hknpConvexPolytopeShape" && off >= 0) {
                out.hullVertices.push_back(r.At<std::uint16_t>(d0 + static_cast<std::size_t>(off) + 48));  // vertex hkRelArray size
                continue;
            }
            if (cls != "hknpPhysicsSystemData") {
                continue;
            }
            // Fixups are offsets: a negative one (other than the -1 padding, skipped above) would index in front of the data.
            if (off < 0) {
                throw std::runtime_error("bad packfile fixup");
            }
            const auto n = r.At<std::int32_t>(d0 + static_cast<std::size_t>(off) + 0x48);  // in range, so off + 0x40 cannot overflow
            const auto arr = local.find(off + 0x40);
            if (arr == local.end() || n < 0 || n > 4096) {
                continue;
            }
            if (arr->second < 0 || out.bodies.size() + static_cast<std::size_t>(n) > kMaxBodies) {
                throw std::runtime_error("bad packfile body array");
            }
            for (std::int32_t i = 0; i < n; ++i) {
                const std::size_t q = d0 + static_cast<std::size_t>(arr->second) + 0x60 * static_cast<std::size_t>(i);
                HavokBody b;
                b.motionId = r.At<std::uint32_t>(q + 12);
                b.filterInfo = r.At<std::uint32_t>(q + 20);
                out.bodies.push_back(b);
            }
        }
        return out;
    } catch (const std::exception& e) {
        if (error) {
            *error = e.what();
        }
        return std::nullopt;
    }
}

}  // namespace fobj::bake
