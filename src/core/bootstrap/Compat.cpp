#include "PCH.h"

#include "core/bootstrap/Compat.h"

#include "core/debug/Settings.h"
#include "platform/classes/TypeRegistries.h"
#include "platform/hooks/StandDown.h"
#include "platform/hooks/registry/Registry.h"
#include "platform/hooks/takeover/Takeover.h"

#include <config/compat/LateHooks.h>
#include <hky/codec/Fnv1a.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <mutex>
#include <string>

#pragma comment(lib, "version.lib")

namespace CB::core::bootstrap::compat {

    namespace {

        namespace reg = CB::config::compat;
        namespace eng = CB::platform::hooks::engine;

        constexpr const char* kPluginsDir = "Data/SKSE/Plugins";
        /// @brief The modules caught hooking too late to stand down (config/compat/LateHooks.h): in CB's settings folder,
        ///        not its cache, so deleting the cache to rebuild it doesn't forget them.
        constexpr const char* kLateHooksFile = "Data/SKSE/Plugins/Community Behaviors/late-hooks.txt";

        std::vector<reg::Finding> g_findings;

        std::mutex               g_driftLock;
        std::vector<std::string> g_drift;

        /// @note The filesystem decides what counts as the same name (a case-insensitive volume, MO2's virtual one): the
        ///       registry's spelling goes in exactly as written, nothing is folded here.
        bool ScanPresent(std::string_view dll)
        {
            std::error_code ec;
            return std::filesystem::exists(std::filesystem::path(kPluginsDir) / std::filesystem::path(std::string(dll)), ec);
        }

        bool Loaded(std::string_view dll)
        {
            return ::GetModuleHandleW(std::wstring(dll.begin(), dll.end()).c_str()) != nullptr;
        }

        bool Found(std::string_view dll)
        {
            return std::ranges::any_of(g_findings, [&](const reg::Finding& f) {
                return std::ranges::find(f.dlls, dll) != f.dlls.end();
            });
        }

        std::wstring Wide(std::string_view s) { return std::filesystem::path(std::string(s)).wstring(); }

        /// @brief The message every stand-down ends with: where the details are.
        std::string Tail()
        {
            const std::string log = PluginLogger::g_logPath.empty() ? std::string("CommunityBehaviors.log in SKSE's log folder")
                                                                     : PluginLogger::g_logPath.string();
            return "\n\nCommunity Behaviors has switched itself off: the game goes on as if it were not installed.\nDetails are in "
                   + log + ".";
        }

        /// @brief Shows `text` before the game's window exists; the loader thread waits for the player's OK.
        void Show(const std::string& text)
        {
            ::MessageBoxW(nullptr, Wide(text).c_str(), L"Community Behaviors", MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
        }

        /// @brief Stands CB down: every hook passes through from here on, then what CB installed is handed back.
        /// @param installed whether SKSEPluginLoad got as far as installing (false: Preflight, before anything).
        void StandDown(bool installed)
        {
            platform::hooks::MarkStoodDown();
            if (!installed) {
                LOG_ERROR("compat: Community Behaviors stands down before installing anything");
                return;
            }
            const std::size_t behind     = platform::hooks::HandBackTakeover();
            const bool        registries = platform::classes::HandBackTypeRegistries();
            LOG_ERROR("compat: Community Behaviors stood down — every hook passes through, the takeover is handed back ({} behind "
                      "another plugin's detour run CB's matched body), the type registries {}",
                      behind, registries ? "are Havok's own" : "forward and own nothing");
        }

        /// @return the module holding `a`, or null when no module does (a trampoline's memory, the heap).
        HMODULE ModuleAt(std::uintptr_t a)
        {
            HMODULE mod = nullptr;
            if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                      reinterpret_cast<LPCWSTR>(a), &mod))
                return nullptr;
            return mod;
        }

        std::filesystem::path PathOf(HMODULE mod)
        {
            wchar_t path[MAX_PATH]{};
            return ::GetModuleFileNameW(mod, path, MAX_PATH) ? std::filesystem::path(path) : std::filesystem::path();
        }

        /// @brief Where a call that leaves the exe really goes: the module, and the offset into it.
        struct Reach {
            HMODULE        module = nullptr;
            std::uintptr_t at     = 0;   ///< the final address
            std::string    route;        ///< each hop, for the log
        };

