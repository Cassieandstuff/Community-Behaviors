#include "PCH.h"

#include "CharPoseSearch.h"

#include "CharGraph.h"
#include "CharGround.h"
#include "CharLoad.h"
#include "CharMotionMatching.h"
#include "CharSkeletonWatch.h"

#include "features/Animation 64/BindingIndex.h"
#include "features/Animation 64/Loader.h"

#include <platform/profile/Hitch.h>
#include <hky/locomotion/DeadBlend.h>
#include <hky/locomotion/TrunkInertia.h>
#include <core/debug/Settings.h>
#include <platform/classes/ClassRegistry.h>
#include <platform/game/Character.h>
#include <platform/profile/Profile.h>

#include <Common/Base/hkBase.h>
#include <Common/Base/Reflection/hkClass.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraphData.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraphStringData.h>
#include <Behavior/Behavior/Generator/Clip/hkbClipTriggerArray.h>
#include <Behavior/Behavior/BehaviorGraph/hkbNodeInfo.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Character/hkbCharacterSetup.h>
#include <Behavior/Behavior/Variables/hkbVariableBindingSet.h>
#include <Animation/Animation/Rig/hkaSkeleton.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>
#include <Behavior/Behavior/Generator/Clip/hkbClipGenerator.h>
#include <Behavior/Behavior/Generator/hkbGeneratorOutput.h>
#include <Behavior/Behavior/Generator/hkbGeneratorOutputUtils.h>
#include <Behavior/Behavior/Utils/hkbBoneIndexArray.h>
#include <Animation/Animation/Playback/Control/Default/hkaDefaultAnimationControl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <charconv>
#include <cstring>
#include <format>
#include <limits>
#include <mutex>
#include <new>
#include <numbers>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/// @file
/// @brief CBPoseSearchGenerator's behavior, after the SDK's hkbManualSelectorGenerator line for line, with int32 indices.
/// @note  Registered whatever the flags: a behavior holding this class loads with the add-on whether or not motion
///        matching runs, and an unregistered class name loads with a null vtable.

namespace CB::feature::controller::motion {

    namespace detail {

        namespace loco = hky::locomotion;
        static_assert(sizeof(loco::Bone) == sizeof(::hkQsTransform), "Bone mirrors hkQsTransform");

        /// @brief Game units/s upward past which an airborne switch blends as a jump's (GASP: 100 cm/s).
        constexpr float kJumpRise = 70.0f;

        /// @brief The blend's tuning from `node`'s blendDecay (bound to MM_BlendDecay), clamped to [0.01, 1] seconds. Each
        ///        switch's blend time is the matcher's (BlendNext, SituationBlendTime).
        loco::DeadBlendTuning TuningOf(const PoseSearchGenerator& node)
        {
            loco::DeadBlendTuning t;
            t.decay = std::isfinite(node.m_blendDecay) ? std::clamp(node.m_blendDecay, 0.01f, 1.0f) : 0.1f;
            return t;
        }

        inline std::atomic<float> g_blendRemaining{ 0.0f };

        constexpr int kMaxSlotLogs = 64;   ///< "who runs the node" lines per session

        /// @brief The guards' one-shot logs (a broken pose would otherwise log every frame).
        inline std::atomic<bool> g_inputLogged{ false }, g_outputLogged{ false };

    }  // namespace detail

    using namespace detail;
    using loco::DeadBlend;

    /// @brief The dead blend's state per clone (one character's node), never in the node: while the node owned it, random actors
    ///        vanished (suspected cause, not proven).
    struct BlendSlot {
        DeadBlend                             blend;
        std::vector<loco::Bone>               pose;   ///< the output pose, copied out of and back into Havok's
        /// @brief The crossfade (bMMCrossfade): the output fades from `from` (a child still generating, live) or from
        ///        `frozen` (the pose shown when it began: a same-clip jump, or no live child) over `time` seconds.
        struct Fade {
            int                     from = -1;
            float                   t = 0.0f, time = 0.0f;   ///< time <= 0: no fade
            std::vector<loco::Bone> frozen;
        }                                     fade;
        std::vector<loco::Bone>               shown;   ///< the last output pose (a frozen fade's source)
        /// @brief The crossfade's heavy part: her body's place and her chest, which take `trunkTime` (BlendNext) where the rest takes `blendTime`.
        loco::TrunkInertia                    trunk;
        const void*                           trunkSkeleton = nullptr;   ///< the skeleton `trunk` was resolved on
        float                                 trunkTime = 0.0f, trunkDt = 0.0f;   ///< trunkDt: the last update's timestep
        std::vector<loco::Bone>               live;    ///< the playing child's pose, before anything is blended into it
        /// @brief The matcher moved the playing clip to another time (jumpPending, this update); the output that shows it
        ///        blends (jumpNow, the next generate).
        /// @note  The graph updates children before their parent, so the clip shows the new time a frame after the matcher
        ///        wrote it: a blend started in the same frame's generate was already part-way in when the jump showed.
        bool                                  jumpPending = false, jumpNow = false;
        /// @brief The latest switch's blend time (BlendNext), which the next switch the output shows blends over; < 0 = none
        ///        yet, the ground's.
        float                                 blendTime = -1.0f;
        const void*                           profileSkeleton = nullptr;   ///< the skeleton blend.timeScale was resolved on
        bool                                  activated = false;   ///< the node (re)activated: its last outputs are not the pose shown since
        std::chrono::steady_clock::time_point used{};
        /// @brief The player's arm bones as the last traced output had them, live (the child's) and shown (blended), for
        ///        Tracy's frame-to-frame rotation plots; written only while the profiler runs.
        struct ArmWatch {
            const void* skeleton = nullptr;   ///< the skeleton `bone` was resolved on
            int         bone[2]  = { -1, -1 };
            loco::Quat  live[2]{}, shown[2]{};
            bool        have = false;
        }                                     arm;
    };
    struct BlendTable {
        std::mutex                                     lock;
        std::unordered_map<const void*, BlendSlot>     slots;
        std::uint32_t                                  calls = 0;
        std::unordered_set<const void*>                seen;   ///< every character that ever had a slot (the log's)
        int                                            seenLogs = 0;
    };
    BlendTable& Blends()
    {
        static BlendTable t;
        return t;
    }
    /// @brief The animations a clone holds loaded for its children while only the playing child is active.
    /// @note  Each index carries one reference in the character's binder (IAnimationClipLoader::loadAnimation, as
    ///        BSOffsetAnimationGenerator takes it): a switch's newly activated clip then finds its animation bound and
    ///        plays at once, where an unpinned one streams in (an A-pose until it lands).
    struct PinSlot {
        std::vector<std::int16_t> indices;   ///< distinct binding indices of the children's clips
        std::vector<std::uint8_t> loaded;    ///< per index: 1 = this clone holds a reference
        std::vector<std::string>  names;     ///< per index: a child clip's animation name (the stuck-pin log)
        int                       pending = 0;
        bool                      named   = false;   ///< the stuck-pin log has run
        std::chrono::steady_clock::time_point since{};   ///< when the pins were asked for (the log's load time)
    };
    struct PinTable {
        std::mutex                                 lock;
        std::unordered_map<const void*, PinSlot>   slots;
    };
    PinTable& Pins()
    {
        static PinTable t;
        return t;
    }

    using Clock                       = std::chrono::steady_clock;
    /// @brief Seconds unused before a slot is dropped (its node gone); a node that comes back starts over through activate.
    constexpr double        kDropAfter  = 300.0;
    constexpr std::uint32_t kPruneEvery = 600;    ///< blends between prunes


    namespace {


        constexpr const char* kClassName = "CBPoseSearchGenerator";

