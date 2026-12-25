#include "PCH.h"

#include "core/debug/DebugPage.h"

#include "core/debug/DebugFlags.h"
#include "core/debug/Settings.h"

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

/// @file
/// @brief SKSE Menu Framework > Community Behaviors > Settings and Debug, drawn from the lists (DebugFlags.h's kFlags and
///        kPlayerKeys, every debug.json's kEntries), so a new entry or player setting needs no page code.
/// @note  Calls SMF's ImGui exports by name, as DebugOverlay does: SKSEMenuFramework.h stays in one translation unit
///        (CharConfigMenu.cpp), since its inline wrappers read a module handle that is static per translation unit.

namespace CB::core::debug {

    namespace {

        struct Vec2 { float x, y; };

        using AddSect_t     = void (*)(const char*, void(__stdcall*)());
        using Checkbox_t    = bool (*)(const char*, bool*);
        using TextU_t       = void (*)(const char*, const char*);
        using TextV_t       = void (*)(const char*, va_list);
        using Separator_t   = void (*)(const char*);
        using SameLine_t    = void (*)(float, float);
        using Button_t      = bool (*)(const char*, Vec2);
        using SmallButton_t = bool (*)(const char*);
        using Hovered_t     = bool (*)(int);
        using InputHint_t   = bool (*)(const char*, const char*, char*, std::size_t, int, void*, void*);
        using PushId_t      = void (*)(const char*);
        using PopId_t       = void (*)();

        struct Gui {
            Checkbox_t    checkbox    = nullptr;
            TextU_t       text        = nullptr;
            TextV_t       disabled    = nullptr;
            TextV_t       wrapped     = nullptr;
            TextV_t       tooltip     = nullptr;
            Separator_t   separator   = nullptr;
            SameLine_t    sameLine    = nullptr;
            Button_t      button      = nullptr;
            SmallButton_t smallButton = nullptr;
            Hovered_t     hovered     = nullptr;
            InputHint_t   inputHint   = nullptr;
            PushId_t      pushId      = nullptr;
            PopId_t       popId       = nullptr;
        } g;

        void Call(TextV_t f, const char* fmt, ...)
        {
            va_list args;
            va_start(args, fmt);
            f(fmt, args);
            va_end(args);
        }

        void Tip(std::string_view help)
        {
            if (!help.empty() && g.hovered(0)) Call(g.tooltip, "%s", std::string(help).c_str());
        }

        bool IsPlayerKey(std::string_view section, std::string_view key)
        {
            for (const PlayerKey& p : kPlayerKeys)
                if (p.section == section && p.key == key) return true;
            return false;
        }

        /// @brief The player's own on/off settings: every IniBool flag whose key is a player key.
        void __stdcall DrawSettings()
        {
            Call(g.disabled, "%s", "Saved to player.ini, which no update replaces. Each takes effect at the next launch.");
            for (const Flag& f : kFlags) {
                if (f.kind != FlagKind::IniBool || !IsPlayerKey(f.section, f.key)) continue;
                bool on = FlagOn(f.id);
                const std::string label(f.label);
                if (g.checkbox(label.c_str(), &on)) SetValue(f.section, f.key, on ? "true" : "false");
                Tip(f.help);
                if (const std::string forced = ForcedOffReason(f.id); !forced.empty()) {
                    g.sameLine(0.0f, -1.0f);
                    Call(g.disabled, "(off: %s)", forced.c_str());
                }
            }
        }

        char g_search[64] = {};

        /// @brief Whether an entry matches the search: its id, group, label or help contains it (exact case).
        bool Matches(const Entry& e)
        {
            const std::string_view s(g_search);
            if (s.empty()) return true;
            for (const std::string_view field : { e.id, e.group, e.label, e.help })
                if (field.find(s) != std::string_view::npos) return true;
            return false;
        }

        void Set(const Entry& e, bool on) { SetValue(kListSection, e.id, on ? "true" : "false"); }

        /// @brief One entry's box, its help on hover, and "only": this one on, every other drawing and text off.
        void Row(const Entry& e)
        {
            const std::string id(e.id);
            g.pushId(id.c_str());
            bool on = On(e.id);
            const std::string label(e.label);
            if (g.checkbox(label.c_str(), &on)) Set(e, on);
            Tip(e.help);
            if (e.restart) {
                g.sameLine(0.0f, -1.0f);
                Call(g.disabled, "%s", "(from the next start)");
            }
            if (const std::string forced = ForcedOffReason(e.id); !forced.empty()) {
                g.sameLine(0.0f, -1.0f);
                Call(g.disabled, "(off: %s)", forced.c_str());
            } else if (const bool built = BuildOn(e.id); on != built) {
                g.sameLine(0.0f, -1.0f);
                Call(g.disabled, "(yours; the build's is %s)", built ? "on" : "off");
            }
            if (e.kind == EntryKind::drawing || e.kind == EntryKind::text) {
                g.sameLine(0.0f, -1.0f);
                if (g.smallButton("only")) {
                    for (const Entry& other : kEntries)
                        if (other.kind == EntryKind::drawing || other.kind == EntryKind::text) Set(other, &other == &e);
                }
            }
            g.popId();
        }

