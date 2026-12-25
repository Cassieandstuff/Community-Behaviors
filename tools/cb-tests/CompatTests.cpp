/// @file
/// @brief The compatibility registry's table and matching.

#include "TestSupport.h"

#include <config/compat/LateHooks.h>
#include <config/compat/Registry.h>

#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace CB::config::tests {

namespace {

namespace reg = CB::config::compat;

const reg::Finding* Find(const std::vector<reg::Finding>& found, std::string_view id) {
    for (const reg::Finding& f : found)
        if (f.entry->id == id) return &f;
    return nullptr;
}

void TableChecks() {
    std::set<std::string_view> ids, dlls;
    for (const reg::Entry& e : reg::Entries()) {
        const std::string who(e.id);
        Check(!e.id.empty() && !e.name.empty(), who + ": has an id and a name");
        Check(ids.insert(e.id).second, who + ": the id is unique");
        Check(!e.dlls.empty(), who + ": names at least one DLL");
        Check(!e.actions.empty(), who + ": does something when found");
        for (const std::string_view dll : e.dlls) {
            Check(dll.size() > 4 && dll.substr(dll.size() - 4) == ".dll", who + ": '" + std::string(dll) + "' is a .dll file name");
            Check(dll.find_first_of("/\\") == std::string_view::npos, who + ": '" + std::string(dll) + "' is a bare file name");
            Check(dlls.insert(dll).second, who + ": '" + std::string(dll) + "' belongs to one entry only");
        }
        bool notice = false;
        for (const reg::Action& a : e.actions) {
            Check(!a.text.empty(), who + ": an action has its text");
            notice = notice || a.kind == reg::Action::Kind::Notice;
        }
        Check(notice, who + ": tells the user, not only acts");
        Check(!reg::SeverityName(e.severity).empty() && reg::SeverityName(e.severity) != "?", who + ": severity has a name");
        Check((e.severity == reg::Severity::Banned) == !e.instead.empty(), who + ": a banned mod, and only one, says what to use instead");
        if (e.severity == reg::Severity::Banned)
            for (const reg::Action& a : e.actions)
                Check(a.kind == reg::Action::Kind::Notice, who + ": a banned mod only tells (CB stands down whole, no feature switch)");
    }
}

void MatchChecks() {
    Check(reg::Match([](std::string_view) { return false; }).empty(), "nothing present, nothing found");

    const auto only = [](std::string_view want) {
        return [want](std::string_view dll) { return dll == want; };
    };

    const auto tdm = reg::Match(only("TrueDirectionalMovement.dll"));
    Check(tdm.size() == 1 && tdm[0].entry->id == "tdm", "True Directional Movement's DLL finds its entry");
    bool disablesCamera = false;
    for (const reg::Action& a : tdm.empty() ? std::span<const reg::Action>{} : tdm[0].entry->actions)
        disablesCamera = disablesCamera || (a.kind == reg::Action::Kind::DisableFeature && a.text == "camera");
    Check(disablesCamera, "True Directional Movement switches the camera off");

    const auto both = reg::Match([](std::string_view dll) { return dll == "BFCO.dll" || dll == "OpenAnimationReplacer.dll"; });
    Check(both.size() == 2 && Find(both, "bfco") && Find(both, "oar"), "two present mods find two entries");

    /// @note Banned (the user, 2026-12-24): the mods that change what a graph is made of while the game runs.
    for (const auto& [dll, id] : { std::pair{ "OpenAnimationReplacer.dll", "oar" }, std::pair{ "DynamicAnimationReplacer.dll", "dar" },
                                   std::pair{ "BehaviorDataInjector.dll", "bdi" }, std::pair{ "AnimationInjector.dll", "animinj" } }) {
        const auto found = reg::Match(only(dll));
        Check(found.size() == 1 && found[0].entry->id == id && found[0].entry->severity == reg::Severity::Banned,
              std::string(dll) + " is banned");
    }
    for (const auto* dll : { "TrueDirectionalMovement.dll", "SmoothCam.dll", "AnimationMotionRevolution.dll", "BFCO.dll", "MCO.dll" }) {
        const auto found = reg::Match(only(dll));
        Check(found.size() == 1 && found[0].entry->severity != reg::Severity::Banned, std::string(dll) + " only uses the graph's interface: not banned");
    }

    /// @note The probe gets the registry's own spelling, byte for byte: a case-folded name would never match here.
    Check(reg::Match(only("truedirectionalmovement.dll")).empty(), "matching never folds case: the probe decides");
}

/// @brief A module caught hooking too late is remembered: the same file stands CB down at the next launch, a changed or
///        gone one is forgotten.
void LateHookChecks() {
    const std::vector<reg::LateHook> hooks{ { "Same.dll", "00000000000000aa" }, { "Changed.dll", "00000000000000bb" },
                                            { "Gone.dll", "00000000000000cc" } };
    const auto now = [](std::string_view file) -> std::optional<std::string> {
        if (file == "Same.dll") return std::string("00000000000000aa");
        if (file == "Changed.dll") return std::string("00000000000000ff");
        return std::nullopt;
    };
    const auto check = reg::CheckLateHooks(hooks, now);
    Check(check.still.size() == 1 && check.still[0].file == "Same.dll", "the same file, unchanged, still stands CB down");
    Check(check.dropped.size() == 2 && check.dropped[0].file == "Changed.dll" && check.dropped[1].file == "Gone.dll",
          "a changed file and a gone one are forgotten");

    const auto parsed = reg::ParseLateHooks(reg::FormatLateHooks(hooks));
    Check(parsed.size() == 3 && parsed[1].file == "Changed.dll" && parsed[1].hash == "00000000000000bb", "the file reads back what was written");
    Check(reg::ParseLateHooks("# a comment\r\n\nNoTab.dll\n\tnofile\nA.dll\tff\r\n").size() == 1, "comments, blanks and broken lines are skipped");

    const auto again = reg::RememberLateHook(hooks, { "Same.dll", "1111111111111111" });
    Check(again.size() == 3 && again.back().file == "Same.dll" && again.back().hash == "1111111111111111", "one file keeps one entry");
}

}  // namespace

void RunCompatTests() {
    TableChecks();
    MatchChecks();
    LateHookChecks();
}

}  // namespace CB::config::tests
