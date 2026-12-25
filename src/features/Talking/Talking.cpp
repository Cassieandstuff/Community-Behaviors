#include "PCH.h"

#include "features/Talking/Talking.h"

#include <core/debug/Settings.h>

#include <PluginLogger.h>

#include <atomic>
#include <cstring>

namespace CB::feature::talking {

    namespace {

        constexpr const char* kNode  = "TK_Talking";
        constexpr int         kLines = 400;

    }  // namespace

    void Picked(const RE::Actor& actor, const char* node, const hky::locomotion::Database& db, const hky::locomotion::MatchStep& step)
    {
        if (!node || std::strcmp(node, kNode) != 0 || step.nextClip < 0) return;
        static const bool       on = core::debug::On("logs.talking");
        static std::atomic<int> said{ 0 };
        if (!on || said.fetch_add(1, std::memory_order_relaxed) >= kLines) return;

        const char* const who  = actor.GetName();
        const auto& clip = db.clips[static_cast<std::size_t>(step.nextClip)];
        const auto& data = actor.GetActorRuntimeData();
        LOG_INFO("talking: {} ({:08X}) plays '{}' from '{}': cost {:.2f}, the best of {} frames that could start; asked by {}; mood {} at {}, voice timer {:.2f}, before it '{}'",
                 who ? who : "somebody", actor.GetFormID(), clip.name, clip.database >= 0 ? db.databases[static_cast<std::size_t>(clip.database)].name : "-",
                 step.result.best, step.result.searched, step.trigger ? step.trigger : "-", static_cast<int>(data.emotionType), data.emotionValue, data.voiceTimer,
                 step.clip >= 0 ? db.clips[static_cast<std::size_t>(step.clip)].name : "nothing");
    }

}  // namespace CB::feature::talking
