// Faster Objects FO4: where the player stood in the newest saves, for the bake order before any cell attached. At the main menu
// (and on the first start after an install, when there is the most to bake) the host knows no recent cell yet; the worker then
// starts from the cells around the player's location in the newest saves, newest save first, and after those from the cells the
// player was near in the last session. Once cells attach in the game, those take over.
//
// Read only, on the worker thread: a few small reads per save (its header, plugin list, file location table, the Player Location
// entry and two form-id array slots), every offset and length checked against the file and a read budget. Saves can be partial,
// corrupt or another game version's: any failure leaves that save out, and no save at all leaves the order as it was.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace fobj::scan {
class World;
}

namespace fobj::pipeline::saves {

// Random access to a save's bytes. Read: true only when all `n` bytes at `offset` were read.
class ByteSource {
public:
    virtual ~ByteSource() = default;
    virtual std::uint64_t Size() const noexcept = 0;
    virtual bool Read(std::uint64_t offset, void* out, std::size_t n) noexcept = 0;
};

class MemorySource final : public ByteSource {
public:
    explicit MemorySource(std::span<const std::uint8_t> bytes) noexcept : bytes_(bytes) {}
    std::uint64_t Size() const noexcept override { return bytes_.size(); }
    bool Read(std::uint64_t offset, void* out, std::size_t n) noexcept override;

private:
    std::span<const std::uint8_t> bytes_;
};

// A form as its plugin names it: the same in any load order.
struct PluginForm {
    std::string plugin;      // file name, as the save or the load order writes it
    std::uint32_t local{0};  // id within the plugin: the low 24 bits (12 for a light plugin)
    bool Empty() const noexcept { return plugin.empty(); }
    friend bool operator==(const PluginForm&, const PluginForm&) = default;
};

// One save's Player Location. Exterior: `space` is the worldspace and the grid is the cell the player stands in. Interior: `space`
// is the interior cell (and `lastWorld` the last exterior worldspace or nothing; its grid means nothing then).
struct SaveLocation {
    std::string why;                 // empty: parsed; else why not
    std::uint32_t version{0};        // the header's version: 11 (1.1.x), 15 (1.10 and later, VR included)
    std::uint32_t formVersion{0};    // 61 (1.1.x), 67 (VR 1.2.72), 68 (OG 1.10.x), 69 (AE 1.11.x)
    std::string gameVersion;         // "1.10.163.0"
    std::string place;               // the header's location name, as the load screen shows it
    PluginForm space;                // Player Location's second RefID: the worldspace, or the interior cell
    PluginForm lastWorld;            // its first RefID
    std::uint32_t spaceId{0};        // the second RefID as the save's own load order has it (FF: created, no plugin form)
    std::int32_t coorX{0}, coorY{0};  // as stored
    float pos[3]{};
    std::int32_t gridX{0}, gridY{0};  // the cell under `pos` (floor of pos / 4096); the stored coordinates when pos is not finite
    bool Ok() const noexcept { return why.empty(); }
};
SaveLocation ParseSave(ByteSource& source) noexcept;
SaveLocation ParseSaveFile(const std::filesystem::path& file) noexcept;

// The newest `count` *.fos files of a folder by last write time, newest first. Empty when the folder cannot be listed.
std::vector<std::filesystem::path> NewestSaves(const std::filesystem::path& folder, std::size_t count) noexcept;

// [General] sLocalSavePath of an INI text, if it has one (case-insensitive section and key; ';' and '#' start comments).
std::optional<std::string> IniValue(std::string_view text, std::string_view section, std::string_view key);
// The game's save folder: <myGames>\<sLocalSavePath> as Fallout4.ini, then Fallout4Custom.ini set it (the later wins), else
// <myGames>\Saves. `myGames`: Documents\My Games\<the game's folder> (Fallout4, F4SE's save folder name, Fallout4VR).
std::filesystem::path GameSaveFolder(const std::filesystem::path& myGames) noexcept;

// The load order as the bake knows it: plugin names by engine slot (full 00..FD, light FE + 12 bit slot).
class LoadOrderNames {
public:
    // The next plugin in load order and its slot: `top` for a full plugin, `lightSlot` for a light one.
    void Add(std::string_view name, bool light, std::uint32_t top, std::uint32_t lightSlot);
    static LoadOrderNames Of(const scan::World& world);
    bool Empty() const noexcept { return files_.empty(); }
    // The engine id in this load order, 0 when the plugin is not loaded.
    std::uint32_t Join(const PluginForm& form) const noexcept;
    // Plugin and local id of an engine id; empty for a created (FF) id or one no plugin holds.
    PluginForm Split(std::uint32_t id) const;

private:
    struct File {
        std::string name;
        bool light{false};
        std::uint32_t top{0}, lightSlot{0};
    };
    std::vector<File> files_;
    std::unordered_map<std::string, std::size_t> byName_;  // lower case
    std::vector<int> full_ = std::vector<int>(256, -1);
    std::unordered_map<std::uint32_t, std::size_t> light_;
};

// A cell of the load order, as the seed needs it: its winning copy's worldspace (0: interior) and grid.
struct KnownCell {
    std::uint32_t id{0}, world{0};
    std::int32_t x{0}, y{0};
    bool grid{false};  // an exterior cell with a grid (never a worldspace's persistent cell)
};
std::vector<KnownCell> KnownCells(const scan::World& world);

struct SeedInput {
    std::span<const KnownCell> cells;
    const LoadOrderNames* names{nullptr};
    std::span<const SaveLocation> saves;  // newest first; failed ones are skipped
    std::span<const PluginForm> recent;   // the last session's recent cells, newest first
    int radius{2};                        // exteriors: the (2r+1) x (2r+1) cells around the player's, ring by ring
    std::size_t cap{256};
};
struct Seed {
    std::vector<std::uint32_t> cells;  // the newest save's cell, its rings, the next save's ...; then the last session's cells
    // savesUsed: saves whose location this load order has (also when an earlier save already named its cells); fromRecent: cells
    // only the last session's list added.
    std::uint32_t savesUsed{0}, fromRecent{0};
    int newest{-1};                    // index in SeedInput::saves of the newest save used
    std::uint32_t newestSpace{0};      // its worldspace (exterior) or cell (interior), engine id
    bool newestInterior{false};
    std::int32_t newestX{0}, newestY{0};
};
// Pure: no file, no engine. Each cell once, at its first place.
Seed SeedCells(const SeedInput& input);

// The last session's recent cells, one "plugin|local id" line each (newest first), under a version line.
std::string RecentText(std::span<const PluginForm> cells);
std::vector<PluginForm> ParseRecent(std::string_view text);

// The worker's whole seeding, with the world loaded: the newest `saves` saves of the game's save folder, then the recent-cells
// file. `line`: the one log line.
struct SeedRequest {
    std::filesystem::path myGames;     // Documents\My Games\<game folder>; empty: no save is read
    std::size_t saves{5};              // 0: no save is read
    std::filesystem::path recentFile;  // the last session's recent cells; empty: none
};
struct SeedResult {
    std::vector<std::uint32_t> cells;
    LoadOrderNames names;  // kept for RecentCells (the world is gone when the bake asks)
    std::string line;
};
SeedResult SeedFromSaves(const scan::World& world, const SeedRequest& request) noexcept;

// Worker thread: the host's recent cells, saved for the next session when they changed, at most every `interval`.
class RecentCells {
public:
    void Remember(std::span<const std::uint32_t> attached, const LoadOrderNames& names, const std::filesystem::path& file,
                  std::uint64_t nowMs, std::uint64_t intervalMs = 30000) noexcept;

private:
    std::vector<std::uint32_t> last_;
    std::uint64_t lastWrite_{0};
    bool wrote_{false};
};

// ---- the order the bake takes its cells in -------------------------------------------------------------------------------------
// A unit of work's place: its cell and, for an exterior, its worldspace and grid.
struct Place {
    std::uint32_t cell{0}, world{0};
    std::int32_t x{0}, y{0};
    bool exterior{false};
};
// Hands out a list of jobs nearest the player first: a job whose cell is in `lately` (the host's attached cells or the saves' seed,
// newest first) by its place in that list; then the exteriors of the worldspace of the first `lately` cell `placeOf` knows, by grid
// distance (the larger of |dx| and |dy|) from it; then the rest. Ties keep the list's order, so an empty `lately` is the list's order.
// Asked before every job; the order is computed again (over the jobs not taken yet) only when `lately` changed.
class NearestFirst {
public:
    using PlaceOf = std::function<bool(std::uint32_t cell, Place& out)>;
    explicit NearestFirst(std::vector<Place> jobs);
    // The next job not taken yet (an index into the list), now taken; the list's size when every job is taken.
    std::size_t Next(const std::vector<std::uint32_t>& lately, const PlaceOf& placeOf);
    std::size_t Reorders() const noexcept { return reorders_; }

private:
    std::vector<Place> jobs_;
    std::vector<bool> taken_;
    std::vector<std::uint32_t> lately_;
    std::vector<std::size_t> order_;
    std::size_t cursor_{0}, reorders_{0};
    bool ordered_{false};
};

}  // namespace fobj::pipeline::saves
