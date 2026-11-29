// Faster Objects FO4 scanner: JSON reports.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "ReportJson.h"

#include "PlanWriter.h"

#include <format>
#include <string>

namespace fobj::scan {
namespace {

std::string SigText(u32 sig) {
    std::string s(4, ' ');
    for (int i = 0; i < 4; ++i) s[static_cast<std::size_t>(i)] = static_cast<char>((sig >> (8 * i)) & 0xFF);
    return s;
}

class Writer {
public:
    Writer(const ScanResult& res, const ReportOptions& options) : res_(res), opt_(options), forms_(res.Forms()) {}

    std::string Id(u32 id) const { return std::format("{:08X}", opt_.positionalIds ? forms_.Positional(id) : id); }
    const std::string& FileName(std::size_t f) const {
        static const std::string unknown = "?";
        return f < res_.plugins.size() ? res_.plugins[f].name : unknown;
    }
    std::string Q(std::string_view s) const { return JsonText(s); }
    std::string Names(const std::vector<u16>& files) const {
        std::string j = "[";
        for (std::size_t i = 0; i < files.size(); ++i) j += (i ? "," : "") + Q(FileName(files[i]));
        return j + "]";
    }
    std::string Counts(const std::vector<FileCount>& list) const {
        std::string j = "{";
        for (std::size_t i = 0; i < list.size(); ++i) j += (i ? "," : "") + Q(FileName(list[i].file)) + ":" + std::to_string(list[i].count);
        return j + "}";
    }

