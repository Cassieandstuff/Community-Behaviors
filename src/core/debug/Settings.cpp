#include "PCH.h"

#include "core/debug/Settings.h"

#include "core/debug/DebugFlags.h"

#include "SimpleIni.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace CB::core::debug {

    namespace {

        constexpr const char* kIniPath    = "Data/SKSE/Plugins/Community Behaviors/settings.ini";
        constexpr const char* kPlayerPath = "Data/SKSE/Plugins/Community Behaviors/player.ini";
        constexpr const char* kDebugPath  = "Data/SKSE/Plugins/Community Behaviors/debug.ini";
        /// @brief The generated settings.ini's first line says this (cmake/DebugList.cmake).
        constexpr std::string_view kBuildMark = "WRITTEN BY THE BUILD";

        /// @brief One ini file. UTF-8 store, so a leading BOM is consumed rather than glued onto the first section name.
        struct Store {
            CSimpleIniA ini{ true };
            bool        loaded = false;
        };

        /// @brief The three files, layered (Lookup):
        ///        - settings.ini: the build's, replaced by every deploy. Read only.
        ///        - player.ini: the player's keys (kPlayerKeys) that differ from their default. Never touched by a deploy.
        ///        - debug.ini: this session's other choices (the debug page), kept across launches until settings.ini
        ///          changes: it carries the hash of the settings.ini it was written over, so a new deploy drops it.
        struct State {
            std::mutex  lock;   ///< every read and write: the config page writes while frame threads read
            Store       settings, player, debug;
            bool        settingsByBuild = false;   ///< settings.ini is the generated one, not a hand-kept file
            std::string stamp;                     ///< settings.ini's hash, which debug.ini must carry
        };

        std::string ReadAll(const char* path)
        {
            std::ifstream in(path, std::ios::binary);
            return in ? std::string(std::istreambuf_iterator<char>(in), {}) : std::string();
        }

        std::string Hash(const std::string& bytes)
        {
            std::uint64_t h = 1469598103934665603ull;
            for (const unsigned char c : bytes) h = (h ^ c) * 1099511628211ull;
            return std::format("{:016x}", h);
        }

        std::string Trim(std::string_view v)
        {
            const auto b = v.find_first_not_of(" \t");
            if (b == std::string_view::npos) return {};
            return std::string(v.substr(b, v.find_last_not_of(" \t") - b + 1));
        }

        /// @brief Whether two ini values mean the same: booleans by name, numbers by value (0x0 == 0, 0.500 == 0.5).
        bool Same(std::string_view a, std::string_view b)
        {
            const std::string x = Trim(a), y = Trim(b);
            if (x == y) return true;
            const auto boolOf = [](const std::string& s) -> std::optional<bool> {
                if (_stricmp(s.c_str(), "true") == 0) return true;
                if (_stricmp(s.c_str(), "false") == 0) return false;
                return std::nullopt;
            };
            if (const auto bx = boolOf(x), by = boolOf(y); bx && by) return *bx == *by;
            char*        ex = nullptr;
            char*        ey = nullptr;
            const double nx = std::strtod(x.c_str(), &ex), ny = std::strtod(y.c_str(), &ey);
            if (x.empty() || y.empty() || *ex || *ey) return false;
            return std::abs(nx - ny) <= 1e-6 * (std::max)({ 1.0, std::abs(nx), std::abs(ny) });
        }

        const PlayerKey* PlayerKeyOf(std::string_view section, std::string_view key)
        {
            const auto it = std::ranges::find_if(kPlayerKeys, [&](const PlayerKey& p) { return p.section == section && p.key == key; });
            return it == kPlayerKeys.end() ? nullptr : &*it;
        }

        const char* Get(const Store& s, std::string_view section, std::string_view key)
        {
            return s.loaded ? s.ini.GetValue(std::string(section).c_str(), std::string(key).c_str(), nullptr) : nullptr;
        }

        /// @brief Lines said before the log opens, kept for LogPending.
        /// @note  Settings can be read during the DLL's static initialization (a feature's namespace-scope initializer), before
        ///        SKSEPluginLoad opens the log, and LOG_* drops a line said then. Function-local, so it exists whenever that is.
        struct Pending {
            std::mutex                                lock;
            std::vector<std::pair<bool, std::string>> lines;  ///< (is an error, text)
        };

        Pending& PendingLines()
        {
            static Pending p;
            return p;
        }

        void Say(bool error, std::string text)
        {
            if (PluginLogger::g_logger) {
                if (error) LOG_ERROR("{}", text);
                else LOG_INFO("{}", text);
                return;
            }
            Pending&         p = PendingLines();
            std::scoped_lock guard(p.lock);
            p.lines.emplace_back(error, std::move(text));
        }

        bool Save(Store& s, const char* path)
        {
            std::error_code ec;
            std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
            if (s.ini.SaveFile(path) < 0) {
                Say(true, std::format("Community Behaviors: could not write {}.", path));
                return false;
            }
            s.loaded = true;
            return true;
        }

        /// @brief First launch without player.ini: its values come from the installed settings.ini, read only.
        /// @note  Only the player's keys, and only where they differ from the code's default: copying every value would pin
        ///        today's defaults, and a later round's better default would never reach the player.
        void SeedPlayer(State& s)
        {
            /// @note The build's settings.ini holds none of the player's picks: they were in the hand-kept file it replaced.
            ///       So the deploy that brings player.ini must not also ship the ini (flags-round2.md, the order).
            if (s.settingsByBuild)
                Say(true, std::string("Community Behaviors: player.ini is missing and settings.ini is the build's - your camera, dodge and shout "
                          "settings from before could not be carried over (player.ini starts empty; set them again in the menu)."));
            std::size_t copied = 0;
            for (const PlayerKey& p : kPlayerKeys) {
                const char* v = Get(s.settings, p.section, p.key);
                if (!v || Same(v, p.def)) continue;
                s.player.ini.SetValue(std::string(p.section).c_str(), std::string(p.key).c_str(), v);
                ++copied;
            }
            if (Save(s.player, kPlayerPath))
                Say(false, std::format("Community Behaviors: player.ini started from settings.ini with {} value(s) that differ from the defaults.", copied));
        }

        State& Loaded()
        {
            static State* const s = [] {
                auto*             st    = new State;
                const std::string bytes = ReadAll(kIniPath);
                st->settings.loaded     = !bytes.empty() && st->settings.ini.LoadData(bytes.data(), bytes.size()) >= 0;
                st->settingsByBuild     = bytes.substr(0, 200).find(kBuildMark) != std::string::npos;
                st->stamp               = Hash(bytes);

                std::error_code ec;
                if (std::filesystem::exists(kPlayerPath, ec)) st->player.loaded = st->player.ini.LoadFile(kPlayerPath) >= 0;
                else SeedPlayer(*st);

                if (std::filesystem::exists(kDebugPath, ec)) {
                    st->debug.loaded = st->debug.ini.LoadFile(kDebugPath) >= 0;
                    const char* over = Get(st->debug, "Round", "sSettings");
                    if (!over || st->stamp != over) {
                        Say(false, "Community Behaviors: debug.ini was written over another settings.ini - its choices are dropped.");
                        st->debug.ini.Reset();
                        st->debug.loaded = false;
                        std::filesystem::remove(kDebugPath, ec);
                    }
                }
                return st;
            }();
            return *s;
        }

        /// @brief A key's value: a player key from player.ini, then the build's settings.ini; any other key from debug.ini,
        ///        then settings.ini. Nullopt when none holds it.
        /// @note  A player key skips a hand-kept settings.ini (before the build's first shipped one): what it held was copied
        ///        into player.ini, and a key the player set back to its default must read the default, not the old value.
        std::optional<std::string> Lookup(State& s, std::string_view section, std::string_view key)
        {
            if (PlayerKeyOf(section, key)) {
                if (const char* v = Get(s.player, section, key)) return std::string(v);
                if (s.settingsByBuild)
                    if (const char* v = Get(s.settings, section, key)) return std::string(v);
                return std::nullopt;
            }
            if (const char* v = Get(s.debug, section, key)) return std::string(v);
            if (const char* v = Get(s.settings, section, key)) return std::string(v);
            return std::nullopt;
        }

        /// @brief Flags ForceOff switched off, with why. Short (a handful of rows), so a vector scanned under a lock.
        struct Forced {
            std::mutex                                       lock;
            std::vector<std::pair<std::string, std::string>> rows;   ///< (flag id, reason)
        };

        Forced& ForcedRows()
        {
            static Forced s;
            return s;
        }

        std::atomic<std::uint32_t> g_generation{ 0 };

        std::optional<bool> BoolOf(const std::string& v)
        {
            const std::string t = Trim(v);
            if (_stricmp(t.c_str(), "true") == 0 || t == "1") return true;
            if (_stricmp(t.c_str(), "false") == 0 || t == "0") return false;
            return std::nullopt;
        }

    }  // namespace

    bool FlagOn(std::string_view id)
    {
        const auto it = std::ranges::find(kFlags, id, &Flag::id);
        if (it == kFlags.end()) {
            Say(true, std::format("Community Behaviors: no debug flag '{}' in kFlags — reading it as off.", id));
            return false;
        }
        if (!ForcedOffReason(id).empty()) return false;
        if (it->kind == FlagKind::MarkerFile) {
            std::error_code ec;
            return std::filesystem::exists(std::filesystem::path("Data/community_behaviors") / it->key, ec);
        }
#ifdef NDEBUG
        const bool def = it->defOn;
#else
        const bool def = it->defOnDebug;
#endif
        State&           s = Loaded();
        std::scoped_lock guard(s.lock);
        const auto       v = Lookup(s, it->section, it->key);
        return v ? BoolOf(*v).value_or(def) : def;
    }

    bool On(std::string_view id)
    {
        const auto it = std::ranges::find(kEntries, id, &Entry::id);
        if (it == kEntries.end()) return FlagOn(id);
        if (!ForcedOffReason(id).empty()) return false;
        State&           s = Loaded();
        std::scoped_lock guard(s.lock);
        const auto       v = Lookup(s, kListSection, it->id);
        return v ? BoolOf(*v).value_or(it->defOn) : it->defOn;
    }

    void ForceOff(std::string_view id, std::string_view reason)
    {
        if (std::ranges::find(kFlags, id, &Flag::id) == kFlags.end() && std::ranges::find(kEntries, id, &Entry::id) == kEntries.end()) {
            LOG_ERROR("Community Behaviors: cannot force off '{}': no such flag or debug list entry.", id);
            return;
        }
        Forced&          f = ForcedRows();
        std::scoped_lock guard(f.lock);
        const auto       it = std::ranges::find(f.rows, id, &std::pair<std::string, std::string>::first);
        if (it == f.rows.end()) f.rows.emplace_back(std::string(id), std::string(reason));
        else if (it->second.find(reason) == std::string::npos) it->second += "; " + std::string(reason);
    }

    std::string ForcedOffReason(std::string_view id)
    {
        Forced&          f = ForcedRows();
        std::scoped_lock guard(f.lock);
        const auto       it = std::ranges::find(f.rows, id, &std::pair<std::string, std::string>::first);
        return it == f.rows.end() ? std::string() : it->second;
    }

    std::string Value(std::string_view section, std::string_view key, std::string_view def)
    {
        State&           s = Loaded();
        std::scoped_lock guard(s.lock);
        return Lookup(s, section, key).value_or(std::string(def));
    }

    void LogPending()
    {
        Pending&         p = PendingLines();
        std::scoped_lock guard(p.lock);
        for (const auto& [error, text] : p.lines) {
            if (error) LOG_ERROR("{}", text);
            else LOG_INFO("{}", text);
        }
        p.lines.clear();
    }

    bool SetValue(std::string_view section, std::string_view key, std::string_view value)
    {
        State&            s = Loaded();
        std::scoped_lock  guard(s.lock);
        const std::string sec(section), k(key), v(value);
        bool              ok = true;
        if (const PlayerKey* p = PlayerKeyOf(section, key)) {
            /// @note The default the player returns to is the build's shipped value where it ships one, else the code's.
            const char* shipped = s.settingsByBuild ? Get(s.settings, section, key) : nullptr;
            if (Same(v, shipped ? std::string_view(shipped) : p->def)) s.player.ini.Delete(sec.c_str(), k.c_str(), true);
            else s.player.ini.SetValue(sec.c_str(), k.c_str(), v.c_str());
            ok = Save(s.player, kPlayerPath);
        } else {
            s.debug.ini.SetValue("Round", "sSettings", s.stamp.c_str());
            s.debug.ini.SetValue(sec.c_str(), k.c_str(), v.c_str());
            ok = Save(s.debug, kDebugPath);
        }
        g_generation.fetch_add(1, std::memory_order_relaxed);
        return ok;
    }

    bool RemoveValue(std::string_view section, std::string_view key)
    {
        State&            s = Loaded();
        std::scoped_lock  guard(s.lock);
        const std::string sec(section), k(key);
        Store&            store = PlayerKeyOf(section, key) ? s.player : s.debug;
        const char*       path  = &store == &s.player ? kPlayerPath : kDebugPath;
        if (!store.loaded || !store.ini.Delete(sec.c_str(), k.c_str(), true)) return true;
        g_generation.fetch_add(1, std::memory_order_relaxed);
        return Save(store, path);
    }

    std::vector<std::pair<std::string, std::string>> Values(std::string_view section)
    {
        std::vector<std::pair<std::string, std::string>> out;
        State&                                           s = Loaded();
        std::scoped_lock                                 guard(s.lock);
        const std::string                                sec(section);
        const auto add = [&](Store& store) {
            CSimpleIniA::TNamesDepend keys;
            if (!store.loaded || !store.ini.GetAllKeys(sec.c_str(), keys)) return;
            keys.sort(CSimpleIniA::Entry::LoadOrder());
            for (const auto& k : keys) {
                const char* v = store.ini.GetValue(sec.c_str(), k.pItem, nullptr);
                if (!v) continue;
                const auto at = std::ranges::find(out, std::string(k.pItem), &std::pair<std::string, std::string>::first);
                if (at == out.end()) out.emplace_back(k.pItem, v);
                else at->second = v;
            }
        };
        add(s.settings);
        add(s.debug);
        add(s.player);
        return out;
    }

    std::uint32_t Generation() { return g_generation.load(std::memory_order_relaxed); }

}  // namespace CB::core::debug
