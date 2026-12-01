#include "PCH.h"

#include "ShoutFire.h"

#include <algorithm>
#include <vector>

namespace CB::feature::shouts {

    void Fire(RE::Actor& actor, RE::SpellItem& spell)
    {
        if (auto* caster = actor.GetMagicCaster(RE::MagicSystem::CastingSource::kInstant))
            caster->CastSpellImmediate(&spell, false, &actor, 1.0f, false, 0.0f, &actor);

        auto*                                         audio = RE::BSAudioManager::GetSingleton();
        auto*                                         root  = actor.Get3D();
        std::vector<const RE::TESImageSpaceModifier*> played;
        for (const auto* effect : spell.effects) {
            const auto* base = effect ? effect->baseEffect : nullptr;
            if (!base) continue;
            for (const auto& pair : base->effectSounds) {
                if (pair.id != RE::MagicSystem::SoundID::kRelease || !pair.sound || !audio) continue;
                RE::BSSoundHandle sound;
                if (!audio->GetSoundHandle(sound, pair.sound) || !sound.IsValid()) continue;
                if (root) sound.SetObjectToFollow(root);
                sound.Play();
            }
            auto* imod = base->data.imageSpaceMod;
            if (imod && actor.IsPlayerRef() && std::find(played.begin(), played.end(), imod) == played.end()) {
                RE::ImageSpaceModifierInstanceForm::Trigger(imod, 1.0f, nullptr);
                played.push_back(imod);
            }
        }
    }

}  // namespace CB::feature::shouts
