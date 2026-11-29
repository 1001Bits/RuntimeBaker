// Faster Objects FO4 scanner: NIF shape bounds from the game's archives and loose files, through the baker's readers, so
// the key model sees the same source files as the bake.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "KeyModel.h"

#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace fobj::scan {

class ArchiveModelSource : public ModelSource {
public:
    ArchiveModelSource();
    ~ArchiveModelSource() override;
    // Archives in load order (later wins); voice and sound archives are not indexed, they hold no meshes. An optional loose
    // Data root wins over them. False with a reason when an archive cannot be read.
    bool Open(const std::vector<std::string>& archives, const std::filesystem::path& looseRoot, std::string* error) noexcept;
    const ModelInfo& Get(const std::string& model) override;
    std::size_t ModelCount() const noexcept { return cache_.size(); }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::unordered_map<std::string, ModelInfo> cache_;
};

// The archives the game's resource loader would see for this load order, as the bake plans list them: per plugin in load
// order, "<stem> - *.ba2" (and "<stem>.ba2") next to the plugin, sorted by name, without texture archives.
std::vector<std::string> ArchivesForLoadOrder(const std::vector<PluginEntry>& plugins);
// The same archives, one list per plugin (index = the plugin's place in `plugins`): which plugin's archives a precombine's builder
// could see (AssetDrift's baseline). ArchivesForLoadOrder is these lists one after the other.
std::vector<std::vector<std::string>> ArchivesByPlugin(const std::vector<PluginEntry>& plugins);

}  // namespace fobj::scan
