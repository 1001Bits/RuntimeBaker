// Faster Objects FO4: the pipeline's cache on disk (lessons torchfire-crash, usvfs-copy-crash, report 1.13 and 1.14, section 6
// item 22). Under the cache root, never under Data:
//   scan\                                  the scanner's extracts and results
//   meshes\precombined\fobj\<id>-<hash>\   one baked cell: its files and fobj-entry.json. <hash> covers the file names and bytes, so
//                                          a folder name is never reused for other content. No load-order id appears in a name.
//   pipeline\index\<plan key>.json         the plan key's current folder, or why its bake was refused (kept across launches)
//   pipeline\sessions\<session key>.bin    every row of one load order + policy: what a second launch reads instead of parsing
//   pipeline\last.txt                      the newest session, for the plans a launch needs before the game reads any plugin
//   scaled\<key>.bin                       engine-scaled collision (the census' havokscale format and key)
//   scaled\wanted\<key>.req / .refused     a shape a bake wanted and the cache lacked, asked of the engine at a main menu / refused by it
// Plan keys are built from plugin + local ids, not load-order ids: interior room keys hold runtime form ids, and a bake must
// survive a plugin moving in the load order. The bytes a plan key bakes to do not depend on where a plugin loads, except for the
// root node's name, which nothing reads.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "inject/Plan.h"
#include "pipeline/Policy.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace fobj::bake {
class ArchiveSet;
}

