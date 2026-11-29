// Faster Objects FO4 scanner: NIF shape bounds.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "NifBounds.h"

#include "Ba2.h"
#include "Nif.h"
#include "core/Paths.h"

#include <algorithm>
#include <map>
#include <string_view>
#include <system_error>
#include <unordered_set>

namespace fobj::scan {
namespace fs = std::filesystem;
namespace {

Xf FromAv(const bake::AVObject& av) noexcept {
    Xf xf;
    xf.r = av.xf.r;
    xf.t = {av.xf.t.x, av.xf.t.y, av.xf.t.z};
    xf.s = av.xf.s;
    return xf;
}

bool NamesMarker(std::string_view name) {
    return Lower(name).find("editormarker") != std::string::npos;
}

// The scene walk of the parity tools: every shape reachable from the roots with the product of its node transforms.
void WalkShapes(const bake::NifFile& f, ModelInfo& info) {
    std::unordered_set<std::int32_t> seen;
    const auto visit = [&](auto&& self, std::int32_t i, const Xf& parent, bool markedAbove, int depth) -> void {
        if (!f.Valid(i) || !seen.insert(i).second) return;
        // One call per node level: the baker's limit, so a model its walk refuses is not read here either (and no stack overflow).
        if (depth > bake::kMaxNodeDepth) throw bake::NifError("node tree too deep");
        const std::string& type = f.BlockType(i);
        if (bake::IsNodeType(type)) {
            const bake::NodeInfo n = bake::ReadNode(f, i);
            const Xf xf = Compose(parent, FromAv(n.av));
            const bool marked = markedAbove || NamesMarker(f.String(n.av.net.name));
            for (const std::int32_t k : n.children) self(self, k, xf, marked, depth + 1);
        } else if (bake::IsShapeType(type)) {
            bake::ByteReader r = f.BlockReader(i);
            const bake::AVObject av = bake::ReadAVObject(r);
            ShapeBound s;
            s.centre[0] = r.Get<float>();
            s.centre[1] = r.Get<float>();
            s.centre[2] = r.Get<float>();
            s.radius = r.Get<float>();
            s.xf = Compose(parent, FromAv(av));
            s.marker = markedAbove || NamesMarker(f.String(av.net.name));
            if (!s.marker) info.drawable = true;
            info.shapes.push_back(s);
        }
    };
    for (const std::int32_t root : f.roots) visit(visit, root, Xf{}, false, 0);
}

}  // namespace

struct ArchiveModelSource::Impl {
    bake::ArchiveSet archives;
};

ArchiveModelSource::ArchiveModelSource() : impl_(std::make_unique<Impl>()) {}
ArchiveModelSource::~ArchiveModelSource() = default;

bool ArchiveModelSource::Open(const std::vector<std::string>& archives, const fs::path& looseRoot, std::string* error) noexcept {
    try {
        for (const auto& a : archives) {
            const std::string lower = Lower(a);
            if (lower.find(" - voices") != std::string::npos || lower.find(" - sounds") != std::string::npos) continue;
            std::string why;
            if (!impl_->archives.Add(a, &why)) {
                if (why.rfind("not a GNRL", 0) == 0) continue;  // a texture archive by another name: it holds no mesh
                if (error) *error = why;
                return false;
            }
        }
        if (!looseRoot.empty()) impl_->archives.SetLooseRoot(looseRoot);
        return true;
    } catch (const std::exception& e) {
        if (error) *error = e.what();
    } catch (...) {
        if (error) *error = "unknown error";
    }
    return false;
}

const ModelInfo& ArchiveModelSource::Get(const std::string& model) {
    const auto it = cache_.find(model);
    if (it != cache_.end()) return it->second;
    ModelInfo info;
    try {
        const std::string name = "meshes/" + model;
        std::vector<std::uint8_t> bytes;
        std::string why;
        if (!impl_->archives.Contains(name)) {
            info.status = "missing";
        } else if (!impl_->archives.Read(name, bytes, &why)) {
            info.status = "error: " + why;
        } else {
            const bake::NifFile nif = bake::NifFile::Parse(std::move(bytes));
            WalkShapes(nif, info);
            info.ok = true;
            info.status = "ok";
        }
    } catch (const std::exception& e) {
        info = ModelInfo{};
        info.status = std::string("error: ") + e.what();
    } catch (...) {
        info = ModelInfo{};
        info.status = "error: unknown";
    }
    return cache_.emplace(model, std::move(info)).first->second;
}

std::vector<std::string> ArchivesForLoadOrder(const std::vector<PluginEntry>& plugins) {
    std::vector<std::string> out;
    for (auto& list : ArchivesByPlugin(plugins)) {
        for (auto& archive : list) out.push_back(std::move(archive));
    }
    return out;
}

std::vector<std::vector<std::string>> ArchivesByPlugin(const std::vector<PluginEntry>& plugins) {
    std::vector<std::vector<std::string>> lists;
    lists.reserve(plugins.size());
    std::map<std::wstring, std::vector<std::wstring>> folders;
    for (const auto& p : plugins) {
        auto& out = lists.emplace_back();
        const fs::path folder = p.path.parent_path();
        auto it = folders.find(folder.native());
        if (it == folders.end()) {
            std::vector<std::wstring> names;
            std::error_code e;
            for (fs::directory_iterator entry(folder, e), end; !e && entry != end; entry.increment(e)) {
                std::error_code e2;
                if (entry->is_regular_file(e2)) names.push_back(entry->path().filename().native());
            }
            std::sort(names.begin(), names.end());
            it = folders.emplace(folder.native(), std::move(names)).first;
        }
        const std::string stem = Lower(Utf8(p.path.stem()));
        for (const auto& name : it->second) {
            const std::string low = Lower(Utf8(std::wstring_view(name)));
            if (low.size() < 4 || low.substr(low.size() - 4) != ".ba2" || low.find("textures") != std::string::npos) continue;
            if (low.rfind(stem + " - ", 0) == 0 || low == stem + ".ba2") {
                std::wstring full = (folder / name).generic_wstring();
                out.push_back(Utf8(std::wstring_view(full)));
            }
        }
    }
    return lists;
}

}  // namespace fobj::scan
