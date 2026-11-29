// Faster Objects FO4: where the player stood in the newest saves.
//
// ---- the save format (Fallout 4 .fos files are not compressed) -----------------------------------------------------------------
// Sources: UESP "Skyrim Mod:Save File Format" (the file location table, global data tables, RefIDs and form-id array, which
// Fallout 4 keeps), the community Fallout 4 notes on the header (gist luckydonald/5428cc9348f1b410823165f8cfe00bdd, "Fallout 4 save
// file format"; Nexus forums topic 3481260 "save file format documentation": the Skyrim header, a 4-byte-per-pixel screenshot and
// a game version string after it), and the fallrim tools' ReSaver, which reads Fallout 4 saves with the same scheme. Every field
// used here was checked against real saves on disk (20 Nov 2026): OG 1.10.163 and 1.10.114 (form version 68), AE 1.11.191, 221
// and 240 (69), VR 1.2.72 (67), and one 1.1.30 save (61); the interior cells against the plugins' own CELL records.
//
// Little endian. A wstring is a uint16 byte count and that many 8-bit characters, no terminator.
//   0x00  char[12]  "FO4_SAVEGAME"
//   0x0C  uint32    headerSize: the bytes of the header that follows (100..113 in the samples; it holds four wstrings)
//   0x10  header    uint32 version (11: 1.1.x; 15: 1.10 and later, VR too), uint32 saveNumber, wstring playerName,
//                   uint32 playerLevel, wstring playerLocation, wstring playtime, wstring playerRaceEditorId, uint16 playerSex,
//                   float32 playerCurExp, float32 playerLvlUpExp, uint64 FILETIME, uint32 shotWidth, uint32 shotHeight
//                   (the last 8 bytes of the header)
//   0x10 + headerSize   uint8 screenshot[shotWidth * shotHeight * 4] (RGBA)
//   then  uint8     formVersion (61: 1.1.x, 67: VR 1.2.72, 68: OG 1.10.x, 69: AE 1.11.x)
//         wstring   gameVersion ("1.10.163.0"; in every sample, header versions 11 and 15)
//         uint32    pluginInfoSize: the bytes of the plugin info that follows
//         pluginInfo  uint8 count, wstring[count]: the full plugins in the save's load order (a form id's high byte indexes it);
//                   then, when bytes of pluginInfoSize remain (form versions 68 and 69), uint16 lightCount, wstring[lightCount]:
//                   the light plugins (a light form id is FE sss iii: slot sss of this list, local id iii)
//   then  fileLocationTable, 100 bytes, absolute file offsets:
//         +0  formIDArrayCountOffset  +4  unknownTable3Offset    +8  globalDataTable1Offset  +12 globalDataTable2Offset
//         +16 changeFormsOffset       +20 globalDataTable3Offset +24 globalDataTable1Count   +28 globalDataTable2Count
//         +32 globalDataTable3Count   +36 changeFormCount        +40 uint32 unused[15]       (all uint32)
//         Some saves hold zeros in the whole table (seen in VR 1.2.72 and OG 1.10.163 saves of full size): global data table 1 then
//         still starts right after the table, as it does in every other sample, and the form-id array is not known.
//   globalDataTable1  entries {uint32 type, uint32 length, uint8 data[length]}, types 0..11 in order; 1 = Player Location
//   at formIDArrayCountOffset  uint32 count, uint32 formIDArray[count] (form ids in the save's load order)
//
// Player Location (global data type 1; 30 bytes in every sample, Skyrim's has one byte more):
//   +0  uint32   nextObjectId
//   +4  RefID    worldSpace1: exterior: the worldspace; interior: the last exterior worldspace, or none
//   +7  int32    coorX
//   +11 int32    coorY
//   +15 RefID    worldSpace2: exterior: the worldspace (the same as worldSpace1); interior: the interior CELL. Checked against the
//                plugins: Fallout4.esm 0016D8 Vault111Cryo, 001E5D DmndDugoutInn01, 03D7DC FallonsDepartmentStore01, DLCNukaWorld.esm
//                018597 DLC04HubOperatorLair01, each the save's own file name
//   +18 float32  posX, posY, posZ: the player in that worldspace or cell. An exterior cell is floor(pos / 4096); the stored
//                coordinates can lag it by one (a VR save: coor -7,-8 at y = -33096, which is cell -9)
// RefID: 3 bytes, big endian; the top 2 bits are the type, the low 22 the value.
//   0: formIDArray[value - 1], value 0 is none (DLC04HubOperatorLair01 above came through the array this way)
//   1: a form of the first plugin (Fallout4.esm), id = value
//   2: a created form, FF000000 | value
//   3: unknown
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "pipeline/SaveLocations.h"

