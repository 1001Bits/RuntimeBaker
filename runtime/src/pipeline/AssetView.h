// Faster Objects FO4: the loose meshes and materials of one launch, and the resolver that tells a replaced mesh under a plugin's
// precombine (scan::AssetDrift) from a copy of the same bytes.
//
// The game's rule as the baker models it (baker/src/Ba2.h): a loose file under Data\meshes or Data\materials wins over every
// archive, and a later archive over an earlier one, archives in load order, per plugin "<stem> - *.ba2" sorted by name
// (scan::ArchivesForLoadOrder). Unverified in Ghidra: loose files win only with bInvalidateOlderFiles=1 (what every mod manager
// sets, and our labs), and archives named only in the INI lists are not modelled.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "AssetDrift.h"
#include "pipeline/BakeCache.h"

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fobj::scan {
class World;
}

namespace fobj::pipeline {

struct LooseFile {
    std::filesystem::path path;  // <data>\meshes\... with the names as they are on disk (the baker's loose index spells it so)
    std::uint64_t size{0};
    std::int64_t mtime{0};       // seconds since 1970, as the baker and BakeCache stamp files
};

// One listing of Data\meshes and Data\materials a launch, on the worker: FindFirstFileExW with the basic information and large
// fetches, so size and time come with the listing and no file is opened. Under a mod manager's virtual file system a walk of
// 100k files can take seconds (design A5): it is measured (seconds) and made once, and the bake's loose index is taken from it.
struct AssetView {
    // Lists the folders; `archives` (the session's archive stamps) go into the stamp. Never throws.
    static AssetView List(const std::filesystem::path& dataRoot, const std::vector<FileStamp>& archives) noexcept;
    const LooseFile* Find(std::string_view archivePath) const;
    std::optional<LooseStat> Stat(std::string_view archivePath) const;
    // The index bake::ArchiveSet::SetLooseFiles takes.
    std::unordered_map<std::string, std::filesystem::path> LooseIndex() const;

    std::unordered_map<std::string, LooseFile> loose;  // archive-style name -> file
    // SHA-256 of every (name, size, time) row sorted by name, the archive stamps and the loose-wins rule: what a session compares.
    std::string stamp;
    std::uint32_t folders{0};
    double seconds{0};
};

// Loose files looked up a folder at a time, each folder listed once: for the plans served before the data load (main thread),
// where a full walk would cost too much. Answers what AssetView::Stat answers.
class LooseProbe {
public:
    explicit LooseProbe(std::filesystem::path dataRoot) : root_(std::move(dataRoot)) {}
    std::optional<LooseStat> Stat(std::string_view archivePath);
    // Folders listed on disk (a folder its parent's listing does not hold is known missing without one).
    std::uint32_t Folders() const noexcept { return listings_; }

private:
    struct Folder {
        bool exists{false};
        std::unordered_map<std::string, LooseStat> files;
        std::unordered_set<std::string> folders;  // the names of its subfolders, normalized
    };
    // A folder is listed only when its parent was and holds it: a load order's sources name about a thousand archive folders, and
    // a Data folder with few loose files has almost none of them (SS2 lab, 29 Nov 2026: 970 folders cost 1.2 s, past the 250 ms the
    // plans before the data load may take, so no row was served before the first attach).
    const Folder& Probe(const std::string& folder);
    std::filesystem::path root_;
    std::unordered_map<std::string, Folder> folders_;
    std::uint32_t listings_{0};
};

// scan::AssetResolver over the real archives and the launch's listing. Baseline of a build: the last copy of the file among the
// archives of the plugins its builder could see (no loose file: a plugin's own build is made from what it ships). Now: the loose
// file, else the last archive's copy. Same archive: same bytes. Otherwise the size decides, and for an equal size the bytes,
// read once; such verdicts are kept on disk by both identities (path, origin, size, time), so a repack or a re-shipped identical
// mesh costs one read, ever.
class ArchiveAssets final : public scan::AssetResolver {
public:
    explicit ArchiveAssets(const AssetView& view);
    ~ArchiveAssets() override;
    ArchiveAssets(const ArchiveAssets&) = delete;
    ArchiveAssets& operator=(const ArchiveAssets&) = delete;
    // Every GNRL archive of every file of the world, as the bake opens them (voices and sounds left out, texture archives skipped),
    // with only their meshes indexed. False with the reason when an archive cannot be read: then nothing is compared (fail closed).
    bool Open(const scan::World& world, std::string* error);
    scan::AssetState Compare(const std::string& model, scan::u32 builder, const std::vector<scan::u8>& builderSet) override;
    void LoadVerdicts(const std::filesystem::path& file);
    void SaveVerdicts(const std::filesystem::path& file) const;

    std::uint32_t archives{0}, meshesIndexed{0}, pairsRead{0}, readFailures{0}, verdictsKnown{0};
    std::uint64_t bytesRead{0};

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    const AssetView& view_;
    std::map<std::string, bool> verdicts_;  // identity pair -> same bytes
    bool dirty_{false};
};

}  // namespace fobj::pipeline
