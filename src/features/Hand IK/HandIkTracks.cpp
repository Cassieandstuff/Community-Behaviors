#include "PCH.h"

#include <platform/game/AnimationGraph.h>
#include <platform/hooks/CallSite.h>
#include <platform/hooks/Override.h>

#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Character/hkbCharacterData.h>
#include <Behavior/Behavior/Character/hkbCharacterSetup.h>

#include <PluginLogger.h>

#include <atomic>
#include <cstdint>
#include <cstring>

/// @file
/// @brief Room for hand IK in the pose: Skyrim builds every generator output with no room for hands, so the hand IK
///        control tracks (13-20) have no capacity and point at the buffer's end. hkbHandIkControlsModifier then writes
///        both hands past the buffer and the solve reads garbage there (measured in x64dbg, 2026-12-11).
/// @note  Skyrim's track layout (0x140ad26b0) ignores its hands argument: it copies a fixed table (0x14201ef60, 6 bytes
///        a track: capacity, element size, flags, type) and patches only the pose, float slot, ragdoll and attribute
///        tracks. The table's entries from track 12 on are all zero, so passing a hand count changes nothing (the
///        trace still read capacity 0 at every node, 2026-12-12). CB writes the hand entries into the layout after it.
/// @note  Two builders lay tracks out: the graph's two stored outputs (BShkbAnimationGraph_AllocateOutputs, through the
///        output constructor) and the output each frame generates into (hkbCharacter_MakeFrameOutput). Both size the
///        buffer from the layout afterwards.
/// @note  A frame output is sized after its layout (scrap heap) or laid into a caller's buffer: the two callers that
///        pass one (AE 0x140bade10, 0x140bae110) pass a 32 KB stack buffer, where a human's output is 0x24E0 bytes and
///        two hands add a few hundred.
/// @note  The construction gets the character data's numHands (Havok's finishing constructor sets 2), as Havok's own
///        hkbWorld step passes it, but only for a character whose data has a handIkDriverInfo: every other character's
///        outputs stay byte-identical to vanilla.

namespace CB::feature::handik {

    namespace {

        namespace hooks  = platform::hooks;
        namespace game   = platform::game;
        namespace engine = platform::hooks::engine;

        using Allocate    = hooks::Override<&game::BShkbAnimationGraph_AllocateOutputs>;
        using Frame       = hooks::Override<&game::hkbCharacter_MakeFrameOutput>;
        using LayoutSig   = void(std::int32_t bones, std::int32_t ragdollBones, std::int32_t attributes, std::int32_t hands,
                                 std::int32_t floatSlots, std::int32_t tracks, void* layout);
        using FrameLayout = hooks::CallSite<engine::MakeFrameOutput_TrackLayoutCall, LayoutSig>;
        using CtorLayout  = hooks::CallSite<engine::OutputCtor_TrackLayoutCall, LayoutSig>;

        constexpr int          kHandTrack0      = 13;    ///< TRACK_HAND_IK_CONTROLS_0; the blended copies
        constexpr int          kHandTrackFixed0 = 17;    ///< TRACK_HAND_IK_CONTROLS_NON_BLENDABLE_0; what the driver reads
        constexpr std::int16_t kControlBytes    = 0x60;  ///< sizeof(hkbHandIkControlData), the type registry's size
        constexpr std::uint8_t kTypeReal        = 0;     ///< blended as floats
        constexpr std::uint8_t kTypeBinary      = 2;     ///< copied from the dominant child

        /// @brief The hands the graph being allocated on this thread should have room for (0 = vanilla's).
        thread_local std::int32_t t_hands = 0;

        std::int32_t HandsOf(const ::hkbCharacter* character)
        {
            if (!character) return 0;
            const ::hkbCharacterSetup* setup     = character->m_setup;
            const ::hkbCharacterData*  data      = setup ? setup->m_data.val() : nullptr;
            if (!data || !data->m_handIkDriverInfo) return 0;
            return data->m_numHands > 0 && data->m_numHands <= 4 ? data->m_numHands : 0;
        }

        void OnAllocate(Allocate::Next next, RE::BShkbAnimationGraph* graph)
        {
            t_hands = graph ? HandsOf(reinterpret_cast<const ::hkbCharacter*>(&graph->characterInstance)) : 0;
            next(graph);
            static std::atomic<bool> logged{ false };
            if (t_hands > 0 && !logged.exchange(true))
                LOG_INFO("hand IK: a graph's outputs built with room for {} hands (Skyrim's layout has none)", t_hands);
            t_hands = 0;
        }

        /// @brief Gives `hands` hands one control each in `layout`, which holds `tracks` 6-byte entries.
        /// @note  The blended copy is stated as floats, as the table states foot IK's control (track 11, 12 floats): the
        ///        blend divides a real track's first `numData` floats by its weight (0x140ad2160), so one 0x60-byte
        ///        element would get only target x divided. The fixed copy is copied word for word (0x140ad16c0).
        void AddHandEntries(void* layout, std::int32_t tracks, std::int32_t hands)
        {
            auto* entries = static_cast<std::uint8_t*>(layout);
            auto  set     = [&](int track, std::int16_t capacity, std::int16_t elementBytes, std::uint8_t type) {
                if (track >= tracks) return;
                std::uint8_t* e = entries + track * 6;
                std::memcpy(e, &capacity, 2);
                std::memcpy(e + 2, &elementBytes, 2);
                e[4] = 0;
                e[5] = type;
            };
            for (int i = 0; i < hands; ++i) {
                set(kHandTrack0 + i, kControlBytes / 4, 4, kTypeReal);
                set(kHandTrackFixed0 + i, 1, kControlBytes, kTypeBinary);
            }
        }

        /// @brief Both layout calls: vanilla's table, then the hands of the graph this thread is building outputs for.
        template <class C>
        void OnLayout(typename C::Next next, std::int32_t bones, std::int32_t ragdollBones, std::int32_t attributes, std::int32_t hands,
                      std::int32_t floatSlots, std::int32_t tracks, void* layout)
        {
            next(bones, ragdollBones, attributes, hands, floatSlots, tracks, layout);
            if (t_hands > 0 && layout) AddHandEntries(layout, tracks, t_hands);
        }

        void* OnFrame(Frame::Next next, void* out, ::hkbCharacter* character, ::hkbBehaviorGraph* behavior, void* buffer)
        {
            const std::int32_t outer = t_hands;
            t_hands                  = HandsOf(character);
            void* result             = next(out, character, behavior, buffer);
            static std::atomic<bool> logged{ false };
            if (t_hands > 0 && !logged.exchange(true))
                LOG_INFO("hand IK: a frame's output built with room for {} hands (Skyrim's layout has none)", t_hands);
            t_hands = outer;
            return result;
        }

        [[maybe_unused]] const bool s_allocate = Allocate::Subscribe(&OnAllocate, hooks::Priority::Normal, "HandIkTracks");
        [[maybe_unused]] const bool s_frame    = Frame::Subscribe(&OnFrame, hooks::Priority::Normal, "HandIkTracks");
        [[maybe_unused]] const bool s_frameLayout = FrameLayout::Subscribe(&OnLayout<FrameLayout>, hooks::Priority::Normal, "HandIkTracks");
        [[maybe_unused]] const bool s_ctorLayout  = CtorLayout::Subscribe(&OnLayout<CtorLayout>, hooks::Priority::Normal, "HandIkTracks");

    }  // namespace

}  // namespace CB::feature::handik