        /// @brief Follows `call`'s rel32 through trampoline stubs (`jmp rel32`, `jmp [rip+0]`) to the first module.
        /// @note  SKSE's write_call goes through a trampoline the plugin allocated near the exe, which belongs to no module.
        Reach Follow(std::uintptr_t call)
        {
            Reach r;
            std::int32_t disp;
            std::memcpy(&disp, reinterpret_cast<const void*>(call + 1), 4);
            std::uintptr_t at = call + 5 + disp;
            for (int hop = 0; hop < 4; ++hop) {
                r.route += std::format("{}0x{:X}", hop ? " -> " : "", at);
                if (HMODULE mod = ModuleAt(at)) {
                    r.module = mod;
                    r.at     = at;
                    return r;
                }
                const auto* p = reinterpret_cast<const std::uint8_t*>(at);
                if (p[0] == 0xFF && p[1] == 0x25 && p[2] == 0 && p[3] == 0 && p[4] == 0 && p[5] == 0) {
                    std::memcpy(&at, p + 6, 8);
                } else if (p[0] == 0xE9) {
                    std::memcpy(&disp, p + 1, 4);
                    at += 5 + disp;
                } else {
                    break;
                }
            }
            r.at = at;
            return r;
        }

        /// @brief The version resource's fixed version and the strings that name the file.
        std::string VersionOf(const std::filesystem::path& file)
        {
            DWORD      handle = 0;
            const auto size   = ::GetFileVersionInfoSizeW(file.c_str(), &handle);
            if (!size) return "no version resource";
            std::vector<std::byte> data(size);
            if (!::GetFileVersionInfoW(file.c_str(), 0, size, data.data())) return "version resource unreadable";
            std::string out;
            VS_FIXEDFILEINFO* fixed = nullptr;
            UINT              len   = 0;
            if (::VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&fixed), &len) && fixed && len)
                out = std::format("{}.{}.{}.{}", HIWORD(fixed->dwFileVersionMS), LOWORD(fixed->dwFileVersionMS), HIWORD(fixed->dwFileVersionLS),
                                  LOWORD(fixed->dwFileVersionLS));
            struct Lang { WORD language, codepage; }* langs = nullptr;
            if (::VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&langs), &len) && langs && len) {
                for (const wchar_t* key : { L"ProductName", L"FileDescription", L"CompanyName" }) {
                    const std::wstring q = std::format(L"\\StringFileInfo\\{:04x}{:04x}\\{}", langs[0].language, langs[0].codepage, key);
                    wchar_t*           v = nullptr;
                    if (::VerQueryValueW(data.data(), q.c_str(), reinterpret_cast<void**>(&v), &len) && v && len > 1)
                        out += std::format(", {} '{}'", std::filesystem::path(key).string(), std::filesystem::path(v).string());
                }
            }
            return out.empty() ? "empty version resource" : out;
        }

        /// @brief SKSE's public plugin version record, as a plugin exports it (`SKSEPlugin_Version`).
        struct SksePluginVersion {
            std::uint32_t dataVersion;
            std::uint32_t pluginVersion;
            char          name[256];
            char          author[256];
        };

        std::string Bounded(const char* s, std::size_t n) { return std::string(s, strnlen(s, n)); }

        /// @return FNV-1a 64 of the file's bytes as 16 hex digits, or nullopt when it can't be read.
        std::optional<std::string> FileHash(const std::filesystem::path& file)
        {
            std::error_code ec;
            const auto      size = std::filesystem::file_size(file, ec);
            if (ec) return std::nullopt;
            std::ifstream             in(file, std::ios::binary);
            std::vector<std::uint8_t> bytes(size);
            if (!in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size))) return std::nullopt;
            return std::format("{:016x}", hky::codec::Fnv1a64(bytes.data(), bytes.size()));
        }

        std::vector<reg::LateHook> ReadLateHooks()
        {
            std::ifstream in(kLateHooksFile, std::ios::binary);
            if (!in) return {};
            const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            return reg::ParseLateHooks(text);
        }

        void WriteLateHooks(const std::vector<reg::LateHook>& hooks)
        {
            std::error_code ec;
            if (hooks.empty()) {
                std::filesystem::remove(kLateHooksFile, ec);
                return;
            }
            std::filesystem::create_directories(std::filesystem::path(kLateHooksFile).parent_path(), ec);
            std::ofstream out(kLateHooksFile, std::ios::binary | std::ios::trunc);
            out << reg::FormatLateHooks(hooks);
            if (!out) LOG_ERROR("compat: could not write {} — the next launch won't know the mod", kLateHooksFile);
        }

        /// @brief The modules an earlier launch caught too late: one still installed unchanged stands CB down like a listed
        ///        mod; one gone or changed is forgotten, and the sites are checked again as normal.
        /// @return the message lines for the ones still installed; empty when none is.
        std::string RememberedLateHooks()
        {
            const auto hooks = ReadLateHooks();
            if (hooks.empty()) return {};
            const auto check = reg::CheckLateHooks(hooks, [](std::string_view file) {
                return FileHash(std::filesystem::path(kPluginsDir) / std::filesystem::path(std::string(file)));
            });
            for (const auto& h : check.dropped)
                LOG_INFO("compat: {} (caught hooking too late on an earlier launch) is gone or changed — checked again as normal", h.file);
            if (!check.dropped.empty()) WriteLateHooks(check.still);
            std::string lines;
            for (const auto& h : check.still) {
                LOG_ERROR("compat: {} found [caught on an earlier launch hooking where graphs are put together; same file, {}]", h.file, h.hash);
                lines += std::format("\n\n{}\nAn earlier launch caught it hooking where the game puts behavior graphs together (that "
                                     "launch's log has its snapshot).", h.file);
            }
            return lines;
        }

        /// @brief Everything needed to add the module to the registry from a log alone. Never a copy of the file.
        std::string Snapshot(HMODULE mod, const std::vector<std::string>& sites)
        {
            const std::filesystem::path file = PathOf(mod);
            std::string out = std::format("compat: snapshot of {}\n  path: {}", file.filename().string(), file.string());
            std::error_code ec;
            const auto size = std::filesystem::file_size(file, ec);
            out += ec ? std::format("\n  size: unreadable ({})", ec.message()) : std::format("\n  size: {} bytes", size);
            if (const auto hash = FileHash(file)) out += "\n  FNV-1a 64: " + *hash;
            out += "\n  version: " + VersionOf(file);
            if (const auto* v = reinterpret_cast<const SksePluginVersion*>(::GetProcAddress(mod, "SKSEPlugin_Version")))
                out += std::format("\n  SKSE plugin: '{}' by '{}', version {} (record {})", Bounded(v->name, sizeof v->name),
                                   Bounded(v->author, sizeof v->author), v->pluginVersion, v->dataVersion);
            else
                out += "\n  SKSE plugin: no SKSEPlugin_Version record";
            if (::GetProcAddress(mod, "SKSEPlugin_Query")) out += " (exports SKSEPlugin_Query)";
            for (const std::string& s : sites) out += "\n  hooks: " + s;
            const std::string name = file.filename().string();
            for (const std::string& p : platform::hooks::ForeignPatches())
                if (p.find(name) != std::string::npos) out += "\n  patches: " + p;
            return out;
        }

    }  // namespace

    Verdict Preflight()
    {
        g_findings = reg::Match(&ScanPresent);
        if (g_findings.empty())
            LOG_INFO("compat: none of the {} mods CB knows it clashes with are in {}.", reg::Entries().size(), kPluginsDir);
        std::string banned;
        for (const reg::Finding& f : g_findings) {
            const reg::Entry& e = *f.entry;
            const std::string who = std::string(e.name) + " (" + std::string(f.dlls.front()) + ")";
            if (e.severity == reg::Severity::Banned) {
                LOG_ERROR("compat: {} found [banned]", who);
                std::string why;
                for (const reg::Action& a : e.actions) {
                    LOG_ERROR("compat:   {}", a.text);
                    if (a.kind == reg::Action::Kind::Notice) why += (why.empty() ? "" : " ") + std::string(a.text);
                }
                LOG_ERROR("compat:   instead: {}", e.instead);
                banned += std::format("\n\n{}\n{}\nInstead: {}", who, why, e.instead);
                continue;
            }
            if (e.severity == reg::Severity::Note) LOG_INFO("compat: {} found [{}]", who, reg::SeverityName(e.severity));
            else LOG_WARN("compat: {} found [{}]", who, reg::SeverityName(e.severity));
            for (const reg::Action& a : e.actions) {
                if (a.kind == reg::Action::Kind::Notice) {
                    LOG_WARN("compat:   {}", a.text);
                } else {
                    core::debug::ForceOff(a.text, std::string(e.name) + " is installed");
                    LOG_WARN("compat:   {} is off", a.text);
                }
            }
        }
        banned += RememberedLateHooks();
        if (banned.empty()) return Verdict::Go;
        Show("These mods change what behavior graphs are made of while the game runs, which Community Behaviors does not "
             "work beside. Graphs are put together by Community Behaviors' compiler, before they load." + banned + Tail());
        StandDown(false);
        return Verdict::StandDown;
    }

    void Postflight()
    {
        std::vector<std::string> drift;
        for (const reg::Entry& e : reg::Entries()) {
            for (const std::string_view dll : e.dlls) {
                const bool found  = Found(dll);
                const bool loaded = Loaded(dll);
                if (found && !loaded)
                    drift.push_back(std::string(dll) + " is in " + kPluginsDir + " but did not load (disabled, or it failed); CB acted on it anyway.");
                else if (!found && loaded)
                    drift.push_back(std::string(dll) + " loaded but the scan of " + kPluginsDir + " did not find it; CB did NOT act on " + std::string(e.name) + ".");
            }
        }
        for (const std::string& line : drift) LOG_ERROR("compat: {}", line);
        if (drift.empty()) LOG_INFO("compat: the plugin scan and the loaded modules agree ({} finding(s)).", g_findings.size());
        std::scoped_lock lock(g_driftLock);
        g_drift = std::move(drift);
    }

    void CheckInjectionSites(bool late)
    {
        if (platform::hooks::StoodDown()) return;
        const HMODULE exe = ::GetModuleHandleW(nullptr);
        const HMODULE self = ModuleAt(reinterpret_cast<std::uintptr_t>(&Findings));
        std::vector<std::pair<HMODULE, std::string>> foreign;
        std::size_t checked = 0;
        for (const eng::Symbol* s : { &eng::SymbolIdMap_CallSite, &eng::LoadClips_CallSite }) {
            if (!eng::Available(*s)) {
                LOG_INFO("compat: {} has no pin on this runtime — not checked", s->name);
                continue;
            }
            const std::uintptr_t call = eng::Resolve(*s);
            if (*reinterpret_cast<const std::uint8_t*>(call) != 0xE8) {
                LOG_ERROR("compat: {} is no longer a call (0x{:02X} at 0x{:X}) — someone rewrote it", s->name,
                          *reinterpret_cast<const std::uint8_t*>(call), call);
                continue;
            }
            ++checked;
            const Reach r = Follow(call);
            if (r.module == exe || r.module == self) continue;
            const std::string where = r.module ? std::format("{}+0x{:X}", PathOf(r.module).filename().string(),
                                                             r.at - reinterpret_cast<std::uintptr_t>(r.module))
                                               : std::format("0x{:X}, in no module", r.at);
            const std::string line = std::format("{} at 0x{:X} now reaches {} ({})", s->name, call, where, r.route);
            LOG_ERROR("compat: {}", line);
            foreign.emplace_back(r.module, line);
        }
        if (foreign.empty()) {
            LOG_INFO("compat: {} graph-creation call(s) checked{}: they still reach the game's own code", checked, late ? " again" : "");
            return;
        }
        std::string names;
        std::vector<HMODULE> seen;
        for (const auto& [mod, line] : foreign) {
            if (std::ranges::find(seen, mod) != seen.end()) continue;
            seen.push_back(mod);
            std::vector<std::string> sites;
            for (const auto& [m, l] : foreign)
                if (m == mod) sites.push_back(l);
            if (mod) {
                const std::string snap = Snapshot(mod, sites);
                for (std::size_t from = 0; from <= snap.size();) {
                    const std::size_t end = std::min(snap.find('\n', from), snap.size());
                    LOG_ERROR("{}", snap.substr(from, end - from));
                    from = end + 1;
                }
                names += "\n  " + PathOf(mod).filename().string();
                /// @note Only this finding is remembered: the file can never stand CB down for something not at the sites.
                if (late) {
                    const std::string name = PathOf(mod).filename().string();
                    if (const auto hash = FileHash(std::filesystem::path(kPluginsDir) / name)) {
                        WriteLateHooks(reg::RememberLateHook(ReadLateHooks(), { name, *hash }));
                        LOG_ERROR("compat: {} remembered in {}: the next launch stands down while it is installed", name, kLateHooksFile);
                    } else {
                        LOG_ERROR("compat: {} is not in {} — it can't be remembered for the next launch", name, kPluginsDir);
                    }
                }
            } else {
                names += "\n  an unknown hook (in no module)";
            }
        }
        const std::string what = "Another mod hooks where the game puts behavior graphs together, which only a mod that changes what "
                                 "graphs are made of while the game runs needs:" + names +
                                 "\n\nIt is not on Community Behaviors' list, so a snapshot of it is in the log for its author or ours.";
        if (late) {
            /// @note Too late to hand back: the game holds CB's animation data, and vanilla graphs beside it would bind the
            ///       wrong clips. CB keeps running; the player removes the mod.
            LOG_ERROR("compat: found after the game loaded its animation data — Community Behaviors can't switch itself off "
                      "cleanly now and keeps running");
            /// @note The game's window is up by now, where a Windows message box can hide behind it: the game's own box.
            const std::string text = what + "\n\nIt was found too late for Community Behaviors to switch itself off now. From the next "
                                            "start, Community Behaviors stays off while it is installed.\nDetails are in " +
                                     PluginLogger::g_logPath.string() + ".";
            RE::DebugMessageBox(text.c_str());
            return;
        }
        Show(what + Tail());
        StandDown(true);
    }

    const std::vector<reg::Finding>& Findings()
    {
        return g_findings;
    }

    std::vector<std::string> Drift()
    {
        std::scoped_lock lock(g_driftLock);
        return g_drift;
    }

}  // namespace CB::core::bootstrap::compat
