// Faster Objects FO4: the loose meshes and materials of one launch, and the replaced-mesh resolver.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "pipeline/AssetView.h"

#include "Ba2.h"
#include "NifBounds.h"
#include "World.h"
#include "core/Cache.h"
#include "core/Hash.h"
#include "core/Paths.h"

#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <format>
#include <system_error>

namespace fobj::pipeline {
namespace fs = std::filesystem;
namespace {

// A FILETIME as the baker's FileMTime and BakeCache's FileSeconds turn a file's time into seconds: the same clock_cast, so a time
// from a listing equals the one a stat of that file gives.
std::int64_t Seconds(const FILETIME& t) noexcept {
    const auto ticks = static_cast<std::int64_t>((static_cast<std::uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime);
    const fs::file_time_type time{fs::file_time_type::duration{ticks}};
    const auto sys = std::chrono::clock_cast<std::chrono::system_clock>(time);
    return std::chrono::duration_cast<std::chrono::seconds>(sys.time_since_epoch()).count();
}

std::int64_t FollowedSeconds(const fs::path& p) noexcept {
    std::error_code e;
    const auto t = fs::last_write_time(p, e);
    if (e) return 0;
    const auto sys = std::chrono::clock_cast<std::chrono::system_clock>(t);
    return std::chrono::duration_cast<std::chrono::seconds>(sys.time_since_epoch()).count();
}

// A listed file's size and time. A symbolic link (a mod manager that deploys links) lists its own: the target's are what the game
// reads, so it is followed.
LooseStat StatOf(const WIN32_FIND_DATAW& data, const fs::path& path) {
    LooseStat out;
    if (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        std::error_code e;
        out.size = static_cast<std::uint64_t>(fs::file_size(path, e));
        if (e) out.size = 0;
        out.mtime = FollowedSeconds(path);
        return out;
    }
    out.size = (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    out.mtime = Seconds(data.ftLastWriteTime);
    return out;
}

// A junction pointing back up would never end: the engine's own paths are far shallower than this.
constexpr int kMaxDepth = 48;

template <class OnFile, class OnFolder>
bool ListOne(const fs::path& folder, OnFile&& onFile, OnFolder&& onFolder) {
    WIN32_FIND_DATAW data{};
    const fs::path pattern = folder / L"*";
    const HANDLE find = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE) return false;
    do {
        const std::wstring_view name(data.cFileName);
        if (name == L"." || name == L"..") continue;
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) onFolder(name);
        else onFile(name, data);
    } while (FindNextFileW(find, &data));
    FindClose(find);
    return true;
}

void ListTree(const fs::path& folder, const std::string& prefix, int depth, AssetView& view) {
    std::vector<std::pair<fs::path, std::string>> below;
    const bool listed = ListOne(
        folder,
        [&](std::wstring_view name, const WIN32_FIND_DATAW& data) {
            LooseFile file;
            file.path = folder / std::wstring(name);
            const auto stat = StatOf(data, file.path);
            file.size = stat.size;
            file.mtime = stat.mtime;
            view.loose[bake::NormalizeArchivePath(prefix + Utf8(name))] = std::move(file);
        },
        [&](std::wstring_view name) {
            if (depth < kMaxDepth) below.emplace_back(folder / std::wstring(name), prefix + Utf8(name) + "/");
        });
    if (!listed) return;
    ++view.folders;
    for (const auto& [path, key] : below) ListTree(path, key, depth + 1, view);
}

}  // namespace

AssetView AssetView::List(const fs::path& dataRoot, const std::vector<FileStamp>& archives) noexcept {
    AssetView view;
    const auto t0 = std::chrono::steady_clock::now();
    try {
        // The folders the baker's loose index covers (ArchiveSet::SetLooseRoot): what a bake or a NIF lookup can read loose.
        if (!dataRoot.empty()) {
            for (const char* sub : {"meshes", "materials"}) ListTree(dataRoot / sub, std::string(sub) + "/", 0, view);
        }
        std::vector<const std::pair<const std::string, LooseFile>*> rows;
        rows.reserve(view.loose.size());
        for (const auto& row : view.loose) rows.push_back(&row);
        std::sort(rows.begin(), rows.end(), [](const auto* a, const auto* b) { return a->first < b->first; });
        Sha256Builder hash;
        // The rule is part of the stamp: a later build that reads bInvalidateOlderFiles must not take this one's sessions as its own.
        hash.Add(std::string_view("fobj-assets 1\nloose wins\n"));
        for (const auto* row : rows) hash.Add(std::format("{}\t{}\t{}\n", row->first, row->second.size, row->second.mtime));
        // Archives by file name: the game and the offline tool may spell the Data folder differently (case, a mod manager's view).
        hash.Add(std::string_view("archives by name\n"));
        for (const auto& a : archives) hash.Add(std::format("{}\t{}\t{}\n", Lower(Utf8(bake::PathFromUtf8(a.path).filename())), a.size, a.mtime));
        const auto digest = hash.Finish();
        view.stamp = Hex(std::span(digest.data(), digest.size()));
    } catch (...) {
        // Out of memory with a huge tree: no stamp, so no session can match it, and nothing is compared (fail closed).
        view = AssetView{};
    }
    view.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    return view;
}

const LooseFile* AssetView::Find(std::string_view archivePath) const {
    const auto it = loose.find(bake::NormalizeArchivePath(archivePath));
    return it == loose.end() ? nullptr : &it->second;
}

std::optional<LooseStat> AssetView::Stat(std::string_view archivePath) const {
    const auto* file = Find(archivePath);
    if (!file) return std::nullopt;
    return LooseStat{file->size, file->mtime};
}

std::unordered_map<std::string, fs::path> AssetView::LooseIndex() const {
    std::unordered_map<std::string, fs::path> out;
    out.reserve(loose.size());
    for (const auto& [name, file] : loose) out.emplace(name, file.path);
    return out;
}

const LooseProbe::Folder& LooseProbe::Probe(const std::string& folder) {
    if (const auto it = folders_.find(folder); it != folders_.end()) return it->second;
    Folder made;
    if (!folder.empty()) {
        const auto slash = folder.rfind('/');
        const std::string parent = slash == std::string::npos ? std::string() : folder.substr(0, slash);
        const std::string leaf = slash == std::string::npos ? folder : folder.substr(slash + 1);
        const Folder& above = Probe(parent);  // depth is the path's, a handful; map nodes stay where they are
        if (!above.exists || !above.folders.contains(leaf)) return folders_.emplace(folder, std::move(made)).first->second;
    }
    if (!root_.empty()) {
        const fs::path path = root_ / bake::PathFromUtf8(folder);
        ++listings_;
        made.exists = ListOne(
            path, [&](std::wstring_view file, const WIN32_FIND_DATAW& data) { made.files[bake::NormalizeArchivePath(Utf8(file))] = StatOf(data, path / std::wstring(file)); },
            [&](std::wstring_view sub) { made.folders.insert(bake::NormalizeArchivePath(Utf8(sub))); });
    }
    return folders_.emplace(folder, std::move(made)).first->second;
}

std::optional<LooseStat> LooseProbe::Stat(std::string_view archivePath) {
    const std::string name = bake::NormalizeArchivePath(archivePath);
    const auto slash = name.rfind('/');
    const Folder& folder = Probe(slash == std::string::npos ? std::string() : name.substr(0, slash));
    if (!folder.exists) return std::nullopt;
    const auto found = folder.files.find(slash == std::string::npos ? name : name.substr(slash + 1));
    if (found == folder.files.end()) return std::nullopt;
    return found->second;
}

struct ArchiveAssets::Impl {
    struct Holder {
        std::uint32_t archive{0};
        bake::Ba2Archive::Entry entry;
    };
    std::vector<std::unique_ptr<bake::Ba2Archive>> archives;
    std::vector<std::uint32_t> owner;  // per archive: the world file whose archive it is
    std::unordered_map<std::string, std::vector<Holder>> index;  // meshes only, holders in archive order
};

ArchiveAssets::ArchiveAssets(const AssetView& view) : impl_(std::make_unique<Impl>()), view_(view) {}
ArchiveAssets::~ArchiveAssets() = default;

bool ArchiveAssets::Open(const scan::World& world, std::string* error) {
    std::vector<scan::PluginEntry> files;
    files.reserve(world.files.size());
    for (const auto& f : world.files) files.push_back({f.name, f.path});
    const auto lists = scan::ArchivesByPlugin(files);
    for (std::size_t file = 0; file < lists.size(); ++file) {
        for (const auto& path : lists[file]) {
            // As the bake opens them (PipelineRun::OpenArchives): voice and sound archives hold no mesh.
            const std::string lower = Lower(path);
            if (lower.find(" - voices") != std::string::npos || lower.find(" - sounds") != std::string::npos) continue;
            auto archive = std::make_unique<bake::Ba2Archive>();
            std::string why;
            if (!archive->Open(path, &why)) {
                if (why.starts_with("not a GNRL")) continue;  // a texture archive without "textures" in its name
                if (error) *error = why;
                return false;
            }
            const auto at = static_cast<std::uint32_t>(impl_->archives.size());
            for (const auto& [name, entry] : archive->Entries()) {
                if (!name.starts_with("meshes/")) continue;
                impl_->index[name].push_back({at, entry});
            }
            impl_->owner.push_back(static_cast<std::uint32_t>(file));
            impl_->archives.push_back(std::move(archive));
        }
    }
    archives = static_cast<std::uint32_t>(impl_->archives.size());
    meshesIndexed = static_cast<std::uint32_t>(impl_->index.size());
    return true;
}

scan::AssetState ArchiveAssets::Compare(const std::string& model, scan::u32, const std::vector<scan::u8>& set) {
    const Impl::Holder* baseline = nullptr;
    const Impl::Holder* last = nullptr;
    if (const auto it = impl_->index.find(model); it != impl_->index.end()) {
        for (const auto& h : it->second) {
            last = &h;
            const auto file = impl_->owner[h.archive];
            if (file < set.size() && set[file]) baseline = &h;
        }
    }
    if (!baseline) return scan::AssetState::Unknown;
    const LooseFile* loose = view_.Find(model);
    if (!loose && last == baseline) return scan::AssetState::Same;
    const std::uint64_t nowSize = loose ? loose->size : last->entry.unpacked;
    if (nowSize != baseline->entry.unpacked) return scan::AssetState::Replaced;
    // The same size: only the bytes can tell (a repack, an identical copy shipped again, or a real edit of equal length).
    auto& baseArchive = *impl_->archives[baseline->archive];
    auto& nowArchive = *impl_->archives[last->archive];
    const std::string nowOrigin = loose ? Utf8(loose->path) : nowArchive.Path();
    const std::int64_t nowTime = loose ? loose->mtime : nowArchive.MTime();
    const std::string key = std::format("{}|{}|{}|{}|{}|{}|{}", model, nowOrigin, nowSize, nowTime, baseArchive.Path(), baseline->entry.unpacked, baseArchive.MTime());
    if (const auto it = verdicts_.find(key); it != verdicts_.end()) {
        ++verdictsKnown;
        return it->second ? scan::AssetState::Same : scan::AssetState::Replaced;
    }
    std::vector<std::uint8_t> then, now;
    std::string why;
    bool read = baseArchive.Read(baseline->entry, then, &why);
    if (read && loose) {
        const auto bytes = ReadWholeFile(loose->path, 256u << 20);
        read = bytes.has_value();
        if (read) now.assign(bytes->begin(), bytes->end());
    } else if (read) {
        read = nowArchive.Read(last->entry, now, &why);
    }
    if (!read) {
        ++readFailures;
        return scan::AssetState::Unknown;  // fail closed: a file that cannot be read never plans a cell
    }
    ++pairsRead;
    bytesRead += then.size() + now.size();
    const bool same = then == now;
    verdicts_[key] = same;
    dirty_ = true;
    return same ? scan::AssetState::Same : scan::AssetState::Replaced;
}

void ArchiveAssets::LoadVerdicts(const fs::path& file) {
    const auto text = ReadWholeFile(file, 16u << 20);
    if (!text) return;
    std::size_t at = 0;
    while (at < text->size()) {
        auto end = text->find('\n', at);
        if (end == std::string::npos) end = text->size();
        const std::string_view line(text->data() + at, end - at);
        at = end + 1;
        if (line.size() < 3 || line[1] != '\t' || (line[0] != 'S' && line[0] != 'R')) continue;
        verdicts_[std::string(line.substr(2))] = line[0] == 'S';
    }
}

void ArchiveAssets::SaveVerdicts(const fs::path& file) const {
    if (!dirty_) return;
    std::string out;
    for (const auto& [key, same] : verdicts_) {
        out += same ? "S\t" : "R\t";
        out += key;
        out += '\n';
    }
    (void)AtomicWriteFile(file, std::string_view(out));
}

}  // namespace fobj::pipeline
