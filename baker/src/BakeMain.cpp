// Faster Objects baker CLI: fobj_bake --plan <plan.json> --out <dir> [options]
//                           fobj_bake --check <file.nif | dir> ...
// Bakes one _OC.nif per planned key (cell_key_oc.nif under the output folder, or <out>/<dir>/ for plugin cells), writes
// a sidecar manifest per file (<out>/manifest/<name>.json: refs with keep3d and their chunk/object/instance indices,
// identities of the source meshes and materials). Each key's bytes are checked against the chunk model before anything is
// written: a key that fails the check, has a source that exists and cannot be read, or holds data a bake must not combine
// leaves no file, is listed as a failure, and the exit code is 1. Sources resolve like the game: loose files under the Data
// root (plan "data_root" or --data-root) win over the plan's archives, which are searched in load order. --check runs the
// structural reader check on existing _OC.nif files (vanilla shared or our non-shared format).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "Baker.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace fobj::bake;

namespace {

bool ReadFile(const fs::path& p, std::vector<std::uint8_t>& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) {
        return false;
    }
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

bool WriteFile(const fs::path& p, const std::vector<std::uint8_t>& bytes) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) {
        return false;
    }
    f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(f);
}

std::string JsonEscape(std::string_view s) {
    std::string out;
    for (const char c : s) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(c);
        } else if (static_cast<unsigned char>(c) < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
            out += buf;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

void WriteSummary(const fs::path& p, const BakeStats& stats, const std::vector<std::string>& failures, double seconds) {
    std::ostringstream o;
    o << "{\n \"seconds\": " << seconds << ",\n \"counters\": {";
    bool first = true;
    for (const auto& [k, v] : stats.counters) {
        o << (first ? "\n" : ",\n") << "  \"" << JsonEscape(k) << "\": " << v;
        first = false;
    }
    o << "\n },\n \"failures\": [";
    for (std::size_t i = 0; i < failures.size(); ++i) {
        o << (i ? ",\n" : "\n") << "  \"" << JsonEscape(failures[i]) << "\"";
    }
    o << "\n ]\n}\n";
    const std::string s = o.str();
    WriteFile(p, std::vector<std::uint8_t>(s.begin(), s.end()));
}

int Usage() {
    std::cerr << "usage: fobj_bake --plan <plan.json> --out <dir> [--shape-xf skiproot|full|none]\n"
                 "                 [--data-root <Data> | --no-loose] [--copy-shaders] [--source-key] [--first-fit]\n"
                 "                 [--fade-root] [--no-collision] [--keep-motion] [--keep-odd] [--keep-hidden] [--scaled-cache <dir>]"
                 " [--object-map] [--no-verify]\n"
                 "                 [--ck-order | --ck <refs,leaf,fit,compat,objects,culled,marker>]\n"
                 "                 [--ck-mat-ignore <palette,hair,smooth,spec,specmult|none|exact>] (exact: the engine's own material hash)\n"
                 "                 [--vanilla-order] (chunks, objects and instances in the order of the precombined file the archives\n"
                 "                  and loose root already hold for the same cell and key)\n"
                 "                 [--no-shared-material] (with --vanilla-order: keep our own shader values where the file's chunk\n"
                 "                  makes the same material hash)\n"
                 "       fobj_bake --check <file.nif | dir> [...]\n"
                 "       fobj_bake --check-archive <file.ba2> [...]   (every meshes/precombined/*_oc.nif in them)\n";
    return 2;
}

// The strict check over the precombined files inside archives, read in place: the vanilla reference for the check's rules.
int RunCheckArchives(const std::vector<std::string>& archives) {
    BakeStats stats;
    std::size_t files = 0, bad = 0;
    std::map<std::string, std::size_t> reasons;
    for (const auto& path : archives) {
        Ba2Archive archive;
        std::string error;
        if (!archive.Open(path, &error)) {
            std::cout << "skip " << path << ": " << error << "\n";
            continue;
        }
        std::vector<std::uint8_t> bytes;
        for (const auto& [name, entry] : archive.Entries()) {
            if (!name.starts_with("meshes/precombined/") || !name.ends_with("_oc.nif")) {
                continue;
            }
            ++files;
            std::string err;
            if (!archive.Read(entry, bytes, &error)) {
                err = "cannot read: " + error;
            } else {
                err = CheckOcNif(bytes, stats);
            }
            if (!err.empty()) {
                ++bad;
                if (bad <= 40) {
                    std::cout << "FAIL " << name << ": " << err << "\n";
                }
                // Reasons without the block number and the values.
                const auto digit = err.find_first_of("0123456789");
                ++reasons[err.substr(0, digit == std::string::npos ? err.size() : digit)];
            }
        }
    }
    for (const auto& [why, count] : reasons) {
        std::cout << "  " << count << " x " << why << "\n";
    }
    std::cout << "checked " << files << " files, " << bad << " failed";
    for (const auto& [k, v] : stats.counters) {
        std::cout << ", " << k << " " << v;
    }
    std::cout << "\n";
    return bad ? 1 : 0;
}

int RunCheck(const std::vector<std::string>& targets) {
    BakeStats stats;
    std::size_t files = 0, bad = 0;
    auto one = [&](const fs::path& p) {
        std::vector<std::uint8_t> bytes;
        ++files;
        if (!ReadFile(p, bytes)) {
            ++bad;
            std::cout << "FAIL " << p.string() << ": cannot read\n";
            return;
        }
        const std::string err = CheckOcNif(bytes, stats);
        if (!err.empty()) {
            ++bad;
            std::cout << "FAIL " << p.string() << ": " << err << "\n";
        }
    };
    for (const auto& t : targets) {
        if (fs::is_directory(t)) {
            for (const auto& e : fs::recursive_directory_iterator(t)) {
                if (e.is_regular_file() && e.path().extension() == ".nif") {
                    one(e.path());
                }
            }
        } else {
            one(t);
        }
    }
    std::cout << "checked " << files << " files, " << bad << " failed";
    for (const auto& [k, v] : stats.counters) {
        std::cout << ", " << k << " " << v;
    }
    std::cout << "\n";
    return bad ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::string planPath, outDir;
    std::vector<std::string> checks, checkArchives;
    BakeOptions opt;
    bool objectMap = false;
    bool noLoose = false;
    bool vanillaOrder = false;
    std::string dataRootArg, scaledCacheArg;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--plan" && i + 1 < argc) {
            planPath = argv[++i];
        } else if (a == "--out" && i + 1 < argc) {
            outDir = argv[++i];
        } else if (a == "--shape-xf" && i + 1 < argc) {
            const std::string m = argv[++i];
            if (m == "full") {
                opt.shapeTransform = ShapeTransform::Full;
            } else if (m == "skiproot") {
                opt.shapeTransform = ShapeTransform::SkipRoot;
            } else if (m == "none") {
                opt.shapeTransform = ShapeTransform::None;
            } else {
                return Usage();
            }
        } else if (a == "--copy-shaders") {
            opt.materialShaders = false;
        } else if (a == "--source-key") {
            opt.keyMode = KeyMode::Source;
        } else if (a == "--no-collision") {
            opt.collision = false;
        } else if (a == "--keep-motion") {
            opt.stripMotion = false;
        } else if (a == "--keep-odd") {
            opt.excludeOdd = false;
        } else if (a == "--keep-hidden") {
            // For comparisons only: app-culled shapes are left out by default, as the engine and the CK do ("--ck culled" then
            // still leaves out the shapes whose own flag is set).
            opt.excludeHidden = false;
        } else if (a == "--fade-root") {
            opt.fadeNodeRoot = true;
        } else if (a == "--first-fit") {
            opt.firstFit = true;
        } else if (a == "--ck-order") {
            // The Creation Kit's chunk order and split (CK 1.11 BSMeshCombiner rules, report ck-re 3.5 / 3.11 a-f).
            opt.ckRefOrder = opt.ckLeafDefer = opt.ckFit = opt.ckCompat = opt.ckObjects = true;
            // Measured on 115 vanilla cells: the CK combines materials that differ only in these (--ck-mat-ignore overrides).
            opt.ckMatIgnore = kCkIgnorePalette | kCkIgnoreHair | kCkIgnoreSmooth | kCkIgnoreSpecular;
        } else if (a == "--ck-scol" && i + 1 < argc) {
            opt.ckScolOrder = std::stoi(argv[++i]);  // 0 plan, 1 reversed, 2 groups reversed, 3 reversed inside groups
        } else if (a == "--ck-mat-ignore" && i + 1 < argc) {
            // Material fields the compatibility test leaves out: palette, hair, smooth, spec, specmult, none.
            opt.ckMatIgnore = 0;
            std::stringstream list(argv[++i]);
            for (std::string part; std::getline(list, part, ',');) {
                if (part == "palette") {
                    opt.ckMatIgnore |= kCkIgnorePalette;
                } else if (part == "hair") {
                    opt.ckMatIgnore |= kCkIgnoreHair;
                } else if (part == "smooth") {
                    opt.ckMatIgnore |= kCkIgnoreSmooth;
                } else if (part == "spec") {
                    opt.ckMatIgnore |= kCkIgnoreSpecular;
                } else if (part == "specmult") {
                    opt.ckMatIgnore |= kCkIgnoreSpecMult;
                } else if (part == "exact") {
                    opt.ckMatIgnore = kCkMatExact;  // the engine's own material hash; the other words have no meaning with it
                } else if (part != "none") {
                    return Usage();
                }
            }
        } else if (a == "--ck" && i + 1 < argc) {
            // One or more parts alone, to measure each: refs, leaf, fit, compat, objects, culled, marker.
            std::stringstream list(argv[++i]);
            for (std::string part; std::getline(list, part, ',');) {
                if (part == "refs") {
                    opt.ckRefOrder = true;
                } else if (part == "leaf") {
                    opt.ckLeafDefer = true;
                } else if (part == "fit") {
                    opt.ckFit = true;
                } else if (part == "compat") {
                    opt.ckCompat = true;
                } else if (part == "objects") {
                    opt.ckObjects = true;
                } else if (part == "culled") {
                    opt.ckCulled = true;
                } else if (part == "marker") {
                    opt.ckMarkerName = true;
                } else {
                    return Usage();
                }
            }
        } else if (a == "--data-root" && i + 1 < argc) {
            dataRootArg = argv[++i];
        } else if (a == "--scaled-cache" && i + 1 < argc) {
            scaledCacheArg = argv[++i];
        } else if (a == "--no-loose") {
            noLoose = true;
        } else if (a == "--vanilla-order") {
            vanillaOrder = true;
        } else if (a == "--no-shared-material") {
            opt.sharedMaterialValues = false;
        } else if (a == "--object-map") {
            objectMap = true;
        } else if (a == "--no-verify") {
            opt.verify = false;
        } else if (a == "--check") {
            while (i + 1 < argc && std::string_view(argv[i + 1]).substr(0, 2) != "--") {
                checks.emplace_back(argv[++i]);
            }
        } else if (a == "--check-archive") {
            while (i + 1 < argc && std::string_view(argv[i + 1]).substr(0, 2) != "--") {
                checkArchives.emplace_back(argv[++i]);
            }
        } else {
            return Usage();
        }
    }
    if (!checks.empty()) {
        return RunCheck(checks);
    }
    if (!checkArchives.empty()) {
        return RunCheckArchives(checkArchives);
    }
    if (planPath.empty() || outDir.empty()) {
        return Usage();
    }
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<std::uint8_t> planBytes;
    if (!ReadFile(planPath, planBytes)) {
        std::cerr << "cannot read plan " << planPath << "\n";
        return 1;
    }
    Plan plan;
    try {
        plan = LoadPlan(Json::Parse(std::string_view(reinterpret_cast<const char*>(planBytes.data()), planBytes.size())));
    } catch (const std::exception& e) {
        std::cerr << "bad plan: " << e.what() << "\n";
        return 1;
    }
    planBytes.clear();
    planBytes.shrink_to_fit();

    ArchiveSet archives;
    for (const auto& a : plan.archives) {
        std::string err;
        if (!archives.Add(a, &err)) {
            std::cerr << "archive: " << err << "\n";
            return 1;
        }
    }
    const std::string dataRoot = noLoose ? std::string() : (dataRootArg.empty() ? plan.dataRoot : dataRootArg);
    opt.scaledCache = scaledCacheArg.empty() ? plan.scaledCache : scaledCacheArg;
    if (!opt.scaledCache.empty()) {
        std::cout << "scaled collision cache " << opt.scaledCache << "\n";
    }
    if (!dataRoot.empty()) {
        archives.SetLooseRoot(dataRoot);
        std::cout << "loose root " << dataRoot << ": " << archives.LooseCount() << " loose meshes/materials\n";
    }
    std::cout << "plan: " << plan.cells.size() << " cells, " << plan.archives.size() << " archives, " << archives.Size()
              << " archive entries\n";

    BakeStats stats;
    std::vector<std::string> failures;
    SourceCache sources(archives);
    MaterialCache materials(archives);
    // Every source a key consulted, as the runtime records them: one that exists and cannot be read or parsed fails the key.
    SourceRecorder recorder;
    sources.SetRecorder(&recorder);
    materials.SetRecorder(&recorder);
    // The key would be missing what the game shows: no file, and the run fails.
    const auto sourceUnreadable = [&](const char* file) {
        if (recorder.unreadable.empty()) {
            return false;
        }
        const auto& [source, why] = *recorder.unreadable.begin();
        stats.Add("keys_source_unreadable");
        failures.push_back(std::string(file) + ": " + source + " cannot be read: " + why);
        return true;
    };
    // Optional debug map: file, chunk, object, source model, source shape block (for offline analysis).
    std::ofstream map;
    if (objectMap) {
        fs::create_directories(outDir);
        map.open(fs::path(outDir) / "fobj_bake_objects.tsv", std::ios::trunc);
    }
    std::size_t done = 0;
    for (const PlanCell& cell : plan.cells) {
        const fs::path dir = cell.dir.empty() ? fs::path(outDir) : fs::path(outDir) / cell.dir;
        fs::create_directories(dir);
        for (const PlanKey& key : cell.keys) {
            stats.Add("keys");
            char name[64];
            std::snprintf(name, sizeof name, "%08x_%08x_oc.nif", cell.cell & 0x00FFFFFF, key.key);
            recorder = {};
            try {
                auto chunks = GroupKey(key, sources, materials, opt, stats);
                auto collision = CollectCollision(key, sources, opt, stats);
                if (vanillaOrder) {
                    // Owner's rule (10 Nov 2026): the vanilla order where a vanilla file exists, unless a measured better order exists.
                    const std::string vname =
                        "meshes/precombined/" + (cell.dir.empty() ? std::string() : NormalizeArchivePath(cell.dir) + "/") + name;
                    std::vector<std::uint8_t> vbytes;
                    std::string verr;
                    if (archives.Contains(vname) && archives.Read(vname, vbytes, &verr)) {
                        const auto order = ReadChunkOrder(vbytes);
                        stats.Add(order.empty() ? "vanilla_order_unreadable" : "vanilla_order_read");
                        ApplyChunkOrder(chunks, order, stats);
                        ApplyCollisionOrder(collision, ReadCollisionOrder(vbytes), stats);
                    } else {
                        stats.Add("vanilla_order_no_file");
                    }
                }
                if (sourceUnreadable(name)) {
                    continue;
                }
                if (chunks.empty()) {
                    stats.Add("keys_without_chunks");
                    continue;
                }
                const auto bytes = WriteOcNif(cell.cell, key.key, chunks, collision, materials, opt, stats);
                if (sourceUnreadable(name)) {  // the root materials are read while writing
                    continue;
                }
                // Checked before it is written: a file that fails its own check is never left in the output folder.
                if (opt.verify) {
                    const std::string err = VerifyOcNif(bytes, chunks, collision);
                    if (!err.empty()) {
                        stats.Add("files_verify_failed");
                        failures.push_back(std::string(name) + ": " + err);
                        continue;
                    }
                    stats.Add("files_verified");
                }
                if (!WriteFile(dir / name, bytes)) {
                    failures.push_back(std::string(name) + ": cannot write");
                    continue;
                }
                stats.Add("files_written");
                {
                    const fs::path mdir = fs::path(outDir) / "manifest" / cell.dir;
                    fs::create_directories(mdir);
                    const std::string m = ManifestJson(cell, key, name, chunks, collision, sources, materials);
                    std::string stem = name;
                    stem.resize(stem.size() - 4);
                    if (!WriteFile(mdir / (stem + ".json"), std::vector<std::uint8_t>(m.begin(), m.end()))) {
                        failures.push_back(std::string(name) + ": cannot write manifest");
                    }
                }
                if (map.is_open()) {
                    for (std::size_t c = 0; c < chunks.size(); ++c) {
                        for (std::size_t o = 0; o < chunks[c].objects.size(); ++o) {
                            // Chunk spec columns (analysis of split differences): kind, material, colours, vertex
                            // alpha, hidden, flags 1/2, alpha state, identity hash, material key hash, CK leaf flag,
                            // leaf amp/freq, chunk verts; then the object's source vdesc, leaf node and instances.
                            const Chunk& ch = chunks[c];
                            const ChunkObject& ob = ch.objects[o];
                            char hexbuf[160];
                            std::snprintf(hexbuf, sizeof hexbuf, "%08X\t%08X\t%llX\t%016zX\t%016zX",
                                          ch.spec.flags1, ch.spec.flags2, static_cast<unsigned long long>(ch.spec.alphaState),
                                          std::hash<std::string>{}(ch.spec.identity), std::hash<std::string>{}(ch.spec.materialKey));
                            char vbuf[24];
                            std::snprintf(vbuf, sizeof vbuf, "%016llX", static_cast<unsigned long long>(ob.shape->shape.vdesc));
                            map << name << '\t' << c << '\t' << o << '\t' << ob.model << '\t' << ob.shape->block << '\t'
                                << (ch.spec.kind ? ch.spec.kind : '-') << '\t' << ch.spec.material << '\t' << ch.spec.colors
                                << '\t' << ch.spec.vertexAlpha << '\t' << ch.spec.hidden << '\t' << hexbuf << '\t'
                                << ch.ckLeaf << '\t' << ch.leaf[0] << '\t' << ch.leaf[1] << '\t' << ch.nverts << '\t' << vbuf
                                << '\t' << ob.shape->leafNode << '\t' << ob.instances.size() << '\t' << ob.material << '\n';
                        }
                    }
                }
                stats.Add("bytes_written", bytes.size());
                stats.Add("chunks", chunks.size());
            } catch (const BakeRefusal& e) {
                // Source data a bake must not combine: no file for this key, and the run fails.
                stats.Add("keys_refused");
                failures.push_back(std::string(name) + ": refused: " + e.what());
            } catch (const std::exception& e) {
                stats.Add("keys_failed");
                failures.push_back(std::string(name) + ": " + e.what());
            }
            if (sources.Bytes() > (std::size_t{1536} << 20)) {
                sources.Clear();
            }
        }
        ++done;
        if (done % 10 == 0 || done == plan.cells.size()) {
            std::cout << done << "/" << plan.cells.size() << " cells, " << stats.counters["files_written"]
                      << " files\n";
        }
    }
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    WriteSummary(fs::path(outDir) / "fobj_bake_summary.json", stats, failures, seconds);
    for (const auto& [k, v] : stats.counters) {
        std::cout << "  " << k << " " << v << "\n";
    }
    for (std::size_t i = 0; i < failures.size() && i < 20; ++i) {
        std::cout << "FAIL " << failures[i] << "\n";
    }
    std::cout << "done in " << seconds << " s, " << failures.size() << " failures\n";
    return failures.empty() ? 0 : 1;
}