        void __stdcall DrawDebug()
        {
            g.inputHint("##search", "search", g_search, sizeof g_search, 0, nullptr, nullptr);
            g.sameLine(0.0f, -1.0f);
            /// @note Drawings and text only: a choice outlives an update, so one press must not leave an experiment or the
            ///       Havok runtime off for good.
            if (g.button("Drawings and text off", Vec2{ 0.0f, 0.0f }))
                for (const Entry& e : kEntries)
                    if (e.kind == EntryKind::drawing || e.kind == EntryKind::text) Set(e, false);
            g.sameLine(0.0f, -1.0f);
            if (g.button("Back to the build's", Vec2{ 0.0f, 0.0f }))
                for (const Entry& e : kEntries) RemoveValue(kListSection, e.id);

            bool anyExperiment = false;
            for (const Entry& e : kEntries) anyExperiment = anyExperiment || e.kind == EntryKind::experiment;
            if (anyExperiment) {
                g.separator("This round");
                for (const Entry& e : kEntries) {
                    if (e.kind != EntryKind::experiment || !Matches(e)) continue;
                    Row(e);
                    Call(g.disabled, "   on: %s   off: %s", std::string(e.a).c_str(), std::string(e.b).c_str());
                    if (!e.look.empty()) Call(g.disabled, "   look for: %s (%s)", std::string(e.look).c_str(), std::string(e.owner).c_str());
                }
            }
            /// @note Groups in the order their first entry is listed.
            std::vector<std::string_view> groups;
            for (const Entry& e : kEntries)
                if (e.kind != EntryKind::experiment && std::ranges::find(groups, e.group) == groups.end()) groups.push_back(e.group);
            for (const std::string_view group : groups) {
                bool shown = false;
                for (const Entry& e : kEntries) {
                    if (e.kind == EntryKind::experiment || e.group != group || !Matches(e)) continue;
                    if (!shown) g.separator(std::string(group).c_str()), shown = true;
                    Row(e);
                }
            }
            Call(g.disabled, "%s", "Saved to debug.ini and kept across updates, each until an update changes that entry's own default.");
        }

    }  // namespace

    void InstallPages()
    {
        const HMODULE smf = GetModuleHandleW(L"SKSEMenuFramework");
        if (!smf) return;
        const auto get = [smf](const char* name) { return GetProcAddress(smf, name); };
        g.checkbox    = reinterpret_cast<Checkbox_t>(get("igCheckbox"));
        g.text        = reinterpret_cast<TextU_t>(get("igTextUnformatted"));
        g.disabled    = reinterpret_cast<TextV_t>(get("igTextDisabledV"));
        g.wrapped     = reinterpret_cast<TextV_t>(get("igTextWrappedV"));
        g.tooltip     = reinterpret_cast<TextV_t>(get("igSetTooltipV"));
        g.separator   = reinterpret_cast<Separator_t>(get("igSeparatorText"));
        g.sameLine    = reinterpret_cast<SameLine_t>(get("igSameLine"));
        g.button      = reinterpret_cast<Button_t>(get("igButton"));
        g.smallButton = reinterpret_cast<SmallButton_t>(get("igSmallButton"));
        g.hovered     = reinterpret_cast<Hovered_t>(get("igIsItemHovered"));
        g.inputHint   = reinterpret_cast<InputHint_t>(get("igInputTextWithHint"));
        g.pushId      = reinterpret_cast<PushId_t>(get("igPushID_Str"));
        g.popId       = reinterpret_cast<PopId_t>(get("igPopID"));
        auto* addSect = reinterpret_cast<AddSect_t>(get("AddSectionItem"));
        if (!addSect || !g.checkbox || !g.text || !g.disabled || !g.wrapped || !g.tooltip || !g.separator || !g.sameLine || !g.button ||
            !g.smallButton || !g.hovered || !g.inputHint || !g.pushId || !g.popId) {
            LOG_ERROR("Community Behaviors: SKSE Menu Framework lacks an export the Settings and Debug pages need - no pages.");
            return;
        }
        addSect("Community Behaviors/Settings", &DrawSettings);
        addSect("Community Behaviors/Debug", &DrawDebug);
        LOG_INFO("Community Behaviors: Settings and Debug pages registered ({} debug list entries).", kEntries.size());
    }

}  // namespace CB::core::debug
