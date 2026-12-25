#include "PCH.h"

#include "ClipBinding.h"

#include <platform/hooks/hookslib.h>
#include <hky/codec/resource/PathKey.h>

#include <Common/Base/hkBase.h>
#include <Animation/Animation/Animation/hkaAnimationBinding.h>
#include <Animation/Animation/Playback/Control/Default/hkaDefaultAnimationControl.h>
#include <Animation/Animation/Rig/hkaSkeleton.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Character/hkbCharacterSetup.h>
#include <Behavior/Behavior/Context/hkbContext.h>
#include <Behavior/Behavior/Generator/BSSynchronizedClipGenerator/BSSynchronizedClipGenerator.h>
#include <Behavior/Behavior/Generator/BSSynchronizedClipGenerator/BSSynchronizedClipGeneratorAccess.h>
#include <Behavior/Behavior/Generator/Clip/hkbClipGenerator.h>

#include <mutex>
#include <string>
#include <unordered_set>

/// @file
/// @brief Sync nodes in shared behaviors, bound per character (SD-K3). The engine binds a sync node through two indices
///        it writes into the one template every project shares: its clip's binding index (LoadClips) and its scene slot
///        (BSSync_AppendSceneBindingSlots), so in a shared behavior both hold the last project's. CB binds each clone
///        instead: its clip to the character's own roster entry, and the role through the node's local binding, the
///        engine's own path for a node with no scene slot (re-sync-node-self-binding.md).
/// @note  A shared sync node is one whose clip names its paired animation rooted at Meshes, the form the shared-graph
///        lint requires (hky::compile::SharedGraphViolations). No vanilla clip is spelled so, so vanilla's nodes keep
///        the engine's binding.
/// @note  The engine never builds the local binding on a clone by itself: activate builds it before the clip
///        activates, and a clone's clip has no binding until then. CB builds it right after the clip activates (the
///        immediate and the deferred activation both go through activateClipGenerator), then hands it to the clip as
///        the engine does on every later activation. The clone owns it and its destructor frees it, so it comes from
///        the engine's own builder. It holds a reference to the animation it was built on.

namespace CB::feature::sequencer { struct SyncBinder; }

/// @brief The sync node's local binding, read and built: a specialization of the SDK's extension-access family, so it
///        reaches the node's protected state and builder.
template <>
struct hkExtensionAccess<CB::feature::sequencer::SyncBinder> {
    static ::hkaAnimationBinding* Local(const ::BSSynchronizedClipGenerator& sync) { return sync.m_pLocalSyncBinding; }
    /// @pre `sync` has no local binding yet.
    static void Build(::BSSynchronizedClipGenerator& sync, const ::hkaSkeleton* skeleton, const ::hkaAnimationBinding* binding)
    {
        sync.m_pLocalSyncBinding = ::BSSynchronizedClipGenerator::createLocalSyncBinding(skeleton, binding, sync.m_SyncAnimPrefix);
    }
};

namespace CB::feature::sequencer {

    namespace {

        namespace hooks = platform::hooks;

        using Access       = ::hkExtensionAccess<SyncBinder>;
        using SyncActivate = hooks::Override<&::BSSynchronizedClipGenerator::activate>;
        using ClipActivate = hooks::Override<::hkExtensionAccess<::BSSynchronizedClipGenerator>::activateClipGenerator>;

        constexpr const char* kWho = "Sequencer";

        /// @return the Meshes-rooted animation `sync`'s clip names, which marks a shared behavior's node; null for any other.
        const char* SharedAnimation(const ::BSSynchronizedClipGenerator& sync)
        {
            const ::hkbClipGenerator* clip = sync.m_pClipGenerator;
            const char*               name = clip ? clip->m_animationName.cString() : nullptr;
            return name && hky::codec::resource::PathKey(name).rfind("meshes/", 0) == 0 ? name : nullptr;
        }

        /// @brief Logs once per node name and animation.
        void WarnUnbound(const ::BSSynchronizedClipGenerator& sync, const char* animation)
        {
            static std::mutex                      lock;
            static std::unordered_set<std::string> warned;
            const char*                            node = sync.m_name.cString() ? sync.m_name.cString() : "";
            {
                std::scoped_lock held(lock);
                if (!warned.insert(std::string(node) + '|' + animation).second) return;
            }
            LOG_WARN("[sync-binding] '{}': the character's roster has no entry for '{}' - it plays the shared template's "
                     "binding (list its folder in the character's Characters\\ file)", node, animation);
        }

        /// @brief Before the engine's activate: the clone's clip binds the character's own entry, and the clone drops the
        ///        template's scene slot, so the engine takes its no-slot path and the loader leaves the slot alone.
        void OnActivate(SyncActivate::Next next, ::BSSynchronizedClipGenerator* sync, const ::hkbContext& context)
        {
            if (const char* animation = sync ? SharedAnimation(*sync) : nullptr) {
                sync->m_sAnimationBindingIndex = -1;
                if (!Bind(context.m_character, sync->m_pClipGenerator, animation)) WarnUnbound(*sync, animation);
            }
            next(sync, context);
        }

        /// @brief After the clip activates on its whole paired binding: the first time, build the role's local binding
        ///        from it and hand it to the clip. Later activations find it built, and the engine hands it over itself.
        void OnActivateClip(ClipActivate::Next next, ::BSSynchronizedClipGenerator* sync, const ::hkbContext& context,
                            ::hkbClipGenerator* clip)
        {
            next(sync, context, clip);
            if (!sync || !clip || !clip->m_animationControl || Access::Local(*sync) || !SharedAnimation(*sync)) return;
            const ::hkaAnimationBinding* binding  = clip->m_animationControl->getAnimationBinding();
            const ::hkbCharacterSetup*   setup    = context.m_character ? context.m_character->m_setup.val() : nullptr;
            const ::hkaSkeleton*         skeleton = setup ? setup->m_animationSkeleton.val() : nullptr;
            if (!binding || !skeleton) return;
            Access::Build(*sync, skeleton, binding);
            if (::hkaAnimationBinding* local = Access::Local(*sync)) clip->m_animationControl->setAnimationBinding(local);
        }

        /// @note Ahead of Animation 64's activateClipGenerator, which replaces it and never calls on: this one calls on
        ///       and finishes after it.
        [[maybe_unused]] const bool s_subscribed = (SyncActivate::Subscribe(&OnActivate, hooks::Priority::Normal, kWho),
                                                    ClipActivate::Subscribe(&OnActivateClip, hooks::Priority::Normal, kWho), true);

    }  // namespace

}  // namespace CB::feature::sequencer
