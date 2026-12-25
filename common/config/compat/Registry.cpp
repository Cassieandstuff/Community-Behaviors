#include <config/compat/Registry.h>

namespace CB::config::compat {

    namespace {

        using A = Action;
        using K = Action::Kind;

        constexpr std::string_view kTdmDlls[]       = { "TrueDirectionalMovement.dll" };
        constexpr std::string_view kSmoothCamDlls[] = { "SmoothCam.dll" };
        constexpr std::string_view kOarDlls[]       = { "OpenAnimationReplacer.dll" };
        constexpr std::string_view kDarDlls[]       = { "DynamicAnimationReplacer.dll" };
        constexpr std::string_view kBdiDlls[]       = { "BehaviorDataInjector.dll" };
        constexpr std::string_view kAnimInjDlls[]   = { "AnimationInjector.dll" };
        constexpr std::string_view kAmrDlls[]       = { "AnimationMotionRevolution.dll" };
        constexpr std::string_view kTkDodgeDlls[]   = { "TK_Dodge_RE.dll" };
        constexpr std::string_view kDmcoDlls[]      = { "DodgeFramework.dll" };
        constexpr std::string_view kBfcoDlls[]      = { "BFCO.dll" };
        constexpr std::string_view kMcoDlls[]       = { "MCO.dll" };

        constexpr A kTdmActions[] = {
            { K::DisableFeature, "camera" },
            { K::DisableFeature, "char_movement_model" },
            { K::DisableFeature, "horse_movement_model" },
            { K::Notice, "It drives the same third-person camera and turns the body. CB's camera and its stick-relative "
                         "movement stay off." },
        };
        constexpr A kSmoothCamActions[] = {
            { K::DisableFeature, "camera" },
            { K::Notice, "It drives the same third-person camera. CB's camera stays off." },
        };
        /// @note What each banned mod does was read from its own source (stability's compiler-only.md, Research).
        constexpr A kOarActions[] = {
            { K::Notice, "It swaps the animation a clip plays each time it starts, and adds names and an event to every graph "
                         "as it is created." },
        };
        constexpr A kDarActions[] = {
            { K::Notice, "It swaps the animation a clip plays by conditions, as Open Animation Replacer does." },
        };
        constexpr A kBdiActions[] = {
            { K::Notice, "Its DLL adds variables and events to every graph as it is created. Its _BDI.json files keep "
                         "working: Community Behaviors compiles them in." },
        };
        constexpr A kAnimInjActions[] = {
            { K::Notice, "It adds states, clips and transitions to the graphs once they have loaded." },
        };
        constexpr A kAmrActions[] = {
            { K::Notice, "CB already does what it does. Disable it." },
        };
        constexpr A kTkDodgeActions[] = {
            { K::Notice, "CB is getting its own dodge system, which replaces this one." },
        };
        constexpr A kDmcoActions[] = {
            { K::Notice, "CB is getting its own dodge system, which replaces this one. It also needs Open Animation Replacer." },
        };
        constexpr A kBfcoActions[] = {
            { K::Notice, "Combat frameworks are not supported. It also needs Open Animation Replacer." },
        };
        constexpr A kMcoActions[] = {
            { K::Notice, "Combat frameworks are not supported." },
        };

        constexpr Entry kEntries[] = {
            { "tdm",       "True Directional Movement",    kTdmDlls,       Severity::Incompatible, kTdmActions },
            { "smoothcam", "SmoothCam",                    kSmoothCamDlls, Severity::Incompatible, kSmoothCamActions },
            { "oar",       "Open Animation Replacer",      kOarDlls,       Severity::Banned,       kOarActions,
              "Put the animations in a .hky bundle; a CBDynamicClipGenerator chooses among clips by conditions, inside the graph." },
            { "dar",       "Dynamic Animation Replacer",   kDarDlls,       Severity::Banned,       kDarActions,
              "Put the animations in a .hky bundle; a CBDynamicClipGenerator chooses among clips by conditions, inside the graph." },
            { "bdi",       "Behavior Data Injector (its DLL)", kBdiDlls,   Severity::Banned,       kBdiActions,
              "Remove only BehaviorDataInjector.dll and keep the mod's _BDI.json files." },
            { "animinj",   "Animation Injector",           kAnimInjDlls,   Severity::Banned,       kAnimInjActions,
              "Put the states and their clips in a .hky bundle, where Behavior Kit can open them." },
            { "amr",       "Animation Motion Revolution",  kAmrDlls,       Severity::Warn,         kAmrActions },
            { "tkdodge",   "TK Dodge RE",                  kTkDodgeDlls,   Severity::Incompatible, kTkDodgeActions },
            { "dmco",      "Dodge MCO-DXP",                kDmcoDlls,      Severity::Incompatible, kDmcoActions },
            { "bfco",      "BFCO",                         kBfcoDlls,      Severity::Incompatible, kBfcoActions },
            { "mco",       "MCO",                          kMcoDlls,       Severity::Incompatible, kMcoActions },
        };

    }  // namespace

    std::span<const Entry> Entries()
    {
        return kEntries;
    }

    std::vector<Finding> Match(const Probe& present)
    {
        std::vector<Finding> found;
        for (const Entry& entry : kEntries) {
            Finding finding{ &entry, {} };
            for (const std::string_view dll : entry.dlls)
                if (present(dll)) finding.dlls.push_back(dll);
            if (!finding.dlls.empty()) found.push_back(std::move(finding));
        }
        return found;
    }

    std::string_view SeverityName(Severity severity)
    {
        switch (severity) {
        case Severity::Note: return "note";
        case Severity::Warn: return "warn";
        case Severity::Incompatible: return "incompatible";
        case Severity::Banned: return "banned";
        }
        return "?";
    }

}  // namespace CB::config::compat
