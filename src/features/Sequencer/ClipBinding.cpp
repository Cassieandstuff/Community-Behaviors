#include "PCH.h"

#include "ClipBinding.h"

#include "features/Animation 64/BindingIndex.h"

#include <hky/codec/resource/PathKey.h>

#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Character/hkbCharacterData.h>
#include <Behavior/Behavior/Character/hkbCharacterSetup.h>
#include <Behavior/Behavior/Character/hkbCharacterStringData.h>
#include <Behavior/Behavior/Generator/Clip/hkbClipGenerator.h>

#include <mutex>
#include <string>
#include <unordered_map>

namespace CB::feature::sequencer {

    namespace {

        /// @brief One roster's file-name keys. `size` and `first` tell a project unloaded and another loaded at the same
        ///        address apart, so a stale table is rebuilt rather than read.
        struct Table {
            int                                           size  = -1;
            const char*                                   first = nullptr;
            std::unordered_map<std::string, std::int64_t> index;
        };

        struct Tables {
            std::mutex                                                lock;
            std::unordered_map<const ::hkbCharacterStringData*, Table> byRoster;
        };
        Tables& All()
        {
            static Tables t;
            return t;
        }

        const ::hkbCharacterStringData* RosterOf(const ::hkbCharacter* character)
        {
            const ::hkbCharacterSetup* setup = character ? character->m_setup.val() : nullptr;
            const ::hkbCharacterData*  data  = setup ? setup->m_data.val() : nullptr;
            return data ? data->m_stringData.val() : nullptr;
        }

    }  // namespace

    std::int64_t IndexOf(const ::hkbCharacter* character, std::string_view animation)
    {
        const ::hkbCharacterStringData* roster = RosterOf(character);
        if (!roster || animation.empty()) return -1;
        const auto&       names = roster->m_animationNames;
        const char* const first = names.getSize() > 0 ? names[0].cString() : nullptr;
        Tables&           all   = All();
        std::scoped_lock  lock(all.lock);
        Table&            t     = all.byRoster[roster];
        if (t.size != names.getSize() || t.first != first) {
            t.size  = names.getSize();
            t.first = first;
            t.index.clear();
            /// @note Later entries overwrite earlier ones, as LoadClips' own maps do: a file name rostered twice binds
            ///       its last slot.
            for (int i = 0; i < names.getSize(); ++i)
                if (const char* n = names[i].cString()) t.index[hky::codec::resource::ClipSlotKey(n)] = i;
        }
        const auto hit = t.index.find(hky::codec::resource::ClipSlotKey(animation));
        return hit == t.index.end() ? -1 : hit->second;
    }

    bool Bind(const ::hkbCharacter* character, ::hkbClipGenerator* clone, std::string_view animation)
    {
        if (!clone) return false;
        const std::int64_t index = IndexOf(character, animation);
        if (index < 0) return false;
        widen::SetBindingIndex(clone, index);
        return true;
    }

}  // namespace CB::feature::sequencer