#include "World.h"
#include "core/Cache.h"
#include "core/Paths.h"

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <limits>
#include <unordered_set>

namespace fobj::pipeline::saves {
namespace fs = std::filesystem;
namespace {

constexpr char kMagic[12] = {'F', 'O', '4', '_', 'S', 'A', 'V', 'E', 'G', 'A', 'M', 'E'};
constexpr std::uint32_t kMinHeaderSize = 46;          // every field with empty strings
constexpr std::uint32_t kMaxHeaderSize = 4096;        // 100..113 seen: four short wstrings
constexpr std::uint32_t kMaxShotSide = 8192;          // 512 and 640 seen
constexpr std::uint32_t kMaxPluginInfo = 4u << 20;    // 254 full and 4096 light names fit well under this
constexpr std::uint64_t kReadBudget = 6u << 20;       // bytes one save may cost us: the plugin info, and a few small reads
constexpr std::uint32_t kFileLocationTableSize = 100;  // 25 uint32
constexpr std::uint32_t kPlayerLocation = 1;
constexpr std::uint32_t kPlayerLocationSize = 30;
constexpr std::uint32_t kMaxGlobalEntries = 32;        // table 1 holds 12 in every sample
constexpr std::uint32_t kMaxGlobalLength = 64u << 20;
constexpr float kCellSize = 4096.0f;

// Every read of a save goes through here: bounds against the file, and the budget.
class Cursor {
public:
    explicit Cursor(ByteSource& source) noexcept : source_(source), size_(source.Size()) {}
    std::uint64_t Size() const noexcept { return size_; }
    bool Bytes(std::uint64_t offset, void* out, std::size_t n) noexcept {
        if (offset > size_ || n > size_ - offset || n > kReadBudget - std::min(spent_, kReadBudget)) return false;
        spent_ += n;
        return source_.Read(offset, out, n);
    }
    template <class T>
    bool Value(std::uint64_t& offset, T& out) noexcept {
        if (!Bytes(offset, &out, sizeof out)) return false;
        offset += sizeof out;
        return true;
    }
    bool WString(std::uint64_t& offset, std::string& out) noexcept {
        std::uint16_t n = 0;
        if (!Value(offset, n)) return false;
        try {
            out.assign(n, '\0');
        } catch (...) {
            return false;
        }
        if (n && !Bytes(offset, out.data(), n)) return false;
        offset += n;
        return true;
    }
    // A wstring's length only (the header's strings we do not keep).
    bool SkipWString(std::uint64_t& offset) noexcept {
        std::uint16_t n = 0;
        if (!Value(offset, n) || offset + n > size_) return false;
        offset += n;
        return true;
    }

private:
    ByteSource& source_;
    std::uint64_t size_;
    std::uint64_t spent_{0};
};

struct RefId {
    std::uint32_t type{3}, value{0};
};
RefId DecodeRefId(const std::uint8_t* b) noexcept {
    const std::uint32_t v = (std::uint32_t(b[0]) << 16) | (std::uint32_t(b[1]) << 8) | b[2];
    return {v >> 22, v & 0x3FFFFFu};
}

std::string LowerAscii(std::string_view text) {
    std::string out(text);
    for (auto& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

std::int32_t GridOf(float v, std::int32_t fallback) noexcept {
    if (!std::isfinite(v) || std::fabs(v) > 1.0e9f) return fallback;
    return static_cast<std::int32_t>(std::floor(v / kCellSize));
}

class FileSource final : public ByteSource {
public:
    explicit FileSource(const fs::path& file) noexcept {
        handle_ = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
        LARGE_INTEGER size{};
        if (handle_ != INVALID_HANDLE_VALUE && GetFileSizeEx(handle_, &size) && size.QuadPart > 0) size_ = static_cast<std::uint64_t>(size.QuadPart);
    }
    ~FileSource() override {
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
    }
    FileSource(const FileSource&) = delete;
    FileSource& operator=(const FileSource&) = delete;
    bool Open() const noexcept { return handle_ != INVALID_HANDLE_VALUE; }
    std::uint64_t Size() const noexcept override { return size_; }
    bool Read(std::uint64_t offset, void* out, std::size_t n) noexcept override {
        auto* p = static_cast<std::uint8_t*>(out);
        while (n) {
            OVERLAPPED at{};
            at.Offset = static_cast<DWORD>(offset);
            at.OffsetHigh = static_cast<DWORD>(offset >> 32);
            const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(n, 1u << 20));
            DWORD got = 0;
            if (!ReadFile(handle_, p, chunk, &got, &at) || got == 0) return false;
            p += got;
            offset += got;
            n -= got;
        }
        return true;
    }

private:
    HANDLE handle_{INVALID_HANDLE_VALUE};
    std::uint64_t size_{0};
};

std::optional<std::string> ReadSmallFile(const fs::path& file, std::size_t limit) noexcept {
    std::error_code e;
    if (!fs::is_regular_file(file, e)) return std::nullopt;
    return ReadWholeFile(file, limit);
}

fs::path WidePath(std::string_view text) {
    // INI files are written in the ANSI code page more often than in UTF-8; UTF-8 first when it is valid.
    const auto convert = [&](UINT page, DWORD flags) {
        const int n = MultiByteToWideChar(page, flags, text.data(), static_cast<int>(text.size()), nullptr, 0);
        std::wstring out(static_cast<std::size_t>(std::max(n, 0)), L'\0');
        if (n > 0) MultiByteToWideChar(page, flags, text.data(), static_cast<int>(text.size()), out.data(), n);
        return out;
    };
    if (text.empty()) return {};
    auto wide = convert(CP_UTF8, MB_ERR_INVALID_CHARS);
    if (wide.empty()) wide = convert(CP_ACP, 0);
    return fs::path(wide);
}

}  // namespace

bool MemorySource::Read(std::uint64_t offset, void* out, std::size_t n) noexcept {
    if (offset > bytes_.size() || n > bytes_.size() - offset) return false;
    if (n) std::memcpy(out, bytes_.data() + offset, n);
    return true;
}

SaveLocation ParseSave(ByteSource& source) noexcept {
    SaveLocation out;
    const auto fail = [&](std::string_view why) {
        try {
            out.why.assign(why);
        } catch (...) {
        }
        if (out.why.empty()) out.why = "?";
        return out;
    };
    try {
        Cursor c(source);
        std::uint64_t at = 0;
        char magic[12]{};
        if (!c.Bytes(0, magic, sizeof magic) || std::memcmp(magic, kMagic, sizeof magic) != 0) return fail("not a Fallout 4 save");
        at = 12;
        std::uint32_t headerSize = 0;
        if (!c.Value(at, headerSize) || headerSize < kMinHeaderSize || headerSize > kMaxHeaderSize) return fail("bad header size");
        const std::uint64_t headerEnd = 16 + std::uint64_t(headerSize);
        std::uint32_t saveNumber = 0, level = 0;
        if (!c.Value(at, out.version) || !c.Value(at, saveNumber)) return fail("short header");
        if (out.version < 11 || out.version > 64) return fail(std::format("header version {}", out.version));
        // playerName, playerLevel, playerLocation, playtime, playerRaceEditorId
        if (!c.SkipWString(at) || !c.Value(at, level) || !c.WString(at, out.place) || !c.SkipWString(at) || !c.SkipWString(at))
            return fail("short header");
        at += 2 + 4 + 4 + 8;  // sex, experience, experience for the next level, FILETIME
        if (at + 8 != headerEnd) return fail("the header's size does not match its fields");
        std::uint32_t width = 0, height = 0;
        if (!c.Value(at, width) || !c.Value(at, height) || width > kMaxShotSide || height > kMaxShotSide) return fail("bad screenshot size");
        at = headerEnd + std::uint64_t(width) * height * 4;
        std::uint8_t formVersion = 0;
        if (!c.Value(at, formVersion) || !c.WString(at, out.gameVersion)) return fail("short file after the screenshot");
        out.formVersion = formVersion;
        std::uint32_t pluginInfoSize = 0;
        if (!c.Value(at, pluginInfoSize) || pluginInfoSize < 1 || pluginInfoSize > kMaxPluginInfo) return fail("bad plugin info size");
        const std::uint64_t pluginEnd = at + pluginInfoSize;
        std::uint8_t count = 0;
        if (!c.Value(at, count)) return fail("short plugin info");
        std::vector<std::string> plugins(count), light;
        for (auto& name : plugins)
            if (!c.WString(at, name) || at > pluginEnd) return fail("short plugin list");
        if (pluginEnd - at >= 2) {
            std::uint16_t lightCount = 0;
            if (!c.Value(at, lightCount) || lightCount > 4096) return fail("bad light plugin count");
            light.resize(lightCount);
            for (auto& name : light)
                if (!c.WString(at, name) || at > pluginEnd) return fail("short light plugin list");
        }
        if (at != pluginEnd) return fail("the plugin info's size does not match its lists");

        // The file location table.
        const std::uint64_t table = pluginEnd;
        std::uint32_t flt[10]{};
        if (!c.Bytes(table, flt, sizeof flt)) return fail("short file location table");
        const std::uint64_t formIds = flt[0];
        std::uint64_t global1 = flt[2];
        const std::uint32_t global1Count = flt[6];
        if (global1 == 0) global1 = table + kFileLocationTableSize;  // a zeroed table: table 1 follows it
        if (global1 < table + kFileLocationTableSize || global1 >= c.Size()) return fail("bad global data offset");

        // Global data table 1, entry by entry up to Player Location.
        std::uint8_t player[kPlayerLocationSize]{};
        bool found = false;
        std::uint64_t entry = global1;
        const std::uint32_t entries = global1Count ? std::min(global1Count, kMaxGlobalEntries) : kMaxGlobalEntries;
        for (std::uint32_t i = 0; i < entries && !found; ++i) {
            std::uint32_t type = 0, length = 0;
            std::uint64_t field = entry;
            if (!c.Value(field, type) || !c.Value(field, length) || length > kMaxGlobalLength || field + length > c.Size()) break;
            if (type == kPlayerLocation) {
                if (length < kPlayerLocationSize || !c.Bytes(field, player, sizeof player)) return fail("short Player Location");
                found = true;
            } else if (type > kPlayerLocation) {
                break;  // table 1's types come in order
            }
            entry = field + length;
        }
        if (!found) return fail("no Player Location in global data table 1");

        // Resolves a RefID to a form of a plugin the save names (empty: none, created or unknown).
        std::uint32_t formIdCount = 0;
        const bool haveFormIds = formIds != 0 && formIds + 4 <= c.Size() && [&] {
            std::uint64_t f = formIds;
            return c.Value(f, formIdCount) && formIds + 4 + std::uint64_t(formIdCount) * 4 <= c.Size();
        }();
        const auto resolve = [&](RefId ref, std::uint32_t& id) -> bool {
            id = 0;
            switch (ref.type) {
            case 0: {
                if (ref.value == 0 || !haveFormIds || ref.value > formIdCount) return false;
                return c.Bytes(formIds + 4 + std::uint64_t(ref.value - 1) * 4, &id, 4) && id != 0;
            }
            case 1: id = ref.value; return id != 0;
            case 2: id = 0xFF000000u | ref.value; return true;
            default: return false;
            }
        };
        const auto name = [&](std::uint32_t id) -> PluginForm {
            const std::uint32_t top = id >> 24;
            if (top == 0xFE) {
                const std::uint32_t slot = (id >> 12) & 0xFFFu;
                if (slot < light.size()) return {light[slot], id & 0xFFFu};
            } else if (top < plugins.size()) {
                return {plugins[top], id & 0xFFFFFFu};
            }
            return {};
        };
        const RefId space1 = DecodeRefId(player + 4), space2 = DecodeRefId(player + 15);
        std::memcpy(&out.coorX, player + 7, 4);
        std::memcpy(&out.coorY, player + 11, 4);
        std::memcpy(out.pos, player + 18, 12);
        out.gridX = GridOf(out.pos[0], out.coorX);
        out.gridY = GridOf(out.pos[1], out.coorY);
        std::uint32_t id1 = 0;
        if (resolve(space1, id1)) out.lastWorld = name(id1);
        if (!resolve(space2, out.spaceId)) return fail(space2.type == 0 && !haveFormIds ? "the location is in a plugin and the form-id array is not known" : "no location form");
        out.space = name(out.spaceId);
        if (out.space.Empty()) return fail(std::format("the location {:08X} is in no plugin the save lists", out.spaceId));
        return out;
    } catch (...) {
        return fail("parse failed");
    }
}

SaveLocation ParseSaveFile(const fs::path& file) noexcept {
    FileSource source(file);
    if (!source.Open()) {
        SaveLocation out;
        out.why = "cannot open";
        return out;
    }
    return ParseSave(source);
}

std::vector<fs::path> NewestSaves(const fs::path& folder, std::size_t count) noexcept {
    std::vector<fs::path> out;
    if (folder.empty() || count == 0) return out;
    try {
        struct Found {
            std::uint64_t time;
            std::wstring name;
        };
        std::vector<Found> found;
        WIN32_FIND_DATAW data{};
        const auto pattern = folder / L"*.fos";
        HANDLE find = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (find == INVALID_HANDLE_VALUE) return out;
        constexpr std::size_t kMaxListed = 100000;
        do {
            if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            const std::wstring_view name(data.cFileName);
            if (name.size() < 4 || Lower(name.substr(name.size() - 4)) != L".fos") continue;  // not *.fos~ and the like
            found.push_back({(std::uint64_t(data.ftLastWriteTime.dwHighDateTime) << 32) | data.ftLastWriteTime.dwLowDateTime, std::wstring(name)});
        } while (found.size() < kMaxListed && FindNextFileW(find, &data));
        FindClose(find);
        const auto newer = [](const Found& a, const Found& b) { return a.time != b.time ? a.time > b.time : a.name > b.name; };
        const auto keep = std::min(count, found.size());
        std::partial_sort(found.begin(), found.begin() + static_cast<std::ptrdiff_t>(keep), found.end(), newer);
        for (std::size_t i = 0; i < keep; ++i) out.push_back(folder / found[i].name);
    } catch (...) {
        out.clear();
    }
    return out;
}

std::optional<std::string> IniValue(std::string_view text, std::string_view section, std::string_view key) {
    const auto trim = [](std::string_view s) {
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\xEF' || s.front() == '\xBB' || s.front() == '\xBF'))
            s.remove_prefix(1);
        while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
        return s;
    };
    const auto wantSection = LowerAscii(section), wantKey = LowerAscii(key);
    std::optional<std::string> value;
    bool inSection = false;
    while (!text.empty()) {
        const auto end = text.find('\n');
        auto line = trim(text.substr(0, end));
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        if (line.empty() || line.front() == ';' || line.front() == '#') continue;
        if (line.front() == '[') {
            const auto close = line.find(']');
            inSection = close != std::string_view::npos && LowerAscii(trim(line.substr(1, close - 1))) == wantSection;
            continue;
        }
        if (!inSection) continue;
        const auto eq = line.find('=');
        if (eq == std::string_view::npos || LowerAscii(trim(line.substr(0, eq))) != wantKey) continue;
        value = std::string(trim(line.substr(eq + 1)));  // the last one in the file wins, as the engine reads it
    }
    return value;
}

fs::path GameSaveFolder(const fs::path& myGames) noexcept {
    try {
        if (myGames.empty()) return {};
        std::string local = "Saves\\";
        for (const wchar_t* ini : {L"Fallout4.ini", L"Fallout4Custom.ini"}) {
            if (const auto text = ReadSmallFile(myGames / ini, 1u << 20))
                if (auto value = IniValue(*text, "General", "sLocalSavePath"); value && !value->empty()) local = std::move(*value);
        }
        // "Saves\" as the INI writes it: the folder without its trailing separator (a drive root keeps it).
        while (local.size() > 3 && (local.back() == '\\' || local.back() == '/')) local.pop_back();
        const auto relative = WidePath(local);
        if (relative.empty()) return myGames / L"Saves";
        return relative.is_absolute() ? relative : myGames / relative;
    } catch (...) {
        return {};
    }
}

// ---- load order names ------------------------------------------------------------------------------------------------------------
void LoadOrderNames::Add(std::string_view name, bool light, std::uint32_t top, std::uint32_t lightSlot) {
    const std::size_t index = files_.size();
    files_.push_back({std::string(name), light, top & 0xFFu, lightSlot & 0xFFFu});
    byName_.try_emplace(LowerAscii(name), index);
    if (light) light_.try_emplace(lightSlot & 0xFFFu, index);
    else if (full_[top & 0xFFu] < 0) full_[top & 0xFFu] = static_cast<int>(index);
}

LoadOrderNames LoadOrderNames::Of(const scan::World& world) {
    LoadOrderNames names;
    for (std::size_t i = 0; i < world.files.size(); ++i) {
        const auto& slot = world.forms.Slot(i);
        names.Add(world.files[i].name, slot.light, slot.top, slot.lightSlot);
    }
    return names;
}

std::uint32_t LoadOrderNames::Join(const PluginForm& form) const noexcept {
    try {
        if (form.Empty()) return 0;
        const auto it = byName_.find(LowerAscii(form.plugin));
        if (it == byName_.end()) return 0;
        const auto& f = files_[it->second];
        return f.light ? 0xFE000000u | (f.lightSlot << 12) | (form.local & 0xFFFu) : (f.top << 24) | (form.local & 0xFFFFFFu);
    } catch (...) {
        return 0;
    }
}

PluginForm LoadOrderNames::Split(std::uint32_t id) const {
    const std::uint32_t top = id >> 24;
    if (top == 0xFF || id == 0) return {};
    if (top == 0xFE) {
        const auto it = light_.find((id >> 12) & 0xFFFu);
        return it == light_.end() ? PluginForm{} : PluginForm{files_[it->second].name, id & 0xFFFu};
    }
    const int f = full_[top];
    return f < 0 ? PluginForm{} : PluginForm{files_[static_cast<std::size_t>(f)].name, id & 0xFFFFFFu};
}

std::vector<KnownCell> KnownCells(const scan::World& world) {
    std::vector<KnownCell> out;
    out.reserve(world.CellIds().size());
    for (const auto cell : world.CellIds()) {
        const auto copies = world.CopiesOf(cell);
        if (copies.empty()) continue;
        const auto& rec = world.cells[copies.back()];
        KnownCell k;
        k.id = cell;
        k.world = rec.world;
        k.grid = rec.world != 0 && (rec.bits & scan::cellbits::kHasGrid) && !(rec.bits & scan::cellbits::kPersistentWorldCell);
        k.x = rec.gridX;
        k.y = rec.gridY;
        out.push_back(k);
    }
    return out;
}

// ---- the seed ----------------------------------------------------------------------------------------------------------------------
Seed SeedCells(const SeedInput& in) {
    Seed seed;
    if (!in.names || in.cap == 0) return seed;
    const int radius = std::clamp(in.radius, 0, 8);
    std::unordered_map<std::uint32_t, const KnownCell*> byId;
    std::unordered_set<std::uint32_t> worlds;
    byId.reserve(in.cells.size());
    for (const auto& c : in.cells) {
        byId.try_emplace(c.id, &c);
        if (c.grid) worlds.insert(c.world);
    }
    // Exterior cells by (worldspace, x, y), only for the worldspaces the saves name.
    std::vector<std::uint32_t> wanted;
    std::vector<std::uint32_t> resolved(in.saves.size(), 0);
    for (std::size_t i = 0; i < in.saves.size(); ++i) {
        if (!in.saves[i].Ok()) continue;
        resolved[i] = in.names->Join(in.saves[i].space);
        if (resolved[i] && worlds.contains(resolved[i])) wanted.push_back(resolved[i]);
    }
    const auto gridKey = [](std::uint32_t world, std::int32_t x, std::int32_t y) {
        return (std::uint64_t(world) << 32) ^ (std::uint64_t(static_cast<std::uint16_t>(x)) << 16) ^ static_cast<std::uint16_t>(y);
    };
    std::unordered_map<std::uint64_t, std::uint32_t> grid;
    if (!wanted.empty()) {
        for (const auto& c : in.cells)
            if (c.grid && std::find(wanted.begin(), wanted.end(), c.world) != wanted.end()) grid.try_emplace(gridKey(c.world, c.x, c.y), c.id);
    }
    std::unordered_set<std::uint32_t> taken;
    const auto add = [&](std::uint32_t cell) {
        if (cell && seed.cells.size() < in.cap && taken.insert(cell).second) seed.cells.push_back(cell);
    };
    for (std::size_t i = 0; i < in.saves.size() && seed.cells.size() < in.cap; ++i) {
        const auto space = resolved[i];
        if (!space) continue;
        std::uint32_t world = 0;
        std::int32_t cx = in.saves[i].gridX, cy = in.saves[i].gridY;
        bool interior = false;
        if (const auto it = byId.find(space); it != byId.end()) {
            // The location is a cell (an interior, as every sample has it).
            add(space);
            interior = it->second->world == 0;
            if (it->second->grid) {
                world = it->second->world;
                cx = it->second->x;
                cy = it->second->y;
            }
        } else if (worlds.contains(space)) {
            world = space;
        } else {
            continue;  // a worldspace or cell this load order does not have
        }
        if (world) {
            // The player's cell, then the rings around it, each ring in a fixed order.
            for (int ring = 0; ring <= radius; ++ring)
                for (int dy = -ring; dy <= ring; ++dy)
                    for (int dx = -ring; dx <= ring; ++dx) {
                        if (std::max(std::abs(dx), std::abs(dy)) != ring) continue;
                        if (const auto it = grid.find(gridKey(world, cx + dx, cy + dy)); it != grid.end()) add(it->second);
                    }
        }
        // A save counts when its location is in this load order, also when an earlier save already named its cells.
        if (seed.newest < 0) {
            seed.newest = static_cast<int>(i);
            seed.newestSpace = world ? world : space;
            seed.newestInterior = interior;
            seed.newestX = cx;
            seed.newestY = cy;
        }
        ++seed.savesUsed;
    }
    for (const auto& form : in.recent) {
        if (seed.cells.size() >= in.cap) break;
        const auto cell = in.names->Join(form);
        if (!cell || !byId.contains(cell)) continue;
        const auto before = seed.cells.size();
        add(cell);
        seed.fromRecent += static_cast<std::uint32_t>(seed.cells.size() - before);
    }
    return seed;
}

// ---- the last session's recent cells -------------------------------------------------------------------------------------------
constexpr std::string_view kRecentHeader = "FObjRecentCells 1";
constexpr std::size_t kMaxRecent = 59;

std::string RecentText(std::span<const PluginForm> cells) {
    std::string out(kRecentHeader);
    out += '\n';
    std::size_t n = 0;
    for (const auto& c : cells) {
        if (c.Empty() || c.plugin.find_first_of("|\r\n") != std::string::npos) continue;
        if (n++ >= kMaxRecent) break;
        out += std::format("{}|{:06X}\n", c.plugin, c.local);
    }
    return out;
}

std::vector<PluginForm> ParseRecent(std::string_view text) {
    std::vector<PluginForm> out;
    bool first = true;
    while (!text.empty() && out.size() < kMaxRecent) {
        const auto end = text.find('\n');
        auto line = text.substr(0, end);
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (first) {
            if (line != kRecentHeader) return {};
            first = false;
            continue;
        }
        const auto bar = line.rfind('|');
        if (bar == std::string_view::npos || bar == 0 || bar + 1 >= line.size() || line.size() - bar - 1 > 8) continue;
        std::uint32_t local = 0;
        bool ok = true;
        for (const char ch : line.substr(bar + 1)) {
            const int digit = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
            if (digit < 0) {
                ok = false;
                break;
            }
            local = local << 4 | static_cast<std::uint32_t>(digit);
        }
        if (ok) out.push_back({std::string(line.substr(0, bar)), local & 0xFFFFFFu});
    }
    return out;
}

void RecentCells::Remember(std::span<const std::uint32_t> attached, const LoadOrderNames& names, const fs::path& file, std::uint64_t nowMs,
                           std::uint64_t intervalMs) noexcept {
    try {
        if (attached.empty() || names.Empty() || file.empty()) return;
        if (std::equal(attached.begin(), attached.end(), last_.begin(), last_.end())) return;
        if (wrote_ && nowMs - lastWrite_ < intervalMs) return;
        std::vector<PluginForm> forms;
        for (const auto cell : attached)
            if (auto form = names.Split(cell); !form.Empty()) forms.push_back(std::move(form));
        last_.assign(attached.begin(), attached.end());
        lastWrite_ = nowMs;
        wrote_ = true;
        if (!forms.empty()) (void)AtomicWriteFile(file, std::string_view(RecentText(forms)));
    } catch (...) {
    }
}

// ---- the worker's whole seeding ------------------------------------------------------------------------------------------------
SeedResult SeedFromSaves(const scan::World& world, const SeedRequest& request) noexcept {
    SeedResult result;
    try {
        result.names = LoadOrderNames::Of(world);
        std::vector<SaveLocation> locations;
        std::vector<fs::path> files;
        fs::path folder;
        if (!request.myGames.empty() && request.saves > 0) {
            folder = GameSaveFolder(request.myGames);
            files = NewestSaves(folder, request.saves);
            for (const auto& file : files) locations.push_back(ParseSaveFile(file));
        }
        std::vector<PluginForm> recent;
        if (!request.recentFile.empty())
            if (const auto text = ReadSmallFile(request.recentFile, 64u << 10)) recent = ParseRecent(*text);
        const auto known = KnownCells(world);
        SeedInput input;
        input.cells = known;
        input.names = &result.names;
        input.saves = locations;
        input.recent = recent;
        const auto seed = SeedCells(input);
        result.cells = seed.cells;

        const auto edidOfCell = [&](std::uint32_t cell) -> std::string {
            const auto copies = world.CopiesOf(cell);
            if (copies.empty()) return std::format("{:08X}", cell);
            const auto edid = world.Str(world.cells[copies.back()].edidOff);
            return edid.empty() ? std::format("{:08X}", cell) : std::string(edid);
        };
        const auto edidOfWorld = [&](std::uint32_t id) -> std::string {
            for (auto it = world.worlds.rbegin(); it != world.worlds.rend(); ++it)
                if (it->fid == id && it->hasEdid) return std::string(world.Str(it->edidOff));
            return std::format("worldspace {:08X}", id);
        };
        std::string recentText = seed.fromRecent ? std::format(", {} of them from the last session", seed.fromRecent) : std::string();
        if (seed.newest >= 0) {
            const auto name = Utf8(files[static_cast<std::size_t>(seed.newest)].filename());
            const auto where = seed.newestInterior ? std::format("interior {}", edidOfCell(seed.newestSpace))
                                                   : std::format("{} {},{}", edidOfWorld(seed.newestSpace), seed.newestX, seed.newestY);
            result.line = std::format("bake order: seeded from {} saves (newest {}: {}), {} cells{}", seed.savesUsed, name, where, seed.cells.size(), recentText);
        } else {
            std::string why;
            if (request.myGames.empty() || request.saves == 0) why = "saves not read";
            else if (files.empty()) why = std::format("no save in {}", Utf8(folder));
            else if (!locations.empty() && !locations.front().Ok()) why = std::format("{}: {}", Utf8(files.front().filename()), locations.front().why);
            else why = "no saved location is in this load order";
            result.line = std::format("bake order: seeded from 0 saves ({}), {} cells{}", why, seed.cells.size(), recentText);
        }
    } catch (...) {
        result.cells.clear();
        result.line = "bake order: no seed (the saves could not be read)";
    }
    return result;
}

// ---- the order the bake takes its cells in -------------------------------------------------------------------------------------
NearestFirst::NearestFirst(std::vector<Place> jobs) : jobs_(std::move(jobs)), taken_(jobs_.size(), false) {}

std::size_t NearestFirst::Next(const std::vector<std::uint32_t>& lately, const PlaceOf& placeOf) {
    if (!ordered_ || lately != lately_) {
        // Scores as the previs order has them (Pipeline.cpp RecentScores): a recent cell below every distance, the newest the lowest.
        lately_ = lately;
        ordered_ = true;
        ++reorders_;
        std::unordered_map<std::uint32_t, std::int64_t> recent;
        const auto n = static_cast<std::int64_t>(lately.size());
        for (std::size_t i = 0; i < lately.size(); ++i) recent.try_emplace(lately[i], static_cast<std::int64_t>(i) - n - 1);
        Place here;
        bool haveHere = false;
        if (placeOf)
            for (const auto cell : lately)
                if (Place p; placeOf(cell, p) && p.exterior) {
                    here = p;
                    haveHere = true;
                    break;
                }
        std::vector<std::pair<std::int64_t, std::size_t>> scored;
        scored.reserve(jobs_.size());
        for (std::size_t i = 0; i < jobs_.size(); ++i) {
            if (taken_[i]) continue;
            const auto& job = jobs_[i];
            std::int64_t score = std::numeric_limits<std::int64_t>::max();
            if (const auto it = recent.find(job.cell); it != recent.end()) score = it->second;
            else if (haveHere && job.exterior && job.world == here.world)
                score = std::max(std::abs(static_cast<std::int64_t>(job.x) - here.x), std::abs(static_cast<std::int64_t>(job.y) - here.y));
            scored.emplace_back(score, i);
        }
        std::stable_sort(scored.begin(), scored.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        order_.clear();
        for (const auto& s : scored) order_.push_back(s.second);
        cursor_ = 0;
    }
    while (cursor_ < order_.size() && taken_[order_[cursor_]]) ++cursor_;
    if (cursor_ >= order_.size()) return jobs_.size();
    const auto pick = order_[cursor_++];
    taken_[pick] = true;
    return pick;
}

}  // namespace fobj::pipeline::saves