namespace fobj::pipeline {

inline constexpr std::string_view kEntryMarker = "fobj-entry.json";
inline constexpr std::string_view kTomeMarker = "fobj-tome.json";

struct CachePaths {
    std::filesystem::path root;
    std::filesystem::path Scan() const { return root / L"scan"; }
    // vis\fobj\<root>-<scene hash>\: one tome and its marker. The hash covers everything the optimizer reads (the scene's tile
    // input) and the tome rules' version, so a folder name is never reused for another tome.
    std::filesystem::path Tomes() const { return root / L"vis" / L"fobj"; }
    std::filesystem::path TomeFolder(std::string_view folder) const;
    std::filesystem::path Scaled() const { return root / L"scaled"; }
    // scaled\wanted\<key>.req: what the engine needs to make one shape (ScaledWant); <key>.refused: the engine could not, and why.
    std::filesystem::path ScaledWanted() const { return Scaled() / L"wanted"; }
    std::filesystem::path Entries() const { return root / L"meshes" / L"precombined" / L"fobj"; }
    std::filesystem::path Work() const { return root / L"pipeline"; }
    std::filesystem::path Index() const { return Work() / L"index"; }
    std::filesystem::path Sessions() const { return Work() / L"sessions"; }
    std::filesystem::path Last() const { return Work() / L"last.txt"; }
    std::filesystem::path EntryFolder(std::string_view folder) const;
    std::filesystem::path IndexFile(std::string_view planKey) const;
    std::filesystem::path SessionFile(std::string_view sessionKey) const;
};

struct EntryFile {
    std::string disk;  // its name in the folder: fixed by the key's position in the plan, never by its runtime value
    std::uint32_t keyIndex{0};
    bool physics{false};
    std::uint64_t size{0};
    std::uint32_t crc{0};
};
// A source the bake consulted. Empty origin: it resolved nowhere (a file appearing there later changes the result).
struct EntrySource {
    std::string path, origin;
    bool loose{false};
    std::uint64_t size{0};
    std::int64_t mtime{0};
    std::uint32_t crc{0};
};
struct EntryScaled {
    std::string key;
    bool hit{false};  // false: the unscaled copy is in the file and was counted
    std::uint64_t size{0};
};
struct Entry {
    std::string planKey;
    std::string folder;   // empty for a refusal
    std::string refused;  // non-empty: this plan key with these sources does not bake (never retried, lesson torchfire-crash)
    std::vector<EntryFile> files;
    std::vector<EntrySource> sources;
    std::vector<EntryScaled> scaled;
    std::uint32_t Unscaled() const noexcept;
};

std::string EntryToJson(const Entry& entry);
bool EntryFromJson(std::string_view text, Entry& out, std::string* why) noexcept;

// The index row of a plan key: the entry itself for a refusal, a pointer to the folder otherwise.
bool ReadEntryFor(const CachePaths& paths, std::string_view planKey, Entry& out, std::string* why) noexcept;
std::error_code WriteIndexRow(const CachePaths& paths, const Entry& entry) noexcept;

// Every file of the folder: size always; with `full` also its CRC and the load-time block check. A cell with one bad file is
// rebaked whole (lesson: partial cache). False with the reason.
bool VerifyEntryFiles(const CachePaths& paths, const Entry& entry, bool full, std::string* why) noexcept;

// No archive opened: loose sources by size and time, and a source that was not loose must not have become loose; the scaled
// files likewise. For a session whose archive list is unchanged.
bool SourcesUnchangedQuick(const CachePaths& paths, const Entry& entry, const std::filesystem::path& dataRoot, std::string* why) noexcept;
// A loose file's size and time (seconds since 1970, as the baker stamps them), looked up without opening it: from the launch's
// listing of Data\meshes and Data\materials (AssetView), or a folder at a time (LooseProbe, for the plans served before the data
// load). Nothing: no loose file there.
struct LooseStat {
    std::uint64_t size{0};
    std::int64_t mtime{0};
};
using LooseLookup = std::function<std::optional<LooseStat>(std::string_view archivePath)>;
// The same check through such a lookup.
bool SourcesUnchangedQuick(const CachePaths& paths, const Entry& entry, const LooseLookup& loose, std::string* why) noexcept;
// Against the open archives: a changed location is only a change when the bytes differ too. `updated` receives the identities
// as they are now when only the location moved. Reads source files only when they moved.
bool SourcesUnchanged(const CachePaths& paths, const Entry& entry, bake::ArchiveSet& archives, Entry* updated, std::string* why);

// Archives as the session saw them: a replaced or added archive invalidates the session (then every entry is checked by content).
struct FileStamp {
    std::string path;
    std::uint64_t size{0};
    std::int64_t mtime{0};
    bool operator==(const FileStamp&) const = default;
};
std::vector<FileStamp> StampFiles(const std::vector<std::string>& utf8Paths) noexcept;

struct SessionRow {
    inject::CellPlan plan;
    RepairClass repair{RepairClass::Listed};
    Recipe recipe{Recipe::None};
    bool refused{false};
    std::string reason;
    std::string planKey;  // a refused bake: its index row says which sources would earn it another try
};
struct Session {
    std::string key, scanKey, loadOrderStamp;
    bool complete{false};
    // The loose meshes and materials and the archives as this launch saw them (AssetView::stamp): another stamp is a session miss,
    // so every entry's sources are checked again and every tome's scene is built and hashed again (a loose file only a tome's
    // neighbour geometry reads is in no entry's sources).
    std::string assetStamp;
    // Cells with replaced meshes left for a later launch (bClassReplacedMeshes bakes so many a launch): the next launch misses.
    std::uint32_t deferred{0};
    // The rows are right as far as they go, though the run may not have finished (complete false: saved when a table was published,
    // before the previs was done): the plans before the next data load may serve them, the next worker still plans again.
    bool servable{false};
    std::vector<FileStamp> archives;
    std::vector<FileStamp> plugins;
    std::vector<SessionRow> rows;
    std::vector<inject::VisPlan> tomes;  // our previs of the blocks and interiors the rows rebuilt
};

// A tome folder: the file (size always, CRC with `full`) and the marker naming it. False with the reason.
bool VerifyTome(const CachePaths& paths, const inject::VisPlan& tome, bool full, std::string* why) noexcept;
// The tome a folder holds: size and CRC from its marker into `tome` (folder and disk set by the caller), then VerifyTome.
bool LoadTome(const CachePaths& paths, inject::VisPlan& tome, bool full, std::string* why) noexcept;
// Writes the tome, then its marker (the marker last: a folder without one is never read and is swept as a leftover).
std::error_code WriteTome(const CachePaths& paths, const inject::VisPlan& tome, std::span<const std::uint8_t> bytes) noexcept;
std::error_code SaveSession(const CachePaths& paths, const Session& session) noexcept;
bool LoadSession(const std::filesystem::path& file, Session& out, std::string* why) noexcept;
// Hash of the files that decide the load order before the game starts (plugins.txt, Fallout4.ccc).
std::string LoadOrderStamp(const std::filesystem::path& pluginsTxt, const std::filesystem::path& cccFile) noexcept;

// A scaled collision shape a bake wanted and the scaled cache did not hold (iScaledCollision=1): the unscaled packfile and the scales
// the engine clones it with. Written by the bake that used the unscaled copy (in the game or the offline tool), so a later launch can
// ask the engine for it at its main menu without baking anything; removed once scaled\<key>.bin is there, or replaced by a refusal.
struct ScaledWant {
    std::string key;
    float scale{1.0f};
    float thenScale{1.0f};
    std::vector<std::uint8_t> source;
};
enum class ScaledState : std::uint8_t {
    Have,     // scaled\<key>.bin exists
    Wanted,   // a request is on record
    Refused,  // the engine could not make it: never asked again
    Unknown,  // none of these: a bake from before requests were kept
};
ScaledState ScaledStateOf(const CachePaths& paths, std::string_view key) noexcept;
// Atomic; nothing when the key already has a file, a request or a refusal.
std::error_code WriteScaledWant(const CachePaths& paths, const ScaledWant& want) noexcept;
bool ReadScaledWant(const CachePaths& paths, std::string_view key, ScaledWant& out, std::string* why) noexcept;
// The engine's shape: scaled\<key>.bin, then the request goes.
std::error_code StoreScaled(const CachePaths& paths, std::string_view key, std::span<const std::uint8_t> bytes) noexcept;
// The engine could not make it: <key>.refused with the reason, then the request goes.
std::error_code RefuseScaled(const CachePaths& paths, std::string_view key, std::string_view why) noexcept;
// An unreadable request goes (the cell that wanted it rebakes and records it again).
void DropScaledWant(const CachePaths& paths, std::string_view key) noexcept;
// What a request file holds (and its check), for the self test.
std::vector<std::uint8_t> ScaledWantBytes(const ScaledWant& want);
bool ParseScaledWant(std::span<const std::uint8_t> bytes, ScaledWant& out, std::string* why) noexcept;

struct EntrySweep {
    std::uint64_t before{0}, removed{0}, after{0}, kept{0}, indexRemoved{0}, sessionsRemoved{0}, tempRemoved{0}, bytesRemoved{0};
    std::uint64_t tomesBefore{0}, tomesRemoved{0}, tomesKept{0}, tomesAfter{0};
    bool countOk{false};
    std::string error;
};
// Removes entry folders no kept session names (only folders carrying our marker), the index rows that point at them, sessions
// beyond the newest `keepSessions`, and leftovers of earlier processes; then counts again: `after` must equal `kept` (the Skyrim
// leak of 1,245 files). `extraKeep`: folders this run reached that no saved session names yet.
EntrySweep SweepEntries(const CachePaths& paths, std::size_t keepSessions, const std::unordered_set<std::string>& extraKeep) noexcept;

}  // namespace fobj::pipeline