    void Cell(const CellReport& r, std::string& j) const {
        j += "{\"cell\":" + Q(Id(r.cell));
        j += ",\"edid\":" + Q(r.edid);
        j += ",\"region\":" + Q(r.region);
        j += std::string(",\"src\":") + (r.vanillaOrigin ? "\"vanilla\"" : "\"mod\"");
        j += ",\"grid\":";
        j += r.hasGrid ? std::format("[{},{}]", r.gridX, r.gridY) : std::string("null");
        j += ",\"origin\":" + Q(FileName(r.origin));
        j += ",\"winner\":" + Q(FileName(r.winner));
        j += ",\"overridden_by\":" + Names(r.overriddenBy);
        j += ",\"location\":" + Q(r.location);
        j += ",\"partial_overrides\":" + Names(r.partialOverrides);
        j += ",\"undone_wipes\":[";
        for (std::size_t i = 0; i < r.undoneWipes.size(); ++i) {
            const UndoneWipe& u = r.undoneWipes[i];
            if (i) j += ',';
            j += "[" + Q(Name(u.rule)) + "," + Q(FileName(u.file)) + "," + Q(Name(u.stage)) + "," + Q("rearmed by " + FileName(u.byFile)) + "]";
        }
        j += "]";
        j += std::format(",\"n_undone_wipes\":{},\"final_pcmb\":{},\"final_visi\":{},\"unguarded\":{},\"previs_off_by_copy\":{},\"visi\":{},\"pcmb\":{}", r.undoneCount,
                         r.finalPcmb, r.finalVisi, r.unguarded, r.previsOffByCopy, r.visi, r.pcmb);
        j += ",\"escaped\":";
        j += r.guardianBlocked ? std::format("{{\"guardian-blocked\":{}}}", r.guardianBlocked) : std::string("{}");
        if (r.unreliable) j += ",\"unreliable\":true";
        if (r.cls == CellClass::Wiped) {
            j += ",\"rules\":[";
            bool first = true;
            std::string counts = "{";
            for (const WipeRule rule : {WipeRule::Drop, WipeRule::EspCell, WipeRule::Land, WipeRule::Ref}) {
                if (r.rules & (1u << static_cast<int>(rule))) {
                    j += (first ? "" : ",") + Q(Name(rule));
                    counts += (first ? "" : ",") + Q(Name(rule)) + ":" + std::to_string(r.eventCounts[static_cast<std::size_t>(rule)]);
                    first = false;
                }
            }
            j += "],\"by\":" + Names(r.by) + ",\"n_events\":" + counts + "}";
            j += std::format(",\"refs_3d\":{},\"meshes_lost\":{},\"previs_lost\":{}", r.refs3d, r.meshesLost, r.previsLost);
            j += ",\"example_events\":[";
            for (std::size_t i = 0; i < r.events.size(); ++i) {
                const WipeEvent& e = r.events[i];
                if (i) j += ',';
                if (e.rule == WipeRule::Drop) {
                    j += "[\"DROP\"," + Q(FileName(e.file)) + ",\"no applicable XCRI\",0]";
                } else {
                    j += "[" + Q(Name(e.rule)) + "," + Q(FileName(e.file)) + "," + Q(e.ref ? Id(e.ref) : std::string()) + "," + std::to_string(e.date) + "," + Q(Name(e.stage)) + "]";
                }
            }
            j += "]";
        } else if (r.cls == CellClass::Intact || r.cls == CellClass::Augmented || r.cls == CellClass::Stale) {
            j += std::format(",\"combined_refs\":{},\"meshes\":{},\"xcri_from\":{},\"built_by\":{}", r.combinedRefs, r.meshes, Q(FileName(static_cast<std::size_t>(r.xcriFile))),
                             Q(FileName(static_cast<std::size_t>(r.builtBy))));
            j += ",\"stale_kinds\":{";
            for (std::size_t i = 0; i < r.staleKinds.size(); ++i) {
                j += (i ? "," : "") + Q(Name(r.staleKinds[i].first)) + ":" + std::to_string(r.staleKinds[i].second);
            }
            j += "}";
            j += std::format(",\"stale_refs\":{},\"orphan_xcri_refs\":{},\"stale_by\":{}", r.staleRefs, r.orphanRefs, Counts(r.staleBy));
            j += ",\"stale_examples\":[";
            for (std::size_t i = 0; i < r.staleExamples.size(); ++i) {
                const StaleExample& e = r.staleExamples[i];
                if (i) j += ',';
                j += "[" + Q(Id(e.ref)) + ",[";
                bool first = true;
                for (int k = 0; k < static_cast<int>(StaleKind::Count); ++k) {
                    if (e.kinds & (StaleMask{1} << k)) {
                        j += (first ? "" : ",") + Q(Name(static_cast<StaleKind>(k)));
                        first = false;
                    }
                }
                j += "]," + Q(FileName(e.who)) + "]";
            }
            j += "]";
            j += ",\"added\":{";
            for (std::size_t i = 0; i < r.added.size(); ++i) j += (i ? "," : "") + Q(SigText(r.added[i].sig)) + ":" + std::to_string(r.added[i].count);
            j += "}";
            j += std::format(",\"added_total\":{},\"added_by\":{}", r.addedTotal, Counts(r.addedBy));
            if (r.overwrite) {
                const OverwriteInfo& o = *r.overwrite;
                j += std::format(",\"overwrite\":{{\"rebuilt_by\":{},\"rebuilt_pcmb\":{},\"restored_by\":{},\"restored_build_of\":{},\"restored_pcmb\":{},", Q(FileName(o.rebuiltBy)),
                                 Q(DateText(o.rebuiltPcmb)), Q(FileName(o.restoredBy)), Q(FileName(o.restoredBuildOf)), Q(DateText(o.restoredPcmb)));
                j += std::format("\"rebuild_meshes\":{},\"rebuild_refs\":{},\"restored_meshes\":{},\"restored_refs\":{},\"mesh_keys_shared\":{},", o.rebuildMeshes, o.rebuildRefs,
                                 o.restoredMeshes, o.restoredRefs, o.meshKeysShared);
                j += std::format("\"rebuilder_ref_overrides_in_cell\":{},\"rebuilder_visible_ref_changes\":{}}}", o.rebuilderRefOverrides, o.rebuilderVisibleRefChanges);
            }
        } else if (r.cls == CellClass::Missing) {
            j += std::format(",\"eligible_static_refs\":{},\"eligible_by\":{}", r.eligibleRefs, Counts(r.eligibleBy));
        }
        j += ",\"cat\":" + Q(Name(r.cls));
        j += ",\"reason\":" + Q(ReasonText(r, res_.FileNames()));
        j += "}";
    }

private:
    const ScanResult& res_;
    const ReportOptions& opt_;
    FormMap forms_;
};

}  // namespace

std::string CellsJson(const ScanResult& res, const ReportOptions& options) {
    const Writer writer(res, options);
    std::string j = "[\n";
    bool first = true;
    for (const CellReport& r : res.cells) {
        if (r.cls == CellClass::Intact && !options.includeIntact) continue;
        if (!first) j += ",\n";
        first = false;
        writer.Cell(r, j);
    }
    j += "\n]\n";
    return j;
}

std::string SummaryJson(const ScanResult& res, double peakWorkingSetMb, double peakPrivateMb) {
    std::string j = "{\n \"ok\":";
    j += res.ok ? "true" : "false";
    j += ",\n \"error\":" + JsonText(res.error);
    j += ",\n \"key\":" + JsonText(res.key);
    j += ",\n \"totals\":{";
    for (std::size_t i = 0; i < res.totals.size(); ++i) {
        j += (i ? "," : "") + JsonText(Name(static_cast<CellClass>(i))) + ":" + std::to_string(res.totals[i]);
    }
    j += "},\n \"wiped_refs_3d_total\":" + std::to_string(res.refs3d);
    j += ",\n \"bad_records\":" + std::to_string(res.badRecords);
    const ScanStats& s = res.stats;
    j += std::format(",\n \"stats\":{{\"plugins_parsed\":{},\"plugins_from_cache\":{},\"result_from_cache\":{},\"ref_records\":{},\"cell_records\":{},\"base_records\":{},\"land_records\":{},\"world_mb\":{:.1f},"
                     "\"read_seconds\":{:.3f},\"index_seconds\":{:.3f},\"classify_seconds\":{:.3f},\"total_seconds\":{:.3f},\"peak_working_set_mb\":{:.1f},\"peak_private_mb\":{:.1f}}}",
                     s.pluginsParsed, s.pluginsFromCache, s.resultFromCache, s.refRecords, s.cellRecords, s.baseRecords, s.landRecords, static_cast<double>(s.worldBytes) / 1048576.0,
                     s.readSeconds, s.indexSeconds, s.classifySeconds, s.totalSeconds, peakWorkingSetMb, peakPrivateMb);
    j += ",\n \"warnings\":[";
    for (std::size_t i = 0; i < res.warnings.size(); ++i) j += (i ? "," : "") + JsonText(res.warnings[i]);
    j += "],\n \"plugins\":[";
    const FormMap forms = res.Forms();
    for (std::size_t i = 0; i < res.plugins.size(); ++i) {
        const ScanPlugin& p = res.plugins[i];
        const FormSlot& slot = forms.Slot(i);
        j += (i ? ",\n  " : "\n  ");
        j += std::format("{{\"name\":{},\"size\":{},\"mtime\":{},\"crc\":\"{:08X}\",\"master\":{},\"light\":{},\"slot\":\"{}\"}}", JsonText(p.name), p.size, p.mtime, p.sampleCrc, p.master, p.light,
                         slot.light ? std::format("FE{:03X}", slot.lightSlot) : std::format("{:02X}", slot.top));
    }
    j += "\n ]\n}\n";
    return j;
}

}  // namespace fobj::scan
