#include "PCH.h"

#include "ShoutVoice.h"

#include <platform/game/Player.h>
#include <platform/hooks/registry/Registry.h>

/// @note windows.h's GetObject macro (GetObjectW) would rename BGSDefaultObjectManager::GetObject.
#undef GetObject

#include <cstdio>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace CB::feature::shouts::voice {

    namespace {

        namespace engine = CB::platform::hooks::engine;

        /// @brief (shout, moment) → the lines naming that shout, in topic and info order.
        using Table = std::map<std::pair<const RE::TESShout*, Moment>, std::vector<const RE::TESTopicInfo*>>;

        /// @brief The shout a line names: its GetEquippedShout == 1 condition.
        const RE::TESShout* NamedShout(const RE::TESTopicInfo& info)
        {
            for (auto* c = info.objConditions.head; c; c = c->next) {
                const auto& d = c->data;
                if (d.functionData.function.get() != RE::FUNCTION_DATA::FunctionID::kGetEquippedShout) continue;
                if (d.flags.global || d.flags.opCode != RE::CONDITION_ITEM_DATA::OpCode::kEqualTo || d.comparisonValue.f != 1.0f)
                    continue;
                auto* form = static_cast<RE::TESForm*>(d.functionData.params[0]);
                if (form && form->Is(RE::FormType::Shout)) return form->As<RE::TESShout>();
            }
            return nullptr;
        }

        const Table& Lines()
        {
            static const Table table = [] {
                Table t;
                auto* data = RE::TESDataHandler::GetSingleton();
                if (!data) return t;
                std::size_t lines = 0;
                for (auto* topic : data->GetFormArray<RE::TESTopic>()) {
                    if (!topic || !topic->topicInfos) continue;
                    const auto subtype = static_cast<std::uint16_t>(topic->data.subtype.get());
                    if (subtype < 51 || subtype > 54) continue;
                    for (std::uint32_t i = 0; i < topic->numTopicInfos; ++i) {
                        const auto* info = topic->topicInfos[i];
                        const auto* shout = info ? NamedShout(*info) : nullptr;
                        if (!shout) continue;
                        t[{ shout, static_cast<Moment>(subtype) }].push_back(info);
                        ++lines;
                    }
                }
                LOG_INFO("shout voice: {} lines for {} shout moments", lines, t.size());
                return t;
            }();
            return table;
        }

        /// @brief `form` when it is a live form of `type`, else null.
        template <class T>
        const T* Checked(const RE::TESForm* form, RE::FormType type)
        {
            return form && form->GetFormType() == type ? static_cast<const T*>(form) : nullptr;
        }

        /// @brief The voice type the dialogue system speaks `actor`'s lines in, by vanilla's rule
        ///        (TESNPC::GetObjectVoiceType, AE 0x1403bf570): the player speaks in the default object
        ///        kPlayerVoiceMale / kPlayerVoiceFemale (the Child one when player flag 2:6 is set), whatever the Player
        ///        record holds (MaleEvenToned); anyone else in its base's voice type, else its race's default for its sex.
        /// @note  Computed here, not called: vanilla's version also writes the player's choice back onto the base, and a
        ///        call through CommonLib's declaration of that slot crashed on the result (2026-11-30, AE 1.6.1170).
        const RE::BGSVoiceType* VoiceTypeOf(RE::Actor& actor)
        {
            auto* npc = actor.GetActorBase();
            if (!npc) return nullptr;
            const bool female = npc->GetSex() == RE::SEX::kFemale;
            if (actor.IsPlayerRef()) {
                auto* objects = RE::BGSDefaultObjectManager::GetSingleton();
                auto* player  = RE::PlayerCharacter::GetSingleton();
                if (objects && player) {
                    using DO         = RE::DefaultObjectID;
                    const bool child = platform::game::PlayerFlagsOf(player).unk2_6;
                    const DO   id    = female ? (child ? DO::kPlayerVoiceFemaleChild : DO::kPlayerVoiceFemale)
                                              : (child ? DO::kPlayerVoiceMaleChild : DO::kPlayerVoiceMale);
                    auto**     slot  = objects->GetObject<RE::BGSVoiceType>(id);
                    if (auto* vt = slot ? Checked<RE::BGSVoiceType>(*slot, RE::FormType::VoiceType) : nullptr) return vt;
                }
            }
            if (auto* own = Checked<RE::BGSVoiceType>(npc->voiceType, RE::FormType::VoiceType)) return own;
            const auto* race = Checked<RE::TESRace>(actor.GetRace(), RE::FormType::Race);
            return race ? Checked<RE::BGSVoiceType>(race->defaultVoiceTypes[female ? 1 : 0], RE::FormType::VoiceType) : nullptr;
        }

        /// @brief The voice file of `info`'s first response for `voiceType`, relative to Data and without extension,
        ///        named as the engine names it (AE 0x1403e5fe0; SE splits it across 24989 and 24991): quest and topic
        ///        editor ids joined and cut to 25 characters (the quest to 10 if it is longer), then the info's form id
        ///        within its file and the response number.
        std::string VoiceFile(const RE::TESTopicInfo& line, const RE::BGSVoiceType& voiceType)
        {
            const RE::TESTopicInfo* info  = line.dataInfo ? Checked<RE::TESTopicInfo>(line.dataInfo, RE::FormType::Info) : &line;
            const RE::TESTopic*     topic = info ? Checked<RE::TESTopic>(info->parentTopic, RE::FormType::Dialogue) : nullptr;
            const RE::TESQuest*     owner = topic ? Checked<RE::TESQuest>(topic->ownerQuest, RE::FormType::Quest) : nullptr;
            const RE::TESFile*      file  = info ? info->GetFile(0) : nullptr;
            if (!owner || !file) return {};
            std::string quest = owner->GetFormEditorID();
            std::string name  = topic->GetFormEditorID();
            if (quest.size() + name.size() > 25) {
                if (quest.size() <= 10) {
                    if (name.size() > 25 - quest.size()) name.resize(25 - quest.size());
                } else {
                    quest.resize(10);
                    if (name.size() > 15) name.resize(15);
                }
            }
            const std::uint32_t id = info->GetFormID() & (file->IsLight() ? 0xFFFu : 0xFFFFFFu);
            char                tail[32];
            std::snprintf(tail, sizeof(tail), "_%08X_1", id);
            return std::string("Sound\\Voice\\") + file->fileName + "\\" + voiceType.GetFormEditorID() + "\\" + quest + "_" + name + tail;
        }

        bool Exists(const std::string& stem)
        {
            for (const char* ext : { ".fuz", ".xwm", ".wav" }) {
                RE::BSResourceNiBinaryStream stream(stem + ext);
                if (stream.good()) return true;
            }
            return false;
        }

        /// @brief Plays `stem` from `actor` as the engine's speak routine plays a line (AE 0x14067a9d0): by its .wav
        ///        name (the audio system finds the .fuz or .xwm), flags 0x10 and priority 0x40 for the player (0x90 and
        ///        0x80 otherwise), the dialogue output model (2D for the player), the dialogue voice category, and
        ///        following the speaker's 3D.
        bool Play(RE::Actor& actor, const std::string& stem)
        {
            auto* audio = RE::BSAudioManager::GetSingleton();
            if (!audio) return false;
            const bool player = actor.IsPlayerRef();

            RE::BSResource::ID id;
            id.GenerateFromPath((stem + ".wav").c_str());
            RE::BSSoundHandle sound;
            audio->GetSoundHandleByFile(sound, id, player ? 0x10u : 0x90u, player ? 0x40u : 0x80u);
            if (!sound.IsValid()) return false;

            if (auto* objects = RE::BGSDefaultObjectManager::GetSingleton()) {
                using DO          = RE::DefaultObjectID;
                auto** model      = objects->GetObject<RE::BGSSoundOutput>(player ? DO::kDialogueOutputModel2D : DO::kDialogueOutputModel3D);
                auto** categories = objects->GetObject<RE::BGSSoundCategory>(DO::kDialogueVoiceCategory);
                if (model && *model) sound.SetOutputModel(*model);
                auto* category = categories ? *categories : nullptr;
                if (category && engine::Available(engine::BSSoundHandle_SetCategory)) {
                    using Fn             = void (*)(RE::BSSoundHandle*, RE::BSISoundCategory*, std::uint16_t);
                    static const auto fn = reinterpret_cast<Fn>(engine::Resolve(engine::BSSoundHandle_SetCategory));
                    fn(&sound, category, 1000);
                }
            }
            if (auto* root = actor.Get3D()) sound.SetObjectToFollow(root);
            return sound.Play();
        }

    }  // namespace

    bool Speak(RE::Actor& actor, const RE::TESShout& shout, Moment moment)
    {
        const auto* voiceType = VoiceTypeOf(actor);
        if (!voiceType) {
            LOG_WARN("shout voice: {:08X} has no voice type", actor.GetFormID());
            return false;
        }
        static const RE::BGSVoiceType* logged = nullptr;
        if (voiceType != logged) {
            logged = voiceType;
            LOG_INFO("shout voice: {:08X} speaks as voice type {} [{:08X}]", actor.GetFormID(), voiceType->GetFormEditorID(),
                     voiceType->GetFormID());
        }
        const auto& lines = Lines();
        const auto  it    = lines.find({ &shout, moment });
        if (it == lines.end()) {
            LOG_WARN("shout voice: no {} line names {}", static_cast<int>(moment), shout.GetName());
            return false;
        }
        for (const auto* line : it->second) {
            const std::string stem = VoiceFile(*line, *voiceType);
            if (stem.empty() || !Exists(stem)) continue;
            const bool played = Play(actor, stem);
            LOG_INFO("shout voice: {} {} '{}'{}", shout.GetName(), static_cast<int>(moment), stem, played ? "" : " - did not start");
            return played;
        }
        LOG_WARN("shout voice: none of {}'s {} {} lines has a file for voice type {}", shout.GetName(), it->second.size(),
                 static_cast<int>(moment), voiceType->GetFormEditorID());
        return false;
    }

}  // namespace CB::feature::shouts::voice