        void Finish(void* object)
        {
            if (object) new (object) PoseSearchGenerator(::hkFinishLoadedObjectFlag{});
        }
        void Cleanup(void* object) { static_cast<PoseSearchGenerator*>(object)->~PoseSearchGenerator(); }
        /// @note As the exe's own type infos take it: a finish constructor run on a scratch buffer, its vtable read off.
        const void* Vtable()
        {
            alignas(PoseSearchGenerator) unsigned char scratch[sizeof(PoseSearchGenerator)] = {};
            Finish(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }

        [[maybe_unused]] const bool s_declared = platform::classes::Declare(
            { kClassName, sizeof(PoseSearchGenerator), &Finish, &Cleanup, &Vtable });

        constexpr const char* kChooserClassName = "CBPoseSearchChooser";

        void FinishChooser(void* object)
        {
            if (object) new (object) PoseSearchChooser(::hkFinishLoadedObjectFlag{});
        }
        void CleanupChooser(void* object) { static_cast<PoseSearchChooser*>(object)->~PoseSearchChooser(); }
        const void* ChooserVtable()
        {
            alignas(PoseSearchChooser) unsigned char scratch[sizeof(PoseSearchChooser)] = {};
            FinishChooser(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }

        [[maybe_unused]] const bool s_chooserDeclared = platform::classes::Declare(
            { kChooserClassName, sizeof(PoseSearchChooser), &FinishChooser, &CleanupChooser, &ChooserVtable });

    }  // namespace

    /// @note Only the runtime members reset: the children and the selected index are the loaded bytes.
    PoseSearchChooser::PoseSearchChooser(::hkFinishLoadedObjectFlag flag)
    :   hkReferencedObject(flag),
        m_rows(flag),
        m_fallback(flag)
    {
    }

    const ::hkClass* PoseSearchChooser::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kChooserClassName));
        return cls;
    }

    PoseSearchGenerator::PoseSearchGenerator(::hkFinishLoadedObjectFlag flag)
    :   hkbGenerator(flag),
        m_children(flag),
        m_channels(flag),
        m_profiles(flag),
        m_databases(flag)
    {
        m_currentIndex = 0;
    }

    /// @note Every member is copied, so an unbound field keeps its authored value. The arrays are copied too (their
    ///       elements are the file's: the channel and profile objects, the databases' strings): a binding into
    ///       `databases:<d>/...` then writes this clone's own copy, never the template's.
    PoseSearchGenerator::PoseSearchGenerator(const PoseSearchGenerator& other)
    :   hkbGenerator(other),
        m_rootBone(other.m_rootBone),
        m_chooser(other.m_chooser),
        m_haveQuery(other.m_haveQuery),
        m_ignoreSurrounding(other.m_ignoreSurrounding),
        m_desired(other.m_desired),
        m_speed(other.m_speed),
        m_ledgeDistance(other.m_ledgeDistance),
        m_searchInterval(other.m_searchInterval),
        m_minDwell(other.m_minDwell),
        m_forcedDwell(other.m_forcedDwell),
        m_switchFloor(other.m_switchFloor),
        m_switchMargin(other.m_switchMargin),
        m_reselectTime(other.m_reselectTime),
        m_blendTimeGround(other.m_blendTimeGround),
        m_blendTimeLand(other.m_blendTimeLand),
        m_blendTimeJump(other.m_blendTimeJump),
        m_blendTimeAir(other.m_blendTimeAir),
        m_blendDecay(other.m_blendDecay),
        m_selectedIndex(other.m_selectedIndex),
        m_currentIndex(0),
        m_selectedTime(0.0f),
        m_selectedCost(0.0f),
        m_blendRemaining(0.0f),
        m_rootCatchUp(other.m_rootCatchUp),
        m_blendTimeTrunk(other.m_blendTimeTrunk),
        m_livePlaying(false)
    {
        /// @note What is kept for a node goes by its address, and another node may have had this one: an arms' search would go on over the body's database.
        ForgetNode(this);
        {
            BlendTable&      table = Blends();
            std::scoped_lock lock(table.lock);
            table.slots.erase(this);
        }
        m_children  = other.m_children;
        m_channels  = other.m_channels;
        m_profiles  = other.m_profiles;
        m_databases = other.m_databases;
        for (int i = 0; i < m_children.getSize(); i++)
            if (m_children[i].m_generator) m_children[i].m_generator->addReference();
    }

    PoseSearchGenerator::~PoseSearchGenerator()
    {
        for (int i = 0; i < m_children.getSize(); i++)
            if (m_children[i].m_generator) m_children[i].m_generator->removeReference();
    }

    const ::hkClass* PoseSearchGenerator::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kClassName));
        return cls;
    }

    namespace {

        /// @brief Every node's activations, deactivations and reactivation resets, for Tracy's counters.
        std::atomic<std::uint64_t> g_activates{ 0 }, g_deactivates{ 0 }, g_blendResets{ 0 };

        const char* Whose(const ::hkbContext& context)
        {
            const std::optional<bool> player = IsPlayerCharacter(context.m_character);
            return !player ? "unknown" : *player ? "player" : "npc";
        }

        const char* NameOf(const ::hkbNode& node) { return node.m_name.cString() ? node.m_name.cString() : ""; }

        double Seconds() { return std::chrono::duration<double>(Clock::now().time_since_epoch()).count(); }

        /// @brief The arm bones traced, by their exact names in the skeleton.
        constexpr const char* kArmBones[2] = { "NPC R UpperArm [RUar]", "NPC R Forearm [RLar]" };
        /// @note Tracy keys a plot by its name's address: one literal per plot.
        constexpr const char* kArmLiveDot[2]   = { "MM RUpperArm live dot", "MM RForearm live dot" };
        constexpr const char* kArmLiveDeg[2]   = { "MM RUpperArm live deg", "MM RForearm live deg" };
        constexpr const char* kArmShownDot[2]  = { "MM RUpperArm shown dot", "MM RForearm shown dot" };
        constexpr const char* kArmShownDeg[2]  = { "MM RUpperArm shown deg", "MM RForearm shown deg" };

        /// @return the 4D dot of `a` and `b`, normalized; negative = the other hemisphere (q vs -q)
        float QuatDot(const loco::Quat& a, const loco::Quat& b)
        {
            const float n = std::sqrt((a.x * a.x + a.y * a.y + a.z * a.z + a.w * a.w) * (b.x * b.x + b.y * b.y + b.z * b.z + b.w * b.w));
            return n > 0.0f ? (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w) / n : 0.0f;
        }

        /// @return the rotation between two unit quaternions of dot `dot`, in degrees, whichever hemisphere each is on
        float QuatDegrees(float dot) { return 2.0f * std::acos((std::min)(1.0f, std::fabs(dot))) * (180.0f / std::numbers::pi_v<float>); }

        /// @brief Finds the arm bones in `context`'s animation skeleton when it is not the one last resolved.
        void ResolveArm(BlendSlot::ArmWatch& arm, const ::hkbContext& context, int bones)
        {
            const ::hkbCharacterSetup* setup    = context.m_character ? context.m_character->m_setup.val() : nullptr;
            const ::hkaSkeleton*       skeleton = setup ? setup->m_animationSkeleton.val() : nullptr;
            if (skeleton == arm.skeleton) return;
            arm          = {};
            arm.skeleton = skeleton;
            if (!skeleton) return;
            for (int b = 0; b < skeleton->m_bones.getSize(); ++b)
                if (const char* name = skeleton->m_bones[b].m_name.cString())
                    for (int k = 0; k < 2; ++k)
                        if (std::strcmp(name, kArmBones[k]) == 0) arm.bone[k] = b;
            CB_MESSAGE("MM arm watch: '{}' bone {}, '{}' bone {} (skeleton {} bones, pose {})", kArmBones[0], arm.bone[0], kArmBones[1],
                       arm.bone[1], skeleton->m_bones.getSize(), bones);
        }

        /// @brief The blend's per-bone time shares for `context`'s animation skeleton, when it is not the one last resolved:
        ///        the bones `node`'s feature channels are bound to (their character properties, as this character states
        ///        them) and every bone up their parent chains in loco::kChainShare of the time, the root bone at once, the
        ///        rest in all of it (loco::FeatureChains, loco::ChainShares).
        /// @note  Without a description (no template) it falls back to GASP Mover's FastFeet_InstantRoot.
        void ResolveProfile(BlendSlot& slot, const ::hkbContext& context, const PoseSearchGenerator& node)
        {
            const ::hkbCharacterSetup* setup    = context.m_character ? context.m_character->m_setup.val() : nullptr;
            const ::hkaSkeleton*       skeleton = setup ? setup->m_animationSkeleton.val() : nullptr;
            if (skeleton == slot.profileSkeleton) return;
            slot.profileSkeleton     = skeleton;
            std::vector<float>& scale = slot.blend.timeScale;
            scale.clear();
            if (!skeleton) return;
            if (const std::optional<NodeDescription> desc = node.Describe(context); desc && !desc->rig.bones.empty()) {
                std::vector<std::string> names;
                std::vector<int>         parents;
                for (const auto& b : desc->rig.bones) names.push_back(b.name), parents.push_back(b.parent);
                const std::vector<loco::BlendChain> chains = loco::FeatureChains(desc->spec);
                scale = loco::ChainShares(names, parents, chains, desc->spec.rootBone);
                static std::atomic<int> logs{ 0 };
                if (logs.fetch_add(1, std::memory_order_relaxed) < kMaxSlotLogs) {
                    std::string fast;
                    for (std::size_t b = 0; b < names.size() && b < scale.size(); ++b)
                        if (scale[b] < 1.0f) fast += std::format("{}'{}' {:.1f}", fast.empty() ? "" : ", ", names[b], scale[b]);
                    LOG_INFO("motion matching: blend chains for hkbCharacter {} ({} bones): {}", static_cast<const void*>(context.m_character),
                             names.size(), fast);
                }
                return;
            }
            const loco::BlendProfile& profile = loco::FastFeetInstantRoot();
            scale.reserve(static_cast<std::size_t>(skeleton->m_bones.getSize()));
            for (int b = 0; b < skeleton->m_bones.getSize(); ++b) {
                const char* name = skeleton->m_bones[b].m_name.cString();
                scale.push_back(loco::BoneTimeScale(profile, name ? name : ""));
            }
        }

        /// @brief Plots each arm bone's rotation against the last traced output's, live (the child's) and shown (blended).
        void PlotArm(BlendSlot::ArmWatch& arm, const loco::Quat (&live)[2], const loco::Bone* shown, int bones)
        {
            for (int k = 0; k < 2; ++k) {
                const int i = arm.bone[k];
                if (i < 0 || i >= bones) continue;
                if (arm.have) {
                    const float liveDot  = QuatDot(arm.live[k], live[k]);
                    const float shownDot = QuatDot(arm.shown[k], shown[i].q);
                    CB_PLOT(kArmLiveDot[k], liveDot);
                    CB_PLOT(kArmLiveDeg[k], QuatDegrees(liveDot));
                    CB_PLOT(kArmShownDot[k], shownDot);
                    CB_PLOT(kArmShownDeg[k], QuatDegrees(shownDot));
                }
                arm.live[k]  = live[k];
                arm.shown[k] = shown[i].q;
            }
            arm.have = true;
        }

        /// @return settings.ini [Character] bPoseSearchKeepChildrenActive (default true): every child stays active.
        /// @note  Skyrim's graph ignores a child's m_skipGenerate except to zero its timestep (FUN_140ab6ad0): every
        ///        active child is still updated, synced and generated each frame, so all of them cost a full sample.
        bool KeepAllChildren()
        {
            static const bool keep = [] {
                const std::string v    = core::debug::Value("Character", "bPoseSearchKeepChildrenActive");
                const bool        keep = !(v == "false" || v == "0");
                LOG_INFO("pose search: {} ([Character] bPoseSearchKeepChildrenActive)", keep ? "every child stays active" : "only the playing child is active");
                return keep;
            }();
            return keep;
        }

        /// @return settings.ini [Character] bMMCrossfade (default true): a switch crossfades the outgoing child's live pose
        ///         into the new one with Havok's blender math (SmoothBlend, CrossfadeBone). False = the dead blend.
        /// @note  For debugging: arm flashes and pops were suspected of the dead blend; the crossfade is the stock reference.
        bool Crossfade()
        {
            static const bool on = [] {
                const std::string v  = core::debug::Value("Character", "bMMCrossfade");
                const bool        on = !(v == "false" || v == "0");
                LOG_INFO("pose search: switches {} ([Character] bMMCrossfade)", on ? "crossfade (Havok's blend)" : "dead blend");
                return on;
            }();
            return on;
        }

        /// @return settings.ini [Character] bPoseSearchPinAnimations (default true): with only the playing child active,
        ///         the node holds every child's animation loaded itself. False = the stock selector's streaming, for A/B.
        bool PinAnimations()
        {
            static const bool pin = [] {
                const std::string v   = core::debug::Value("Character", "bPoseSearchPinAnimations");
                const bool        pin = !(v == "false" || v == "0");
                if (!KeepAllChildren())
                    LOG_INFO("pose search: {} ([Character] bPoseSearchPinAnimations)",
                             pin ? "the node keeps its children's animations loaded" : "a switch streams its clip's animation in");
                return pin;
            }();
            return pin;
        }

        /// @brief Calls `fn` with every clip generator at or under `node`: as authored, or those playing in the character's clones (`active`).
        /// @note  A child of the search is mostly a clip itself; a live one holds its own somewhere below.
        template <class Fn>
        void EachClip(const ::hkbContext& context, ::hkbNode* node, bool active, Fn&& fn, int depth = 0)
        {
            constexpr int kDeepest = 16;
            if (!node || depth > kDeepest) return;
            if (active)
                if (::hkbNode* clone = context.m_character->m_behaviorGraph->getNodeClone(node)) node = clone;
            if (node->getClassType() == &::hkbClipGenerator::staticClass()) return fn(static_cast<::hkbClipGenerator*>(node));
            ::hkArray<::hkbNode::ChildInfo> children;
            ::hkbNode::ChildrenInfo         info(children);
            node->getChildren(::hkbNode::FLAG_GENERATORS_ONLY | (active ? ::hkbNode::FLAG_ACTIVE_ONLY : 0), info);
            for (int i = 0; i < children.getSize(); ++i) EachClip(context, children[i].m_node, active, fn, depth + 1);
        }

        /// @brief Asks the loader for every index of `slot` this clone does not hold yet; each that is loaded now takes
        ///        one reference.
        /// @note  loadAnimation returns false while the file streams in and takes no reference then, so it is asked again
        ///        on a later update; once true it is never asked again before Unpin, or the binder would count it twice.
        void PumpPins(const ::hkbContext& context, PinSlot& slot)
        {
            ::IAnimationClipLoader* loader = ::g_animationClipLoader;
            if (!loader || slot.pending == 0) return;
            int pending = 0;
            for (std::size_t i = 0; i < slot.indices.size(); ++i) {
                if (slot.loaded[i]) continue;
                if (loader->loadAnimation(context, slot.indices[i])) slot.loaded[i] = 1;
                else ++pending;
            }
            if (pending == 0 && slot.pending > 0 && IsPlayerCharacter(context.m_character).value_or(false))
                LOG_INFO("pose search: {} animation(s) pinned for the player in {:.2f} s", slot.indices.size(),
                         std::chrono::duration<double>(Clock::now() - slot.since).count());
            /// @note A pin still out after 10 s is named once: a clip that never loads kept the pins from completing.
            if (pending > 0 && !slot.named && std::chrono::duration<double>(Clock::now() - slot.since).count() >= 10.0) {
                slot.named = true;
                std::string which;
                int         listed = 0;
                for (std::size_t i = 0; i < slot.indices.size() && listed < 8; ++i)
                    if (!slot.loaded[i]) which += std::format("{}{} ({})", listed++ ? ", " : "", slot.indices[i], slot.names[i]);
                LOG_WARN("pose search: {} of {} animation(s) still not loaded 10 s after the node pinned them: {}", pending,
                         slot.indices.size(), which);
            }
            slot.pending = pending;
        }

        /// @brief Pins every child's animation for `node`'s character (activate).
        void Pin(const ::hkbContext& context, const PoseSearchGenerator& node)
        {
            if (KeepAllChildren() || !PinAnimations()) return;
            PinSlot slot;
            int     skipped = 0;
            std::vector<::hkbClipGenerator*> clips;
            for (int i = 0; i < node.m_children.getSize(); ++i) EachClip(context, node.m_children[i].m_generator, false, [&](::hkbClipGenerator* clip) { clips.push_back(clip); });
            for (::hkbClipGenerator* clip : clips) {
                const std::int64_t index = widen::BindingIndex(clip);
                /// @note -1 = unrostered (LoadClips attached the clip's own control); past 16 bits the loader's slot
                ///       cannot name it.
                if (index < 0 || index > std::numeric_limits<std::int16_t>::max()) {
                    skipped += index >= 0;
                    continue;
                }
                slot.indices.push_back(static_cast<std::int16_t>(index));
            }
            std::sort(slot.indices.begin(), slot.indices.end());
            slot.indices.erase(std::unique(slot.indices.begin(), slot.indices.end()), slot.indices.end());
            slot.loaded.assign(slot.indices.size(), 0);
            slot.names.assign(slot.indices.size(), std::string());
            for (::hkbClipGenerator* clip : clips) {
                const auto at   = std::lower_bound(slot.indices.begin(), slot.indices.end(), static_cast<std::int16_t>(widen::BindingIndex(clip)));
                if (at != slot.indices.end() && *at == widen::BindingIndex(clip) && clip->m_animationName.cString())
                    slot.names[static_cast<std::size_t>(at - slot.indices.begin())] = clip->m_animationName.cString();
            }
            /// @note The children's animations are also held resident for the session (widen::HoldResident): the pins
            ///       below are this clone's bindings, released on deactivation; the hold keeps the files loaded under
            ///       them, so the next activation (or another character's) binds at once.
            {
                std::vector<std::int64_t> wide(slot.indices.begin(), slot.indices.end());
                if (const std::size_t added = widen::HoldResident(context, wide.data(), wide.size()); added > 0)
                    LOG_INFO("pose search: {} animation(s) handed to the session's resident hold", added);
            }
            slot.pending = static_cast<int>(slot.indices.size());
            slot.since   = Clock::now();
            if (skipped > 0) {
                static std::atomic_bool warned{ false };
                if (!warned.exchange(true))
                    LOG_WARN("pose search: {} child clip(s) have a binding index past 16 bits and are not pinned", skipped);
            }
            PumpPins(context, slot);
            PinTable&        table = Pins();
            std::scoped_lock lock(table.lock);
            /// @note An activation without a deactivation since (never seen) would leave the old references held twice.
            if (const auto it = table.slots.find(&node); it != table.slots.end() && !it->second.indices.empty())
                LOG_WARN("motion matching: node {} pinned again before it unpinned", static_cast<const void*>(&node));
            table.slots[&node] = std::move(slot);
        }

        /// @brief Asks again for the indices still streaming in (update).
        void PumpPins(const ::hkbContext& context, const PoseSearchGenerator& node)
        {
            widen::PumpResident();
            PinTable&        table = Pins();
            std::scoped_lock lock(table.lock);
            if (const auto it = table.slots.find(&node); it != table.slots.end()) PumpPins(context, it->second);
        }

        /// @brief Releases every reference `node` holds (deactivate).
        void Unpin(const ::hkbContext& context, const PoseSearchGenerator& node)
        {
            PinSlot slot;
            {
                PinTable&        table = Pins();
                std::scoped_lock lock(table.lock);
                const auto       it = table.slots.find(&node);
                if (it == table.slots.end()) return;
                slot = std::move(it->second);
                table.slots.erase(it);
            }
            ::IAnimationClipLoader* loader = ::g_animationClipLoader;
            if (!loader) return;
            for (std::size_t i = 0; i < slot.indices.size(); ++i)
                if (slot.loaded[i]) loader->unloadAnimation(context, slot.indices[i]);
        }

    }  // namespace

    /// @note A parent activates before its children, and each child copies its bindings as it does: what the first search
    ///       writes here reaches the child that first plays.
    void PoseSearchGenerator::activate(const ::hkbContext& context)
    {
        CB_HITCH("PoseSearchGenerator::activate");
        CB_ZONE(zone, "MM activate");
        int lastShown = -1;
        {
            BlendTable&      table = Blends();
            std::scoped_lock lock(table.lock);
            if (const auto it = table.slots.find(this); it != table.slots.end()) {
                it->second.activated = true;
                lastShown            = it->second.blend.child;
            }
        }
        const std::uint64_t activation = g_activates.fetch_add(1, std::memory_order_relaxed) + 1;
        CountLoad(LoadCounter::PoseSearchActivates);
        CB_PLOT("MM activate", activation);
        m_currentIndex = computeCurrentIndex();
        const int selected = m_currentIndex;
        /// @note A node with no children (a unit written before the schema keyed its rows `children:`, whose rows the
        ///       reader cannot see) plays nothing and searches nothing: every path below indexes a child.
        if (m_children.isEmpty()) {
            static std::atomic_bool warned{ false };
            if (!warned.exchange(true))
                LOG_ERROR("motion matching: '{}' has no children - it plays nothing (a stale bundle?)",
                          m_name.cString() ? m_name.cString() : "");
            return;
        }
        if (const int next = RunMatcher(context, *this, 0.0f, true); next >= 0 && next < m_children.getSize()) m_currentIndex = next;
        Pin(context, *this);
        CB_MESSAGE("MM activate '{}' node {} ({}) - {} children, selected {} -> child {} (matcher at dt 0), last output child {}, #{} at {:.3f} s",
                   NameOf(*this), static_cast<const void*>(this), Whose(context), m_children.getSize(), selected, m_currentIndex, lastShown,
                   activation, Seconds());
    }

    void PoseSearchGenerator::deactivate(const ::hkbContext& context)
    {
        CB_ZONE(zone, "MM deactivate");
        const std::uint64_t deactivation = g_deactivates.fetch_add(1, std::memory_order_relaxed) + 1;
        CountLoad(LoadCounter::PoseSearchDeactivates);
        CB_PLOT("MM deactivate", deactivation);
        CB_MESSAGE("MM deactivate '{}' node {} ({}) - {} children, playing child {}, #{} at {:.3f} s", NameOf(*this),
                   static_cast<const void*>(this), Whose(context), m_children.getSize(), m_currentIndex, deactivation, Seconds());
        Unpin(context, *this);
        hkbGenerator::deactivate(context);
    }

    void PoseSearchGenerator::update(const ::hkbContext& context, ::hkReal timestep)
    {
        CB_HITCH("PoseSearchGenerator::update");
        CB_ZONE(zone, "MM update");
        bool refreshChildren = false;
        if (timestep > 0.0f) {
            BlendTable& table = Blends();
            std::scoped_lock lock(table.lock);
            if (const auto it = table.slots.find(this); it != table.slots.end()) {
                it->second.blend.dt = timestep;
                it->second.trunkDt  = timestep;
                /// @note A live fade ends: the child faded from goes back to frozen (getChildren).
                if (BlendSlot::Fade& f = it->second.fade; f.time > 0.0f && (f.t += timestep) >= f.time) {
                    refreshChildren = f.from >= 0;
                    f               = BlendSlot::Fade{};
                }
            }
        }
        if (m_children.isEmpty()) return;
        PumpPins(context, *this);
        const int previous = m_currentIndex;
        if (const int next = RunMatcher(context, *this, timestep, false); next >= 0 && next < m_children.getSize()) m_currentIndex = next;
        const bool switched = previous != m_currentIndex && m_children[previous].m_generator != m_children[m_currentIndex].m_generator;
        /// @note The crossfade starts as the matcher switches: the child it leaves keeps generating, live, until the fade
        ///       ends (getChildren reports it playing), and the output blends it into the new one (crossFade).
        if (Crossfade() && previous != m_currentIndex) {
            BlendTable&      table = Blends();
            std::scoped_lock lock(table.lock);
            BlendSlot&       slot = table.slots[this];
            BlendSlot::Fade  f;
            f.time = slot.blendTime >= 0.0f ? slot.blendTime : SituationBlendTime(*this, false, false, 0.0f);
            if (switched && KeepAllChildren()) f.from = previous;
            else f.frozen = slot.shown;
            slot.fade = f.time > 0.0f ? std::move(f) : BlendSlot::Fade{};
            slot.trunk.Begin(slot.trunkTime);
        }
        if (switched || refreshChildren) {
            ::hkbBehaviorGraph* rootBehavior = context.m_character->m_behaviorGraph;
            rootBehavior->m_updateActiveNodes  = true;
        }
    }

    void PoseSearchGenerator::BlendNext(float blendTime, bool jump, float trunkTime)
    {
        BlendTable&      table = Blends();
        std::scoped_lock lock(table.lock);
        if (const auto it = table.slots.find(this); it != table.slots.end()) {
            it->second.blendTime = blendTime;
            it->second.trunkTime = trunkTime;
            if (jump) it->second.jumpPending = true;
        }
    }

    float SituationBlendTime(const PoseSearchGenerator& node, bool airborne, bool justLanded, float vz)
    {
        const float t = airborne ? (vz > kJumpRise ? node.m_blendTimeJump : node.m_blendTimeAir) : justLanded ? node.m_blendTimeLand : node.m_blendTimeGround;
        return std::isfinite(t) ? std::clamp(t, 0.0f, 1.0f) : 0.2f;
    }

    void PoseSearchGenerator::PlayPick(const ::hkbContext& context, int index, const loco::Clip& known, const loco::ClipPlay& play)
    {
        if (index < 0 || index >= m_children.getSize()) return;
        ::hkbGenerator* child = m_children[index].m_generator;
        if (!child || child->getClassType() != &::hkbClipGenerator::staticClass()) return;
        auto* clip = static_cast<::hkbClipGenerator*>(context.m_character->m_behaviorGraph->getOrCreateNodeClone(child));
        if (!clip) return;
        clip->m_playbackSpeed = std::isfinite(play.speed) ? (std::max)(play.speed, 0.0f) : 1.0f;
        clip->m_startTime     = static_cast<::hkReal>(play.time) - clip->m_cropStartAmountLocalTime;
        if (!play.start) return;
        const bool loops = known.loopPeriod > 0.0;
        clip->m_mode     = loops ? ::hkbClipGenerator::MODE_LOOPING : ::hkbClipGenerator::MODE_SINGLE_PLAY;
        clip->m_flags    = static_cast<::hkInt8>(clip->m_flags | ::hkbClipGenerator::FLAG_IGNORE_MOTION);
        /// @note A loop goes round at its measured period, which may end before its animation does: the rest is cropped.
        if (loops) clip->m_cropEndAmountLocalTime = static_cast<::hkReal>((std::max)(known.duration - known.loopPeriod, 0.0));
        clip->m_ignoreStartTime  = false;
        clip->m_pingPongBackward = false;
        clip->m_atEnd            = false;
        clip->m_localTime        = static_cast<::hkReal>(play.time);
        if (::hkaDefaultAnimationControl* control = clip->m_animationControl) {
            control->setCropStartAmountLocalTime(clip->m_cropStartAmountLocalTime);
            control->setCropEndAmountLocalTime(clip->m_cropEndAmountLocalTime);
            control->setLocalTime(clip->m_localTime);
        }
    }

    std::optional<double> PoseSearchGenerator::PlayedTo(const ::hkbContext& context, int index) const
    {
        if (index < 0 || index >= m_children.getSize()) return std::nullopt;
        ::hkbGenerator* child = m_children[index].m_generator;
        if (!child || child->getClassType() != &::hkbClipGenerator::staticClass()) return std::nullopt;
        const auto* clip = static_cast<const ::hkbClipGenerator*>(context.m_character->m_behaviorGraph->getNodeClone(child));
        if (!clip || clip->m_mode == ::hkbClipGenerator::MODE_USER_CONTROLLED || !clip->m_animationControl) return std::nullopt;
        const ::hkaAnimationBinding* binding = clip->m_animationControl->getAnimationBinding();
        if (!binding || !binding->m_animation) return std::nullopt;
        return static_cast<double>(clip->m_localTime);
    }

    std::vector<std::string> PoseSearchGenerator::EventsBetween(const ::hkbContext& context, int index, double from, double to) const
    {
        std::vector<std::string> out;
        if (index < 0 || index >= m_children.getSize()) return out;
        ::hkbGenerator* child = m_children[index].m_generator;
        if (!child || child->getClassType() != &::hkbClipGenerator::staticClass()) return out;
        const auto* clip = static_cast<const ::hkbClipGenerator*>(context.m_character->m_behaviorGraph->getNodeClone(child));
        /// @note The ids are the clip's own behavior's: the node's, which is the one updating.
        const ::hkbBehaviorGraphData*       data  = context.m_behavior ? context.m_behavior->m_data.val() : nullptr;
        const ::hkbBehaviorGraphStringData* names = data ? data->m_stringData.val() : nullptr;
        if (!clip || !clip->m_triggers || !names) return out;
        for (int i = 0; i < clip->m_triggers->m_triggers.getSize(); ++i) {
            const ::hkbClipTrigger& t = clip->m_triggers->m_triggers[i];
            const int               id = t.m_event.getId();
            if (t.m_relativeToEndOfClip || t.m_localTime <= from || t.m_localTime > to || id < 0 || id >= names->m_eventNames.getSize()) continue;
            if (const char* n = names->m_eventNames[id].cString()) out.emplace_back(n);
        }
        return out;
    }

    float PoseSearchGenerator::LiveLeft(const ::hkbContext& context, int index) const
    {
        constexpr float kForEver = std::numeric_limits<float>::infinity();
        if (index < 0 || index >= m_children.getSize()) return kForEver;
        float left = -1.0f;
        EachClip(context, m_children[index].m_generator, true, [&](const ::hkbClipGenerator* clip) {
            const float speed = clip->m_playbackSpeed;
            if (clip->m_userData != 0xc || !clip->m_animationControl || clip->m_mode != ::hkbClipGenerator::MODE_SINGLE_PLAY || speed <= 0.0f) left = kForEver;
            else left = (std::max)(left, clip->m_atEnd ? 0.0f : (clip->computeUsableDuration() - (clip->m_localTime - clip->m_cropStartAmountLocalTime)) / speed);
        });
        return left < 0.0f ? kForEver : left;
    }

    void PoseSearchGenerator::PublishLive(const ::hkbContext& context, const NodeBinds& binds, bool playing)
    {
        if (static_cast<bool>(m_livePlaying) == playing) return;
        m_livePlaying = playing;
        if (RE::Actor* actor = platform::game::ActorOf(context.m_character); actor && !binds.livePlaying.empty()) SetGraphBool(actor, binds.livePlaying, playing);
    }

    void PoseSearchGenerator::Publish(const ::hkbContext& context, const NodeBinds& binds, int clip, float time, float cost)
    {
        m_selectedIndex  = clip;
        m_selectedTime   = time;
        m_selectedCost   = cost;
        m_blendRemaining = BlendRemaining();
        /// @note CB's class registration states no output role, so Havok copies no member back: the node writes each
        ///       output-bound variable itself.
        RE::Actor* actor = platform::game::ActorOf(context.m_character);
        if (!actor) return;
        if (!binds.selectedIndex.empty()) SetGraphInt(actor, binds.selectedIndex, clip);
        if (!binds.selectedTime.empty()) SetGraphFloat(actor, binds.selectedTime, time);
        if (!binds.selectedCost.empty()) SetGraphFloat(actor, binds.selectedCost, cost);
        if (!binds.blendRemaining.empty()) SetGraphFloat(actor, binds.blendRemaining, m_blendRemaining);
    }

    namespace {

        /// @brief "<array>:<i>/<rest>" -> i and rest; false for any other path.
        bool IndexedPath(std::string_view path, std::string_view array, int& index, std::string_view& rest)
        {
            if (!path.starts_with(array) || path.size() <= array.size() || path[array.size()] != ':') return false;
            path.remove_prefix(array.size() + 1);
            const auto slash = path.find('/');
            if (slash == std::string_view::npos) return false;
            const auto r = std::from_chars(path.data(), path.data() + slash, index);
            if (r.ec != std::errc{} || index < 0) return false;
            rest = path.substr(slash + 1);
            return true;
        }

        /// @brief The bones of an hkbBoneIndexArray by name, through `rig`.
        /// @note  Identified by its vtable: the exe's hkbBoneIndexArray::getClassType returns null (AE 1.6.1170), so a
        ///        class-name test rejected every bone set, and the node's database key never matched the warm-up's.
        std::vector<std::string> BoneNames(const ::hkReferencedObject* set, const anim::Rig& rig)
        {
            std::vector<std::string> out;
            static const std::uintptr_t vtable = RE::VTABLE_hkbBoneIndexArray[0].address();
            if (!set || *reinterpret_cast<const std::uintptr_t*>(set) != vtable) return out;
            const auto& indices = static_cast<const ::hkbBoneIndexArray*>(set)->m_boneIndices;
            for (int i = 0; i < indices.getSize(); ++i)
                if (indices[i] >= 0 && static_cast<std::size_t>(indices[i]) < rig.bones.size()) out.push_back(rig.bones[static_cast<std::size_t>(indices[i])].name);
            return out;
        }

        /// @brief Member `member`'s bones: its bound character property's set for this character, else the inline one.
        std::vector<std::string> BoneSet(const ::hkbContext& context, const ::hkbBindable& bindable, std::string_view member,
                                         const ::hkReferencedObject* inlineSet, const anim::Rig& rig)
        {
            if (const ::hkReferencedObject* bound = BoundCharacterProperty(context, bindable, member)) return BoneNames(bound, rig);
            return BoneNames(inlineSet, rig);
        }

    }  // namespace

    std::optional<NodeDescription> PoseSearchGenerator::Describe(const ::hkbContext& context) const
    {
        const PoseSearchGenerator* from = this;
        if (m_cloneState == CLONE_STATE_CLONE) {
            from = static_cast<const PoseSearchGenerator*>(context.m_character->m_behaviorGraph->getNodeTemplate(this));
            if (!from) return std::nullopt;
        }
        const auto text = [](const char* s) { return s ? std::string(s) : std::string(); };
        const auto name = [&](const ::hkStringPtr& s) { return text(s.cString()); };
        NodeDescription     desc;
        loco::DatabaseSpec& spec = desc.spec;
        /// @note The rig the clips are measured through: the character's own animation skeleton, as loaded.
        if (const ::hkbCharacterSetup* setup = context.m_character ? context.m_character->m_setup.val() : nullptr)
            if (const ::hkaSkeleton* skeleton = setup->m_animationSkeleton.val())
                for (int b = 0; b < skeleton->m_bones.getSize(); ++b) {
                    anim::Rig::Bone bone;
                    bone.name   = name(skeleton->m_bones[b].m_name);
                    bone.parent = b < skeleton->m_parentIndices.getSize() ? skeleton->m_parentIndices[b] : -1;
                    if (b < skeleton->m_referencePose.getSize()) {
                        const ::hkQsTransform& t = skeleton->m_referencePose[b];
                        bone.translation         = { t.m_translation(0), t.m_translation(1), t.m_translation(2) };
                        bone.rotation            = { t.m_rotation.m_vec(0), t.m_rotation.m_vec(1), t.m_rotation.m_vec(2), t.m_rotation.m_vec(3) };
                    }
                    desc.rig.bones.push_back(std::move(bone));
                }
        for (int d = 0; d < from->m_databases.getSize(); ++d) {
            const PoseSearchDatabase& db = from->m_databases[d];
            loco::SpecDatabase        out;
            out.name                   = name(db.m_name);
            out.profile                = name(db.m_profile);
            out.blendProfile           = name(db.m_blendProfile);
            out.profileBlend           = db.m_profileBlend;
            out.baseCostBias           = name(db.m_baseCostBias);
            out.continuingPoseCostBias = name(db.m_continuingPoseCostBias);
            out.loopingCostBias        = name(db.m_loopingCostBias);
            out.standingCandidate      = name(db.m_standingCandidate);
            out.movingCandidate        = name(db.m_movingCandidate);
            out.phase                  = name(db.m_phase);
            out.endEvent               = name(db.m_endEvent);
            for (int t = 0; t < db.m_tags.getSize(); ++t)
                if (const std::string tag = name(db.m_tags[t]); tag == "Pivots") out.pivots = true;
                else if (tag == "Stops") out.stops = true;
                else if (tag == "TurnInPlace") out.rootTurns = true;
                else if (tag == "Traversal") out.traversal = desc.traversal = true;
                else if (tag == "Part") out.part = desc.part = true;
            spec.databases.push_back(std::move(out));
        }
        for (int i = 0; i < from->m_children.getSize(); ++i) {
            const PoseSearchChild& row = from->m_children[i];
            loco::SpecChild        out;
            const ::hkClass*       cls = row.m_generator ? row.m_generator->getClassType() : nullptr;
            if (cls && std::strcmp(cls->getName(), "hkbClipGenerator") == 0) {
                const auto* clip = static_cast<const ::hkbClipGenerator*>(row.m_generator);
                out.clip         = name(clip->m_animationName);
                out.cropStart    = clip->m_cropStartAmountLocalTime;
                out.cropEnd      = clip->m_cropEndAmountLocalTime;
                out.loops        = clip->m_mode == ::hkbClipGenerator::MODE_LOOPING;
            }
            out.live       = cls && out.clip.empty();
            out.database   = text(row.m_database);
            out.entryStart = row.m_entryStart;
            out.entryEnd   = row.m_entryEnd;
            out.flags      = static_cast<std::uint8_t>(row.m_disableReselection ? loco::kFlagDisableReselection : 0);
            spec.children.push_back(std::move(out));
        }

        /// @note The bone sets and the chooser as this character states them: a bound one is its property's value.
        if (const auto root = BoneSet(context, *from, "rootBone", from->m_rootBone, desc.rig); !root.empty()) spec.rootBone = root.front();
        for (int c = 0; c < from->m_channels.getSize(); ++c) {
            const PoseSearchChannel* channel = from->m_channels[c];
            loco::SpecChannel        out;
            if (channel) {
                out.name  = name(channel->m_name);
                out.kind  = static_cast<loco::ChannelKind>(std::clamp<int>(channel->m_kind, 0, static_cast<int>(loco::ChannelKind::Contact)));
                out.axis  = channel->m_axis;
                out.carry = std::isfinite(channel->m_carry) ? channel->m_carry : 0.0f;
                out.curve = name(channel->m_curve);
                out.bones = BoneSet(context, *channel, "bones", channel->m_bones, desc.rig);
                if (const auto origin = BoneSet(context, *channel, "origin", channel->m_origin, desc.rig); !origin.empty()) out.origin = origin.front();
                for (int k = 0; k < channel->m_samples.getSize(); ++k) out.times.push_back(channel->m_samples[k].m_time);
                ForEachVariableBinding(context, *channel, [&](std::string_view path, const std::string& variable) {
                    int              k = 0;
                    std::string_view part;
                    if (IndexedPath(path, "samples", k, part) && k < channel->m_samples.getSize() && (part == "pose" || part == "motion"))
                        desc.binds.samples.push_back({ c, k, part == "pose", variable, channel->m_samples[k].m_time });
                    else if (path == "source") desc.binds.sources.push_back({ c, variable });
                    else if (path == "query" && out.kind == loco::ChannelKind::Contact) desc.binds.contacts.push_back({ c, variable });
                    else if (path == "query" && out.kind == loco::ChannelKind::Curve) desc.binds.curves.push_back({ c, variable });
                });
            }
            spec.channels.push_back(std::move(out));
        }
        desc.binds.weights.resize(static_cast<std::size_t>(from->m_profiles.getSize()));
        for (int p = 0; p < from->m_profiles.getSize(); ++p) {
            const PoseSearchProfile* profile = from->m_profiles[p];
            loco::SpecProfile        out;
            if (profile) {
                out.name = name(profile->m_name);
                for (int w = 0; w < profile->m_weights.getSize(); ++w) {
                    const PoseSearchWeight& weight = profile->m_weights[w];
                    out.weights.push_back({ name(weight.m_channel), weight.m_element, weight.m_part, weight.m_weight });
                }
                auto& bound = desc.binds.weights[static_cast<std::size_t>(p)];
                bound.resize(out.weights.size());
                ForEachVariableBinding(context, *profile, [&](std::string_view path, const std::string& variable) {
                    int              w = 0;
                    std::string_view part;
                    if (IndexedPath(path, "weights", w, part) && part == "weight" && static_cast<std::size_t>(w) < bound.size()) bound[w] = variable;
                });
            }
            spec.profiles.push_back(std::move(out));
        }
        desc.binds.blends.resize(spec.databases.size());
        ForEachVariableBinding(context, *from, [&](std::string_view path, const std::string& variable) {
            int              d = 0;
            std::string_view part;
            if (IndexedPath(path, "databases", d, part) && part == "profileBlend" && static_cast<std::size_t>(d) < desc.binds.blends.size())
                desc.binds.blends[d] = variable;
            else if (path == "speed") desc.speedBound = true;
            else if (path == "selectedIndex") desc.binds.selectedIndex = variable;
            else if (path == "selectedTime") desc.binds.selectedTime = variable;
            else if (path == "selectedCost") desc.binds.selectedCost = variable;
            else if (path == "blendRemaining") desc.binds.blendRemaining = variable;
            else if (path == "livePlaying") desc.binds.livePlaying = variable;
        });

        desc.chooser = from->m_chooser;
        if (const ::hkReferencedObject* bound = BoundCharacterProperty(context, *from, "chooser")) {
            const ::hkClass* cls = bound->getClassType();
            if (cls && std::strcmp(cls->getName(), "CBPoseSearchChooser") == 0) desc.chooser = static_cast<const PoseSearchChooser*>(bound);
        }
        /// @note The rows' conditions are asked at runtime (hkbCondition::isTrue): the spec holds only their databases.
        if (const PoseSearchChooser* chooser = desc.chooser) {
            spec.haveChooser = true;
            for (int r = 0; r < chooser->m_rows.getSize(); ++r) {
                loco::SpecChooserRow out;
                for (int d = 0; d < chooser->m_rows[r].m_databases.getSize(); ++d) out.databases.push_back(name(chooser->m_rows[r].m_databases[d]));
                spec.rows.push_back(std::move(out));
            }
            for (int f = 0; f < chooser->m_fallback.getSize(); ++f) spec.fallback.push_back(name(chooser->m_fallback[f]));
        }
        return desc;
    }

    int PoseSearchGenerator::getMaxNumChildren(GetChildrenFlags flags)
    {
        return m_children.getSize();
    }

    /// @note A clip requests its animation on activate and releases it on deactivate, so the stock selector's one active
    ///       child made every switch stream a file in (the A-pose until it landed). Two answers:
    ///       - every child active (bPoseSearchKeepChildrenActive): a switch activates nothing. The playing child is reported
    ///         first, so it is activeChildrenOutput[0]; the rest ignore events, and their m_skipGenerate only freezes their
    ///         clock: Skyrim's graph still updates and generates them, a full sample each per frame.
    ///       - only the playing child active, the node holding every child's animation loaded (Pin): a switch activates a
    ///         clip whose animation is already bound.
    void PoseSearchGenerator::getChildren(GetChildrenFlags flags, ChildrenInfo& childrenInfo)
    {
        const int n = m_children.getSize();
        childrenInfo.m_childInfos.setSize(n);
        if (n == 0) return;
        if (!(flags & FLAG_ACTIVE_ONLY)) {
            for (int i = 0; i < n; i++) childrenInfo.m_childInfos[i].m_node = m_children[i].m_generator;
            return;
        }
        /// @note Bethesda's active-clip walkers (ActiveNodeVisitor_Walk: the root-motion sampler and the prospective-event
        ///       one) ask with FLAG_ACTIVE_ONLY | FLAG_GENERATORS_ONLY and visit every child returned at the parent's full
        ///       weight; the sampler then averages the clips' animation-data motion by weight. Reporting the warm children
        ///       there cut a dodge's travel to an eighth (2026-12-07). Havok's own active-node pass asks with
        ///       FLAG_ACTIVE_ONLY alone, so the warm children stay active.
        const bool walker = (flags & FLAG_GENERATORS_ONLY) != 0;
        if (!KeepAllChildren() || walker) {
            childrenInfo.m_childInfos.setSize(1);
            ChildInfo& ci     = childrenInfo.m_childInfos[0];
            ci.m_node         = m_children[m_currentIndex >= 0 && m_currentIndex < n ? m_currentIndex : 0].m_generator;
            ci.m_ignoreEvents = false;
            ci.m_reactivate   = false;
            ci.m_isActive     = false;
            ci.m_skipGenerate = false;
            return;
        }
        childrenInfo.m_anyIgnoreEvents = true;
        childrenInfo.m_anySkipGenerate = true;
        int fadeFrom = -1;
        if (Crossfade()) {
            BlendTable&      table = Blends();
            std::scoped_lock lock(table.lock);
            if (const auto it = table.slots.find(this); it != table.slots.end() && it->second.fade.time > 0.0f) fadeFrom = it->second.fade.from;
        }
        int        slot = 0;
        const auto put  = [&](int i, bool playing) {
            ChildInfo& ci     = childrenInfo.m_childInfos[slot++];
            ci.m_node         = m_children[i].m_generator;
            ci.m_ignoreEvents = !playing;
            ci.m_reactivate   = false;
            ci.m_isActive     = false;
            /// @note The child a crossfade leaves keeps its clock (its events stay ignored).
            ci.m_skipGenerate = !playing && i != fadeFrom;
        };
        put(m_currentIndex, true);
        for (int i = 0; i < n; i++)
            if (i != m_currentIndex) put(i, false);
    }

    bool PoseSearchGenerator::isValid(::hkStringPtr& errorString) const
    {
        const int n = m_children.getSize();
        if (n == 0) {
            errorString = "You must have at least one child generator.";
            return false;
        }
        for (int i = 0; i < n; i++) {
            if (m_children[i].m_generator == HK_NULL) {
                errorString = "At least one of the child generators is null.";
                return false;
            }
        }
        if (m_selectedIndex < 0 || m_selectedIndex >= n) {
            errorString = "The selected generator is out of range.";
            return false;
        }
        return true;
    }

    ::hkbNode* PoseSearchGenerator::cloneNode(::hkbBehaviorGraph& rootBehavior) const
    {
        return new PoseSearchGenerator(*this);
    }

    void PoseSearchGenerator::generate(const ::hkbContext& context, const ::hkbGeneratorOutput** activeChildrenOutput,
                                       ::hkbGeneratorOutput& output, ::hkReal timeOffset)
    {
        CB_HITCH("PoseSearchGenerator::generate");
        CB_ZONE(zone, "MM generate");
        if (&output != activeChildrenOutput[0]) ::hkbGeneratorOutputUtils::copyGeneratorOutput(*activeChildrenOutput[0], output);
        if (Crossfade()) crossFade(context, activeChildrenOutput, output);
        else deadBlend(context, output);
    }

    /// @note The crossfade on the playing child's pose: from the child the matcher left (generating live, at the position
    ///       getChildren reported it) or from the pose last shown (frozen), by Havok's smooth curve over the switch's
    ///       blend time. Only the pose blends; the other tracks are the playing child's.
    void PoseSearchGenerator::crossFade(const ::hkbContext& context, const ::hkbGeneratorOutput** activeChildrenOutput,
                                        ::hkbGeneratorOutput& output)
    {
        CB_ZONE(zone, "MM crossfade");
        using Out = ::hkbGeneratorOutput;
        if (!output.isValid(Out::TRACK_POSE)) return;
        const Out::TrackHeader& header = output.getTrackHeader(Out::TRACK_POSE);
        const int               bones  = header.m_numData;
        constexpr int           kPlain = Out::TRACK_FLAG_ADDITIVE_POSE | Out::TRACK_FLAG_PALETTE | Out::TRACK_FLAG_SPARSE;
        BlendTable&             table  = Blends();
        std::scoped_lock        lock(table.lock);
        BlendSlot&              slot   = table.slots[this];
        slot.used                      = Clock::now();
        if (std::exchange(slot.activated, false)) slot.fade = BlendSlot::Fade{}, slot.trunk.Forget();
        /// @note The playing clip's animation is not bound yet (the loader writes 0xC into its m_userData once it is): it
        ///       generates the reference pose, an A-pose for a frame or two. The pose last shown is held instead, into a
        ///       plain pose track with room for it.
        /// @note Measured: the clip's output is a full pose track then, not an empty one, so the track alone cannot tell.
        /// @warning m_children holds the templates; the loader writes the character's clone. Reading the template saw
        ///          "unbound" on every frame and froze the player in the first pose (2026-12-10). getNodeClone hands the
        ///          template back when it has no clone: a template is never read as unbound.
        const ::hkbGenerator* playing = m_currentIndex >= 0 && m_currentIndex < m_children.getSize() ? m_children[m_currentIndex].m_generator : nullptr;
        bool unbound = false;
        if (playing && context.m_character && context.m_character->m_behaviorGraph)
            EachClip(context, const_cast<::hkbGenerator*>(playing), true,
                     [&](const ::hkbClipGenerator* clip) { unbound |= clip->m_cloneState != ::hkbNode::CLONE_STATE_TEMPLATE && clip->m_userData != 0xc; });
        if (!(header.m_flags & kPlain) && (unbound || bones <= 0 || header.m_onFraction <= 0.0f) && !slot.shown.empty() &&
            header.m_capacity >= static_cast<int>(slot.shown.size())) {
            Out::TrackHeader& h = output.getTrackHeader(Out::TRACK_POSE);
            h.m_numData         = static_cast<hkInt16>(slot.shown.size());
            h.m_onFraction      = 1.0f;
            std::copy(slot.shown.begin(), slot.shown.end(), reinterpret_cast<loco::Bone*>(output.accessPoseLocal()));
            if (IsPlayerCharacter(context.m_character).value_or(false)) {
                static std::atomic<int> held{ 0 };
                if (const int n = ++held; n <= 20 || n % 100 == 0)
                    LOG_INFO("pose search: the playing child had no pose; held the last shown ({} time(s) for the player)", n);
            }
            return;
        }
        if ((header.m_flags & kPlain) || bones <= 0) {
            slot.shown.clear();
            return;
        }
        auto* const out = reinterpret_cast<loco::Bone*>(output.accessPoseLocal());
        /// @note A same-clip jump (the matcher moved the playing clip's time) fades from the pose shown before it.
        if (std::exchange(slot.jumpNow, std::exchange(slot.jumpPending, false)) && slot.shown.size() == static_cast<std::size_t>(bones)) {
            BlendSlot::Fade f;
            f.time   = slot.blendTime >= 0.0f ? slot.blendTime : SituationBlendTime(*this, false, false, 0.0f);
            f.frozen = slot.shown;
            if (f.time > 0.0f) slot.fade = std::move(f);
            slot.trunk.Begin(slot.trunkTime);
        }
        slot.live.assign(out, out + bones);
        if (BlendSlot::Fade& f = slot.fade; f.time > 0.0f) {
            const loco::Bone* from = nullptr;
            const int         n    = m_children.getSize();
            if (f.from >= 0 && f.from < n && f.from != m_currentIndex && KeepAllChildren()) {
                const int pos = f.from < m_currentIndex ? f.from + 1 : f.from;
                /// @note Read-only: Havok's output has no const pose accessor.
                if (auto* o = const_cast<Out*>(activeChildrenOutput[pos]); o && o->isValid(Out::TRACK_POSE)) {
                    const Out::TrackHeader& h = o->getTrackHeader(Out::TRACK_POSE);
                    if (h.m_numData == bones && !(h.m_flags & kPlain)) from = reinterpret_cast<const loco::Bone*>(o->accessPoseLocal());
                }
            }
            if (!from && f.frozen.size() == static_cast<std::size_t>(bones)) from = f.frozen.data();
            if (from) {
                const float w = loco::SmoothBlend(f.t / f.time);
                for (int i = 0; i < bones; i++)
                    if (loco::FiniteBone(from[i]) && loco::FiniteBone(out[i])) out[i] = loco::CrossfadeBone(from[i], out[i], w);
            }
            if (IsPlayerCharacter(context.m_character).value_or(false)) g_blendRemaining.store((std::max)(0.0f, f.time - f.t), std::memory_order_relaxed);
        }
        const ::hkbCharacterSetup* setup    = context.m_character ? context.m_character->m_setup.val() : nullptr;
        const ::hkaSkeleton*       skeleton = setup ? setup->m_animationSkeleton.val() : nullptr;
        if (skeleton && skeleton != slot.trunkSkeleton) {
            slot.trunkSkeleton = skeleton;
            std::vector<std::string> names;
            std::vector<int>         parents;
            for (int b = 0; b < skeleton->m_bones.getSize() && b < skeleton->m_parentIndices.getSize(); ++b) {
                const char* name = skeleton->m_bones[b].m_name.cString();
                names.push_back(name ? name : ""), parents.push_back(skeleton->m_parentIndices[b]);
            }
            slot.trunk.Resolve(names, parents);
        }
        slot.trunk.Step(slot.live, std::span<loco::Bone>(out, static_cast<std::size_t>(bones)), slot.trunkDt);
        slot.shown.assign(out, out + bones);
    }

    /// @note The engine's dead blend (locomotion/DeadBlend.h) on the playing child's pose, per character: a switch of
    ///       child coasts the pose then shown into the new child's. The pose is copied out of the output and back
    ///       (Bone mirrors hkQsTransform) so the engine stays Havok-free.
    void PoseSearchGenerator::deadBlend(const ::hkbContext& context, ::hkbGeneratorOutput& output)
    {
        CB_ZONE(zone, "MM dead blend");
        using Out = ::hkbGeneratorOutput;
        if (!output.isValid(Out::TRACK_POSE)) return;
        const Out::TrackHeader& header = output.getTrackHeader(Out::TRACK_POSE);
        const int               bones  = header.m_numData;
        constexpr int           kPlain = Out::TRACK_FLAG_ADDITIVE_POSE | Out::TRACK_FLAG_PALETTE | Out::TRACK_FLAG_SPARSE;
        BlendTable&             table  = Blends();
        std::scoped_lock        lock(table.lock);
        const auto              now    = Clock::now();
        const auto [found, created]    = table.slots.try_emplace(this);
        BlendSlot&              slot   = found->second;
        /// @note Who runs the node: the player, and NPCs under npc_controller; without that flag an NPC here means the
        ///       add-on's switch fired for it.
        if (created && table.seen.insert(context.m_character).second && table.seenLogs++ < kMaxSlotLogs) {
            const auto        player = IsPlayerCharacter(context.m_character);
            const char* const whose  = !player ? "not yet known (the skeleton watch has not run)" : *player ? "the player's" : "NOT the player's";
            LOG_INFO("motion matching: dead blend slot for hkbCharacter {} - {}", static_cast<const void*>(context.m_character), whose);
            CB_MESSAGE("MM blend slot for hkbCharacter {} - {}", static_cast<const void*>(context.m_character), whose);
        }
        /// @note A node that (re)activated since its last output starts over: the graph showed another generator meanwhile,
        ///       and a blend from this node's last pose (however recent) snaps back to it. No clock decides it, since a
        ///       pause or a menu stops the graph too.
        if (std::exchange(slot.activated, false)) {
            if (platform::profile::On()) {
                CB_PLOT("MM blend resets", g_blendResets.fetch_add(1, std::memory_order_relaxed) + 1);
                CB_MESSAGE("MM blend reset (reactivated) - index {}, last output child {}, {:.3f} s of blend dropped ({})", m_currentIndex,
                           slot.blend.child, slot.blend.Remaining(TuningOf(*this)), Whose(context));
            }
            slot.blend.Reset(0, m_currentIndex);
        }
        slot.used = now;
        if (++table.calls % kPruneEvery == 0)
            std::erase_if(table.slots, [&](const auto& kv) { return std::chrono::duration<double>(now - kv.second.used).count() > kDropAfter; });
        DeadBlend& b = slot.blend;
        if ((header.m_flags & kPlain) || bones <= 0) {
            b.Reset(0, m_currentIndex);
            return;
        }
        ResolveProfile(slot, context, *this);
        ::hkQsTransform*       out  = output.accessPoseLocal();
        std::vector<loco::Bone>& pose = slot.pose;
        pose.resize(static_cast<std::size_t>(bones));
        std::memcpy(pose.data(), out, sizeof(loco::Bone) * static_cast<std::size_t>(bones));
        const bool player      = IsPlayerCharacter(context.m_character).value_or(false);
        const bool tracePlayer = player && platform::profile::On();
        loco::Quat armLive[2]{};
        if (tracePlayer) {
            ResolveArm(slot.arm, context, bones);
            for (int k = 0; k < 2; ++k)
                if (const int i = slot.arm.bone[k]; i >= 0 && i < bones) armLive[k] = pose[static_cast<std::size_t>(i)].q;
        }
        /// @note The input guard: the live child's pose is not ours to fix, but a broken one must not be blamed on the blend.
        ///       Every output is checked and counted on the load report (the last one named there); the log line is once.
        for (int i = 0; i < bones; i++) {
            const loco::Bone& in = pose[i];
            if (loco::FiniteBone(in)) continue;
            CountLoad(LoadCounter::PoseNonFinite);
            const ::hkbGenerator* child = m_currentIndex >= 0 && m_currentIndex < m_children.getSize() ? m_children[m_currentIndex].m_generator : nullptr;
            const char*           name  = child && child->m_name.cString() ? child->m_name.cString() : "?";
            NotePoseNonFinite(std::format("node '{}' child {} '{}' bone {} of {} t ({}, {}, {}) ({})", NameOf(*this), m_currentIndex, name, i,
                                          bones, in.t[0], in.t[1], in.t[2], Whose(context)));
            if (!g_inputLogged.exchange(true))
                LOG_WARN("motion matching: input pose non-finite (not the blend's) - bone {} of {}, child {} '{}': t ({}, {}, {}) q ({}, {}, {}, {})",
                         i, bones, m_currentIndex, name, in.t[0], in.t[1], in.t[2], in.q.x, in.q.y, in.q.z, in.q.w);
            CB_MESSAGE("MM input pose non-finite - bone {}, child {}", i, m_currentIndex);
            break;
        }
        loco::DeadBlendTuning s = TuningOf(*this);
        s.blendTime             = slot.blendTime >= 0.0f ? slot.blendTime : SituationBlendTime(*this, false, false, 0.0f);
        loco::BlendFault      fault;
        const bool jumped = std::exchange(slot.jumpNow, std::exchange(slot.jumpPending, false));
        if (!b.Step(pose.data(), bones, m_currentIndex, jumped, s, &fault)) return;
        if (fault.bone >= 0 && !g_outputLogged.exchange(true)) {
            const loco::Bone& live = fault.blended;
            const loco::Bone& in   = fault.live;
            LOG_WARN("motion matching: blended bone {} of {} broken (child {}, {:.3f} s into a {:.2f} s blend, {:.0f} from live) "
                     "- t ({}, {}, {}) q ({}, {}, {}, {}); live t ({}, {}, {}); fell back to live",
                     fault.bone, bones, m_currentIndex, b.t, s.blendTime, fault.offset, live.t[0], live.t[1], live.t[2], live.q.x, live.q.y,
                     live.q.z, live.q.w, in.t[0], in.t[1], in.t[2]);
            CB_MESSAGE("MM blended bone {} broken (child {}, {:.3f} s in) - fell back to live", fault.bone, m_currentIndex, b.t);
        }
        std::memcpy(out, pose.data(), sizeof(loco::Bone) * static_cast<std::size_t>(bones));
        /// @note For the player's HUD and Describe: an NPC's blend isn't the one they show.
        if (player) g_blendRemaining.store(b.Remaining(s), std::memory_order_relaxed);
        CB_PLOT("MM blend left", b.Remaining(s));
        if (tracePlayer) {
            CB_PLOT("MM player blend left", b.Remaining(s));
            CB_PLOT("MM player blends", b.Blends());
            PlotArm(slot.arm, armLive, pose.data(), bones);
        }
    }

    float BlendRemaining()
    {
        return g_blendRemaining.load(std::memory_order_relaxed);
    }

    bool PoseSearchGenerator::canRecycleOutput() const
    {
        return true;
    }

    /// @note The node is no sync source and no proxy: the matcher owns its clip's time. As a proxy of the playing clip
    ///       (MODE_USER_CONTROLLED, its time set every update, as it was then), a FLAG_SYNC transition
    ///       above it (Sprint/SneakSyncBlendTransition) handed it the effect's phase error modulo the clip's period as
    ///       its timestep: 0.5-3.1 s in one frame on the long sprint transitions, which leapt the clip forward. A base
    ///       frequency of 0 makes the graph pass the frame's timestep straight through (playback speed 1: 0 freezes it).
    void PoseSearchGenerator::updateSync(const ::hkbContext& context, ::hkbNodeInfo& info)
    {
        ::hkbGenerator::updateSync(context, info);
        info.m_isProxy = false;
    }

    int PoseSearchGenerator::computeCurrentIndex() const
    {
        const int last = m_children.getSize() - 1;
        if (m_selectedIndex < 0 || last < 0) return 0;
        return m_selectedIndex > last ? last : m_selectedIndex;
    }

}  // namespace CB::feature::controller::motion
