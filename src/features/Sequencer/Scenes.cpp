#include "PCH.h"

#include "Scenes.h"

#include <platform/game/Character.h>

#include <hky/relay/ClipCluster.h>

#include <mutex>
#include <unordered_map>

namespace CB::feature::sequencer {

    namespace {

        struct Roles {
            std::mutex                                  lock;
            std::unordered_map<RE::FormID, std::string> byRef;
        };
        Roles& All()
        {
            static Roles r;
            return r;
        }

    }  // namespace

    RE::TESObjectREFR* RefOf(const ::hkbCharacter* character)
    {
        const RE::BShkbAnimationGraph* graph = platform::game::GraphOf(character);
        /// @note `holder` is typed Actor in CommonLib, but an object's graph (a door's) holds its own reference there.
        return graph ? reinterpret_cast<RE::TESObjectREFR*>(graph->holder) : nullptr;
    }

    std::string RoleOf(RE::FormID ref)
    {
        Roles&           all = All();
        std::scoped_lock lock(all.lock);
        const auto       it = all.byRef.find(ref);
        return it == all.byRef.end() ? std::string(hky::relay::kSelfRole) : it->second;
    }

    void SetRole(RE::FormID ref, std::string_view role)
    {
        Roles&           all = All();
        std::scoped_lock lock(all.lock);
        all.byRef[ref] = std::string(role);
    }

    void ClearRole(RE::FormID ref)
    {
        Roles&           all = All();
        std::scoped_lock lock(all.lock);
        all.byRef.erase(ref);
    }

}  // namespace CB::feature::sequencer
