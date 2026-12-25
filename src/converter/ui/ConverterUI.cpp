#include <windows.h>
#include <shellapi.h>

#include "ui/ConverterUI.h"

#include "core/debug/Choice.h"       // the rule for a choice in debug.ini, shared with the plugin
#include "core/debug/DebugFlags.h"   // CB::core::debug::kFlags — the canonical plugin debug-flag registry (shared, dependency-free)

#include "platform/Platform.h"

#include <hky/codec/serialization/HkyArchive.h>
#include <hky/disk/Disk.h>
#include <hky/text/Text.h>

#include <imgui.h>

#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <set>

namespace fs = std::filesystem;

namespace {

namespace disk = hky::disk;
namespace text = hky::text;

std::string ExeDir() {
    wchar_t buf[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    return fs::path(std::wstring(buf, n)).parent_path().string();
}

void OpenInExplorer(const std::string& path) {
    if (path.empty()) return;
    ShellExecuteA(nullptr, "open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

// Bind a std::string to an ImGui InputText via a scratch buffer.
bool InputPath(const char* id, std::string& s) {
    char buf[2048];
    std::snprintf(buf, sizeof buf, "%s", s.c_str());
    if (ImGui::InputText(id, buf, sizeof buf)) { s = buf; return true; }
    return false;
}

/// @brief A settings file's lines (BOM dropped); none when it can't be read.
std::vector<std::string> ReadLines(const fs::path& p) {
    const std::string        body = disk::ReadFile(p, { .stripBom = true }).value_or(std::string{});
    std::vector<std::string> lines;
    for (const std::string_view l : text::SplitLines(body)) lines.emplace_back(l);
    return lines;
}

/// @brief `lines` joined with CRLF — the line ending these files have always been written with (text-mode streams).
std::string JoinCrlf(const std::vector<std::string>& lines) {
    std::string out;
    for (const auto& l : lines) { out += l; out += "\r\n"; }
    return out;
}

// ── Minimal INI bool get/upsert for the plugin's settings.ini ────────────────────────────────
// The Debug tab reads/writes the SAME file the plugin's CSimpleIniA reader (core/debug/Settings) uses ([section] key=bool).
// A targeted hand-roll (not a full INI lib) so the converter adds no new dependency; it preserves
// every other line and only touches the one key.
/// @brief `[section] key` read the way the plugin's CSimpleIniA::GetBoolValue reads it: a first char of t/y/1 is
///        true, f/n/0 false, "on"/"off" by their first two chars; nullopt — the reader's default applies — when the
///        key is absent, empty or unrecognized.
/// @note Section and key names match by CB::converter::IniNameEquals (CSimpleIniA's rule); a repeated key reads its
///       LAST value, as CSimpleIniA's (non-multikey) load keeps.
/// @brief `[section] key`'s text, its last value; empty when absent.
std::string IniGet(const fs::path& ini, const std::string& section, const std::string& key) {
    std::string cur, v;
    for (const std::string& line : ReadLines(ini)) {
        const std::string_view t = text::Trim(line);
        if (t.empty() || t[0] == '#' || t[0] == ';') continue;
        if (t.size() >= 2 && t.front() == '[' && t.back() == ']') { cur = text::Trim(t.substr(1, t.size() - 2)); continue; }
        const auto eq = t.find('=');
        if (eq == std::string_view::npos) continue;
        if (CB::converter::IniNameEquals(cur, section) && CB::converter::IniNameEquals(text::Trim(t.substr(0, eq)), key))
            v = text::Trim(t.substr(eq + 1));
    }
    return v;
}

std::optional<bool> IniGetBool(const fs::path& ini, const std::string& section, const std::string& key) {
    const std::string v = IniGet(ini, section, key);
    if (v.empty()) return std::nullopt;
    switch (v[0]) {
        case 't': case 'T': case 'y': case 'Y': case '1': return true;
        case 'f': case 'F': case 'n': case 'N': case '0': return false;
        case 'o': case 'O':
            if (v.size() > 1 && (v[1] == 'n' || v[1] == 'N')) return true;
            if (v.size() > 1 && (v[1] == 'f' || v[1] == 'F')) return false;
            break;
    }
    return std::nullopt;
}

/// @note Rewritten atomically — a failed write leaves the previous settings.ini intact.
void IniSet(const fs::path& ini, const std::string& section, const std::string& key, const std::string& valStr) {
    std::vector<std::string> lines = ReadLines(ini);

    int secStart = -1, secEnd = (int)lines.size();
    for (int i = 0; i < (int)lines.size(); ++i) {
        const std::string_view t = text::Trim(lines[i]);
        if (t.size() >= 2 && t.front() == '[' && t.back() == ']') {
            if (secStart >= 0) { secEnd = i; break; }                    // first header AFTER our section
            if (CB::converter::IniNameEquals(t.substr(1, t.size() - 2), section)) secStart = i;
        }
    }
    if (secStart < 0) {                                                   // section absent — append it
        if (!lines.empty() && !text::Trim(lines.back()).empty()) lines.push_back("");
        lines.push_back("[" + section + "]");
        lines.push_back(key + "=" + valStr);
    } else {
        int keyLine = -1;
        for (int i = secStart + 1; i < secEnd; ++i) {
            const std::string_view t  = text::Trim(lines[i]);
            const auto             eq = t.find('=');
            if (eq != std::string_view::npos && CB::converter::IniNameEquals(text::Trim(t.substr(0, eq)), key)) { keyLine = i; break; }
        }
        if (keyLine >= 0) lines[keyLine] = key + "=" + valStr;
        else              lines.insert(lines.begin() + secEnd, key + "=" + valStr);
    }
    disk::WriteFile(ini, JoinCrlf(lines), { .atomic = true });
}

void IniSetBool(const fs::path& ini, const std::string& section, const std::string& key, bool val) { IniSet(ini, section, key, val ? "true" : "false"); }

bool IsPlayerKey(std::string_view section, std::string_view key) {
    for (const auto& p : CB::core::debug::kPlayerKeys)
        if (p.section == section && p.key == key) return true;
    return false;
}

}  // namespace

ConverterUI::ConverterUI() {
    // MO2 launches the tool from the game dir, so the VFS Data folder is ./Data. Templates,
    // the private staging dir, and the settings ini live beside the exe. The load order
    // the tool manages is NOT beside the exe — it is the ACTIVE one in the Data VFS
    // (<Data>/community_behaviors/loadorder.txt), derived from m_dataDir (see BrLoadOrderPath). The
    // zip destination defaults to Downloads; persisted settings override the Data + zip fields.
    std::error_code ec;
    m_exeDir        = ExeDir();
    const fs::path exe = m_exeDir;
    m_dataDir       = (fs::current_path(ec) / "Data").string();
    m_zipDir        = CB::converter::platform::DownloadsFolder();   // point at your MO2 downloads folder
    m_templatesDir  = (exe / "schema" / "templates").string();
    m_stagingDir    = (exe / "staging").string();
    LoadSettings();   // override m_dataDir / m_zipDir from sct_converter.ini if present
    if (m_outputDir.empty()) m_outputDir = m_zipDir;   // sensible default: the downloads/mods folder
    m_planPending = true;   // build the plan on the first frame if a profile was restored from settings
}

std::string ConverterUI::BrLoadOrderPath() const {
    return (fs::path(m_dataDir) / "community_behaviors" / "loadorder.txt").string();
}

std::string ConverterUI::BrPluginsDir() const {
    return (fs::path(m_dataDir) / "community_behaviors" / "plugins").string();
}

void ConverterUI::LoadSettings() {
    for (const std::string& raw : ReadLines(fs::path(m_exeDir) / "sct_converter.ini")) {
        const std::string_view line = text::Trim(raw);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        const auto eq = line.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view key = text::Trim(line.substr(0, eq));
        const std::string_view val = text::Trim(line.substr(eq + 1));
        if (key == "data" && !val.empty()) m_dataDir = val;
        else if (key == "zip" && !val.empty()) m_zipDir = val;
        else if (key == "profile" && !val.empty()) m_profile = val;
        else if (key == "output"  && !val.empty()) m_outputDir = val;
        else if (key == "autozip") m_autoZip = (val == "1" || val == "true" || val == "yes" || val == "on");
    }
}

/// @note Rewritten atomically — a failed write leaves the previous settings intact.
void ConverterUI::SaveSettings() const {
    disk::WriteFile(fs::path(m_exeDir) / "sct_converter.ini",
                    JoinCrlf({ "# SCT Behavior Converter settings",
                               "data=" + m_dataDir,
                               "zip=" + m_zipDir,
                               "profile=" + m_profile,
                               "output=" + m_outputDir,
                               std::string("autozip=") + (m_autoZip ? "true" : "false") }),
                    { .atomic = true });
}

ConverterUI::~ConverterUI() {
    m_cancel = true;
    if (m_worker.joinable()) m_worker.join();
    SaveSettings();   // persist Data + zip dirs even if the user set them and closed without converting
}

void ConverterUI::AppendLog(std::string line) {
    std::lock_guard<std::mutex> lk(m_logMx);
    m_log.push_back(std::move(line));
}

void ConverterUI::SetZipMsg(std::string msg) {
    std::lock_guard<std::mutex> lk(m_logMx);   // the worker writes this too; Draw reads under the same lock
    m_zipMsg = std::move(msg);
}

void ConverterUI::StartConvert() {
    if (m_running) return;
    if (m_worker.joinable()) m_worker.join();
    { std::lock_guard<std::mutex> lk(m_logMx); m_log.clear(); m_zipMsg.clear(); }
    SaveSettings();
    m_cancel = false; m_running = true; m_finished = false;

    // MO2-profile only: derive the instance root from the profile (a profile dir carries modlist.txt;
    // otherwise the field already IS an instance root). dataDir = the game Data from the profile ini.
    const std::string prof(text::Trim(m_profile));
    std::string instance = prof;
    { std::error_code ec;
      if (fs::is_regular_file(fs::path(prof) / "modlist.txt", ec))
          instance = fs::path(prof).parent_path().parent_path().string(); }

    const bool        autoZip = m_autoZip;
    const std::string outDir(text::Trim(m_outputDir));
    const std::string convOut = autoZip ? m_stagingDir : outDir;      // the converter writes its tree here
    // dataDir = where the base Skyrim.hky + existing bundles are read. Prefer the VFS ./Data (has the full
    // mod overlay) when the tool is launched THROUGH MO2 and it actually contains the base; otherwise use
    // the mod folder the plan resolved as shipping the base (standalone run).
    std::string dataDir = m_plan.ok ? m_plan.gameDataDir : std::string();
    { std::error_code ec;
      if (fs::is_regular_file(fs::path(m_dataDir) / "community_behaviors" / "plugins" / "Skyrim.hky", ec))
          dataDir = m_dataDir; }

    CB::converter::Options opt{ dataDir, m_templatesDir, convOut, instance };

    const std::string zipName = "Output_Community Behaviors.zip";

    m_worker = std::thread([this, opt, autoZip, outDir, convOut, zipName]() {
        std::error_code ec;
        if (autoZip) fs::remove_all(convOut, ec);                     // clean staging for a fresh zip
        fs::create_directories(fs::path(convOut) / "community_behaviors", ec);

        m_result = CB::converter::ConvertLoadOrder(
            opt, [this](std::string s) { AppendLog(std::move(s)); }, m_cancel);

        if (m_result.ok && autoZip) {
            if (outDir.empty()) { SetZipMsg("No output folder set."); AppendLog("Package FAILED: no output folder."); }
            else {
                const std::string zip = (fs::path(outDir) / zipName).string();
                std::string err;
                const bool ok = hky::codec::HkyArchive::PackDirectory(convOut, zip, err);
                SetZipMsg(ok ? ("Packaged -> " + zip) : ("Package failed: " + err));
                AppendLog(ok ? ("Packaged -> " + zip) : ("Package FAILED: " + err));
            }
        } else if (m_result.ok) {
            SetZipMsg("Wrote converted set -> " + convOut);
            AppendLog("Wrote converted set -> " + convOut);
        }
        m_running  = false;
        m_finished = true;
    });
}

void ConverterUI::Draw() {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::Begin("SCT Behavior Converter", nullptr,
                 ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoBringToFrontOnFocus);

    if (ImGui::BeginTabBar("main", ImGuiTabBarFlags_None)) {
        if (ImGui::BeginTabItem("Converter")) {
            DrawConverterTab();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Load Order")) {
            // Manage the ACTIVE load order in the MO2 VFS Data folder — the bundles actually
            // installed under <Data>/community_behaviors/plugins and the loadorder.txt the runtime
            // reads — not a tool-private staging copy. Conversion seeds/preserves the same file
            // (see StartConvert), so the tab and the convert step agree.
            m_loadOrder.Draw(BrPluginsDir(), BrLoadOrderPath());
            ImGui::EndTabItem();
        }
#ifndef NDEBUG   // the Debug tab ships in Debug builds only
        if (ImGui::BeginTabItem("Debug")) {
            DrawDebugTab();
            ImGui::EndTabItem();
        }
#endif
        ImGui::EndTabBar();
    }

    ImGui::End();
}

/// @brief The compatibility findings of the plan: each mod that ships a DLL CB does not coexist with, how bad it is, and
///        what CB does about it (the registry's own sentences and the features it switches off).
static void DrawCompatibility(const CB::converter::LoadOrderPlan& plan) {
    namespace reg = CB::config::compat;
    if (!plan.ok || plan.compat.empty()) return;
    bool incompatible = false;
    for (const auto& c : plan.compat)
        incompatible = incompatible || c.finding.entry->severity == reg::Severity::Incompatible || c.finding.entry->severity == reg::Severity::Banned;
    const std::string header = "Compatibility: " + std::to_string(plan.compat.size()) + " mod(s) CB does not coexist with";
    ImGui::SetNextItemOpen(incompatible, ImGuiCond_Once);
    if (!ImGui::CollapsingHeader(header.c_str())) return;
    int lines = 0;
    for (const auto& c : plan.compat) lines += 1 + static_cast<int>(c.finding.entry->actions.size());
    const float h = (std::min)(ImGui::GetTextLineHeightWithSpacing() * static_cast<float>(lines) + 12.0f, 160.0f);
    ImGui::BeginChild("compat", ImVec2(0, h), true);
    for (const auto& c : plan.compat) {
        const reg::Entry& e = *c.finding.entry;
        const ImVec4 colour = e.severity == reg::Severity::Banned       ? ImVec4(1.0f, 0.3f, 0.3f, 1.0f)
                            : e.severity == reg::Severity::Incompatible ? ImVec4(0.95f, 0.5f, 0.45f, 1.0f)
                            : e.severity == reg::Severity::Warn         ? ImVec4(0.95f, 0.8f, 0.45f, 1.0f)
                                                                        : ImVec4(0.7f, 0.7f, 0.7f, 1.0f);
        ImGui::TextColored(colour, "[%.*s] %.*s", static_cast<int>(reg::SeverityName(e.severity).size()), reg::SeverityName(e.severity).data(),
                           static_cast<int>(e.name.size()), e.name.data());
        ImGui::SameLine();
        ImGui::TextDisabled("in %s", c.modName.c_str());
        std::string off;
        for (const reg::Action& a : e.actions) {
            if (a.kind == reg::Action::Kind::DisableFeature) off += (off.empty() ? "" : ", ") + std::string(a.text);
            else ImGui::TextWrapped("    %.*s", static_cast<int>(a.text.size()), a.text.data());
        }
        if (!off.empty()) ImGui::TextDisabled("    CB switches off: %s", off.c_str());
        if (!e.instead.empty()) ImGui::TextWrapped("    Banned: the converter builds nothing while it is enabled. Instead: %.*s",
                                                   static_cast<int>(e.instead.size()), e.instead.data());
    }
    ImGui::EndChild();
}

void ConverterUI::RefreshPlan() {
    m_planMsg.clear();
    const std::string prof(text::Trim(m_profile));
    if (prof.empty()) { m_plan = {}; m_planMsg = "Select an MO2 profile (or instance root) above."; return; }
    m_plan = CB::converter::BuildLoadOrderPlan(prof, [](std::string) {});
    if (!m_plan.ok) { m_planMsg = "Plan: " + m_plan.error; return; }
    int withCodes = 0; for (const auto& m : m_plan.mods) if (!m.codes.empty()) ++withCodes;
    m_planMsg = "auto-detected — " + std::to_string(m_plan.mods.size()) + " behavior mod(s), " +
                std::to_string(withCodes) + " with codes · master tables resolved (self=0, Skyrim=1)";
}

void ConverterUI::DrawLoadOrderArranger() {
    if (!m_plan.ok) {
        ImGui::Dummy(ImVec2(0, 8));
        ImGui::TextDisabled("Select an MO2 profile above to catalogue its behavior mods and resolve master tables.");
        return;
    }
    ImGui::TextDisabled("Load order — drag to reorder · priority 1 = winner · masters resolved from shared mod-codes");
    const ImGuiTableFlags tf = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                               ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp;
    if (ImGui::BeginTable("loarr", 4, tf)) {
        ImGui::TableSetupColumn("#",       ImGuiTableColumnFlags_WidthFixed, 34.0f);
        ImGui::TableSetupColumn("Mod");
        ImGui::TableSetupColumn("Codes",   ImGuiTableColumnFlags_WidthFixed, 180.0f);
        ImGui::TableSetupColumn("Masters", ImGuiTableColumnFlags_WidthFixed, 190.0f);
        ImGui::TableHeadersRow();
        for (int i = 0; i < static_cast<int>(m_plan.mods.size()); ++i) {
            auto& m = m_plan.mods[i];
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            const std::string rid = std::to_string(i + 1) + "##row" + std::to_string(i);
            ImGui::Selectable(rid.c_str(), false, ImGuiSelectableFlags_SpanAllColumns);
            if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceNoDisableHover)) {
                ImGui::SetDragDropPayload("CB_LOROW", &i, sizeof(int));
                ImGui::TextUnformatted(m.modName.c_str());
                ImGui::EndDragDropSource();
            }
            if (ImGui::BeginDragDropTarget()) {
                if (const ImGuiPayload* pl = ImGui::AcceptDragDropPayload("CB_LOROW")) {
                    const int src = *static_cast<const int*>(pl->Data);
                    if (src >= 0 && src < static_cast<int>(m_plan.mods.size()) && src != i) {
                        CB::converter::PlanMod moved = m_plan.mods[src];
                        m_plan.mods.erase(m_plan.mods.begin() + src);
                        m_plan.mods.insert(m_plan.mods.begin() + i, std::move(moved));
                        for (int k = 0; k < static_cast<int>(m_plan.mods.size()); ++k) m_plan.mods[k].priority = k + 1;
                    }
                }
                ImGui::EndDragDropTarget();
            }
            ImGui::TableSetColumnIndex(1); ImGui::TextUnformatted(m.modName.c_str());
            ImGui::TableSetColumnIndex(2);
            std::string codes; for (std::size_t c = 0; c < m.codes.size(); ++c) { if (c) codes += "  "; codes += m.codes[c]; }
            ImGui::TextColored(ImVec4(0.34f, 0.78f, 0.83f, 1.0f), "%s", codes.c_str());
            ImGui::TableSetColumnIndex(3);
            // masters[0] = Skyrim (index 1); [1+] = cross-bundle (index 2+). self is implicit index 0.
            std::string mstr = "self";
            for (std::size_t k = 0; k < m.masters.size(); ++k) { mstr += " · "; mstr += m.masters[k]; }
            ImGui::TextDisabled("%s", mstr.c_str());
        }
        ImGui::EndTable();
    }
}

void ConverterUI::DrawConverterTab() {
    const bool busy = m_running.load();

    // (Re)build the plan after the profile field settles (not on every keystroke).
    if (m_planPending && !busy && !ImGui::IsAnyItemActive()) { m_planPending = false; RefreshPlan(); }

    // ── MO2 Profile ──────────────────────────────────────────────────────────────────────────
    ImGui::TextDisabled("MO2 PROFILE");
    ImGui::BeginDisabled(busy);
    ImGui::PushItemWidth(-120.0f);
    if (InputPath("##profile", m_profile)) m_planPending = true;
    ImGui::PopItemWidth();
    ImGui::SameLine();
    if (ImGui::Button("Change…", ImVec2(110, 0))) {
        std::string p;
        if (CB::converter::platform::PickFolder("Select your MO2 profile folder (contains modlist.txt) or instance root",
                                m_profile.c_str(), p)) { m_profile = p; RefreshPlan(); }
    }
    ImGui::EndDisabled();
    if (!m_planMsg.empty())
        ImGui::TextColored(m_plan.ok ? ImVec4(0.45f, 0.82f, 0.5f, 1.0f) : ImVec4(0.95f, 0.8f, 0.45f, 1.0f),
                           "%s", m_planMsg.c_str());
    if (m_plan.ok) {
        ImGui::TextDisabled("mods: %s", m_plan.modsDir.c_str());
        if (!m_plan.gameDataDir.empty()) ImGui::TextDisabled("game data: %s", m_plan.gameDataDir.c_str());
    }
    DrawCompatibility(m_plan);
    ImGui::Separator();

    // ── main area: the load-order arranger (idle) or the conversion log (busy/finished) ────────
    const float footer = ImGui::GetFrameHeightWithSpacing() * 4.4f + 22.0f;
    float mainH = ImGui::GetContentRegionAvail().y - footer;
    if (mainH < 80.0f) mainH = 80.0f;
    ImGui::BeginChild("mainArea", ImVec2(0, mainH), false);
    if (busy || m_finished.load()) {
        std::lock_guard<std::mutex> lk(m_logMx);
        for (const auto& line : m_log) ImGui::TextUnformatted(line.c_str());
        if (busy && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 12.0f) ImGui::SetScrollHereY(1.0f);
    } else {
        DrawLoadOrderArranger();
    }
    ImGui::EndChild();

    // ── footer: output folder + toggles + convert (bottom) ─────────────────────────────────────
    ImGui::Separator();
    ImGui::TextDisabled("OUTPUT FOLDER");
    ImGui::BeginDisabled(busy);
    ImGui::PushItemWidth(-120.0f);
    InputPath("##out", m_outputDir);
    ImGui::PopItemWidth();
    ImGui::SameLine();
    if (ImGui::Button("Browse…##out", ImVec2(110, 0))) {
        std::string p;
        if (CB::converter::platform::PickFolder("Select the output folder (your MO2 mods folder, as a new mod)",
                                m_outputDir.c_str(), p)) m_outputDir = p;
    }
    ImGui::Checkbox("Zip output automatically", &m_autoZip);
    ImGui::EndDisabled();

    ImGui::Spacing();
    if (!busy) {
        const bool ready = m_plan.ok && !text::Trim(m_outputDir).empty();
        ImGui::BeginDisabled(!ready);
        const char* label = !m_plan.ok ? "Convert  (select an MO2 profile first)"
                          : text::Trim(m_outputDir).empty() ? "Convert  (choose an output folder)"
                          : "Convert load order  →  .hky bundles";
        if (ImGui::Button(label, ImVec2(-1, 40))) StartConvert();
        ImGui::EndDisabled();
    } else {
        if (ImGui::Button("Cancel", ImVec2(-1, 40))) m_cancel = true;
    }
    if (m_finished.load()) {
        if (m_result.ok)
            ImGui::TextColored(ImVec4(0.55f, 0.90f, 0.55f, 1.0f), "OK — %d mod bundle(s), %d deltas, %d set-data%s",
                               m_result.mods, m_result.deltas, m_result.setMods, m_result.skipped ? " (some skipped)" : "");
        else
            ImGui::TextColored(ImVec4(0.95f, 0.5f, 0.5f, 1.0f), "FAILED: %s", m_result.error.c_str());
    }
    {
        std::lock_guard<std::mutex> lk(m_logMx);
        if (!m_zipMsg.empty()) ImGui::TextDisabled("%s", m_zipMsg.c_str());
    }
}

void ConverterUI::DrawDebugTab() {
    namespace dbg = CB::core::debug;
    ImGui::TextUnformatted("The plugin's player settings, flags and debug list, as the game reads them at launch.");
    ImGui::TextDisabled("settings.ini is the build's (every update replaces it), player.ini the player's own, debug.ini the "
                        "debug choices, each kept until an update changes its own default. Changes apply on the NEXT game launch.");
    ImGui::Separator();

    if (m_dataDir.empty()) {
        ImGui::TextColored(ImVec4(0.95f, 0.5f, 0.5f, 1.0f), "Set the Data folder on the Converter tab first.");
        return;
    }

    const fs::path dir         = fs::path(m_dataDir) / "SKSE" / "Plugins" / "Community Behaviors";
    const fs::path settingsIni = dir / "settings.ini";
    const fs::path playerIni   = dir / "player.ini";
    const fs::path debugIni    = dir / "debug.ini";
    const fs::path markerDir   = fs::path(m_dataDir) / "community_behaviors";
    const auto held = [](const fs::path& ini, const std::string& section, const std::string& key) -> std::optional<std::string> {
        const std::string v = IniGet(ini, section, key);
        return v.empty() ? std::nullopt : std::optional<std::string>(v);
    };
    const auto shipped = [&](const std::string& section, const std::string& key, bool def) {
        return held(settingsIni, section, key).value_or(def ? "true" : "false");
    };
    const auto read = [&](const std::string& section, const std::string& key, bool def) -> std::optional<bool> {
        if (IsPlayerKey(section, key)) {
            if (const auto v = IniGetBool(playerIni, section, key)) return v;
        } else if (dbg::choice::Stands(held(debugIni, dbg::choice::kOverSection, dbg::choice::OverKey(section, key)), shipped(section, key, def))) {
            if (const auto v = IniGetBool(debugIni, section, key)) return v;
        }
        return IniGetBool(settingsIni, section, key);
    };
    /// @note A choice back at its default stays in the file here; the plugin clears it at the next launch.
    const auto write = [&](const std::string& section, const std::string& key, bool on, bool def) {
        if (IsPlayerKey(section, key)) return IniSetBool(playerIni, section, key, on);
        IniSetBool(debugIni, section, key, on);
        IniSet(debugIni, dbg::choice::kOverSection, dbg::choice::OverKey(section, key), shipped(section, key, def));
    };
    const auto row = [&](const std::string& section, const std::string& key, const std::string& label, std::string_view help, bool def,
                         const std::string& id, const char* where) {
        const std::optional<bool> set = read(section, key, def);
        const bool                on  = set.value_or(def);
        bool                      cur = on;
        if (ImGui::Checkbox((label + "##" + id).c_str(), &cur) && cur != on) write(section, key, cur, def);
        if (!help.empty() && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", std::string(help).c_str());
        ImGui::SameLine();
        ImGui::TextDisabled("[%s, %s%s]", id.c_str(), where, set ? "" : ", default");
    };

    ImGui::SeparatorText("Settings (player.ini)");
    for (const auto& fl : dbg::kFlags)
        if (fl.kind == dbg::FlagKind::IniBool && IsPlayerKey(fl.section, fl.key))
            row(std::string(fl.section), std::string(fl.key), std::string(fl.label), fl.help, fl.defOn, std::string(fl.id), "player");

    ImGui::SeparatorText("Debug list (debug.ini)");
    for (const auto& e : dbg::kEntries) {
        std::string help(e.help);
        if (e.kind == dbg::EntryKind::experiment)
            help += "\n\nOn: " + std::string(e.a) + "\nOff: " + std::string(e.b) + "\nLook for: " + std::string(e.look);
        row(std::string(dbg::kListSection), std::string(e.id), std::string(e.group) + " / " + std::string(e.label), help, e.defOn,
            std::string(e.id), e.kind == dbg::EntryKind::experiment ? "experiment" : "debug");
    }

    ImGui::SeparatorText("Flags (debug.ini)");
    for (const auto& fl : dbg::kFlags) {
        const std::string section(fl.section), key(fl.key), id(fl.id);
        if (fl.kind == dbg::FlagKind::MarkerFile) {
            const bool on  = fs::exists(markerDir / key);
            bool       cur = on;
            if (ImGui::Checkbox((std::string(fl.label) + "##" + id).c_str(), &cur) && cur != on) {
                std::error_code ec;
                if (cur) disk::WriteFile(markerDir / key, std::string_view{});
                else     fs::remove(markerDir / key, ec);
            }
            ImGui::SameLine();
            ImGui::TextDisabled("[marker: %s]", key.c_str());
            continue;
        }
        if (IsPlayerKey(section, key)) continue;
        /// @note A build-dependent default can't be resolved here (the installed plugin's build is unknown): the release one.
        row(section, key, std::string(fl.label), fl.help, fl.defOn, id, fl.defOn != fl.defOnDebug ? "flag, default by build" : "flag");
    }

    ImGui::Separator();
    if (ImGui::Button("Open the ini folder")) OpenInExplorer(dir.string());
    ImGui::SameLine();
    ImGui::TextDisabled("Writes take effect on relaunch — the running game is unaffected.");
}
