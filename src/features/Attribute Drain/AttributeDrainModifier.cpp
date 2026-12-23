#include "PCH.h"

#include "features/Attribute Drain/AttributeDrainModifier.h"

#include <platform/anim/FloatSlotValue.h>
#include <platform/classes/ClassRegistry.h>
#include <platform/game/Character.h>
#include <platform/game/Player.h>
#include <platform/hooks/Override.h>
#include <platform/profile/Hitch.h>

#include <Animation/Animation/Rig/hkaSkeleton.h>
#include <Behavior/Behavior/Character/hkbCharacter.h>
#include <Behavior/Behavior/Character/hkbCharacterSetup.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <mutex>
#include <new>
#include <string_view>
#include <unordered_map>

namespace CB::feature::drain {

    namespace {

        namespace hooks = platform::hooks;
        namespace game  = platform::game;

        constexpr const char* kClassName = "CBAttributeDrainModifier";
        constexpr int         kAttributes = 3;

        void Finish(void* object)
        {
            if (object) new (object) AttributeDrainModifier(::hkFinishLoadedObjectFlag{});
        }
        void Cleanup(void* object) { static_cast<AttributeDrainModifier*>(object)->~AttributeDrainModifier(); }
        /// @note As the exe's own type infos take it: a finish constructor run on a scratch buffer, its vtable read off.
        const void* Vtable()
        {
            alignas(AttributeDrainModifier) unsigned char scratch[sizeof(AttributeDrainModifier)] = {};
            Finish(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }
        /// @note Registered whatever the flags: a behavior holding this class must load, and an unregistered class name loads with a null vtable.
        [[maybe_unused]] const bool s_declared =
            platform::classes::Declare({ kClassName, sizeof(AttributeDrainModifier), &Finish, &Cleanup, &Vtable });

        /// @brief One node's part: whose it is, what it spends, and what it has asked for since the actor last spent.
        struct Entry {
            const void* character = nullptr;   ///< the hkbCharacter its graph runs (BShkbAnimationGraph::characterInstance)
            int         attribute = AttributeDrainModifier::kStamina;
            bool        active    = false;
            float       points    = 0.0f;      ///< owed at the node's own rate
            float       sprint    = 0.0f;      ///< owed in seconds of the game's sprint cost
        };

        struct Table {
            std::mutex                                                lock;
            std::unordered_map<const AttributeDrainModifier*, Entry> entries;
            /// @brief entries.size(), readable without the lock: the seam skips everything while no node exists.
            std::atomic<std::size_t>                                  count{ 0 };
        };

        /// @note Never destroyed: a node destructor may still retract during static destruction at exit.
        Table& All()
        {
            static Table* table = new Table;
            return *table;
        }

        int AttributeOf(const AttributeDrainModifier& node)
        {
            return node.m_attribute >= 0 && node.m_attribute < kAttributes ? node.m_attribute : AttributeDrainModifier::kStamina;
        }

        void SetActive(const AttributeDrainModifier& node, const ::hkbContext& context, bool active)
        {
            Table&           t = All();
            std::scoped_lock lock(t.lock);
            Entry&           e = t.entries[&node];
            e.character        = context.m_character;
            e.attribute        = AttributeOf(node);
            e.active           = active;
            t.count.store(t.entries.size(), std::memory_order_relaxed);
        }

        void Owe(const AttributeDrainModifier& node, const ::hkbContext& context, float points, float sprint)
        {
            Table&           t = All();
            std::scoped_lock lock(t.lock);
            Entry&           e = t.entries[&node];
            e.character        = context.m_character;
            e.attribute        = AttributeOf(node);
            e.active           = true;
            e.points += points;
            e.sprint += sprint;
            t.count.store(t.entries.size(), std::memory_order_relaxed);
        }

        void Retract(const AttributeDrainModifier& node)
        {
            Table&           t = All();
            std::scoped_lock lock(t.lock);
            if (t.entries.erase(&node)) t.count.store(t.entries.size(), std::memory_order_relaxed);
        }

        int SlotIndex(const ::hkbCharacter* character, std::string_view name)
        {
            const ::hkbCharacterSetup* setup = nullptr;
            if (character) setup = character->m_setup;
            const ::hkaSkeleton* skeleton = setup ? setup->m_animationSkeleton.val() : nullptr;
            if (!skeleton || name.empty()) return -1;
            for (int i = 0; i < skeleton->m_floatSlots.getSize(); ++i) {
                const char* slot = skeleton->m_floatSlots[i].cString();
                if (slot && name == slot) return i;
            }
            return -1;
        }

        /// @return the game setting `name`, or `def` without one.
        float Gmst(const char* name, float def)
        {
            auto*        settings = RE::GameSettingCollection::GetSingleton();
            RE::Setting* s        = settings ? settings->GetSetting(name) : nullptr;
            return s ? s->GetFloat() : def;
        }

        /// @brief The game's sprint cost over `seconds` for `weight` worn (Actor_SprintStaminaDrain's formula), read here
        ///        rather than called, so no subscriber of that function sees a call the game did not make.
        float SprintCost(float weight, float seconds)
        {
            static const float mult  = Gmst("fSprintStaminaWeightMult", 0.0f);
            static const float base  = Gmst("fSprintStaminaWeightBase", 0.0f);
            static const float drain = Gmst("fSprintStaminaDrainMult", 0.0f);
            return (mult * weight + base) * seconds * drain;
        }

        std::atomic<int> g_logs{ 0 };
        bool LogBudget() { return g_logs.fetch_add(1, std::memory_order_relaxed) < 50; }

        /// @brief What `actor`'s Stamina nodes ask of the game's own sprint drain this frame.
        struct BySprint {
            bool  active  = false;   ///< a Stamina node is active on the actor: the game's drain goes by the track
            float seconds = 0.0f;    ///< the track's seconds owed: the game's cost is reckoned over these, not the frame
        };

        /// @brief Spends what `actor`'s nodes owe at their own rates, and returns what the Stamina nodes ask of the game's
        ///        sprint drain.
        /// @note  The player runs a first- and a third-person graph, and both may hold a node: only the graph of the view
        ///        she is in counts, or a steady node in the other would outbid a clip that drains less. Per attribute the
        ///        largest owed over the graphs that count (an actor has one), never the sum.
        /// @note  A sprint's Stamina goes through the game's own drain (Actor_UpdateSprint, 0x1406a2970 on 1.6.1170), which
        ///        also starts the regeneration delay, flashes the HUD meter and tells the AI when it runs out. Every other
        ///        cost is damage to the value, without those.
        BySprint Spend(RE::Actor* actor)
        {
            BySprint out;
            Table&   t = All();
            if (!actor || t.count.load(std::memory_order_relaxed) == 0) return out;

            std::array<const void*, 4>                       characters{};
            std::size_t                                      n = 0;
            RE::BSTSmartPointer<RE::BSAnimationGraphManager> manager;
            if (!actor->GetAnimationGraphManager(manager) || !manager) return out;
            const RE::NiAVObject* view = nullptr;
            if (actor->IsPlayerRef()) {
                const auto* camera = RE::PlayerCamera::GetSingleton();
                view               = actor->Get3D(camera && camera->IsInFirstPerson());
                if (!view) return out;
            }
            for (const auto& graph : manager->graphs) {
                if (!graph || n >= characters.size()) continue;
                if (view && static_cast<const RE::NiAVObject*>(graph->rootNode) != view) continue;
                characters[n++] = &graph->characterInstance;
            }

            std::array<std::array<float, 4>, kAttributes> owed{};
            std::array<float, 4>                          sprint{};
            const float                                   weight = actor->GetEquippedWeight();
            {
                std::scoped_lock lock(t.lock);
                for (auto it = t.entries.begin(); it != t.entries.end();) {
                    Entry&            e = it->second;
                    const std::size_t c = static_cast<std::size_t>(std::find(characters.begin(), characters.begin() + n, e.character) - characters.begin());
                    if (c >= n) {
                        ++it;
                        continue;
                    }
                    const bool stamina = e.attribute == AttributeDrainModifier::kStamina;
                    owed[static_cast<std::size_t>(e.attribute)][c] += e.points + (stamina ? 0.0f : SprintCost(weight, e.sprint));
                    if (stamina) sprint[c] += e.sprint;
                    out.active = out.active || (e.active && stamina);
                    e.points = e.sprint = 0.0f;
                    if (!e.active) it = t.entries.erase(it);
                    else ++it;
                }
                t.count.store(t.entries.size(), std::memory_order_relaxed);
            }
            out.seconds = *std::max_element(sprint.begin(), sprint.end());

            constexpr std::array<RE::ActorValue, kAttributes> kValues = { RE::ActorValue::kStamina, RE::ActorValue::kMagicka, RE::ActorValue::kHealth };
            for (std::size_t a = 0; a < kValues.size(); ++a) {
                const float most = *std::max_element(owed[a].begin(), owed[a].end());
                if (!(most > 0.0f) || !std::isfinite(most)) continue;
                actor->AsActorValueOwner()->DamageActorValue(kValues[a], most);
                if (actor->IsPlayerRef() && LogBudget()) LOG_INFO("attribute drain: the player spends {:.3f} of attribute {}", most, a);
            }
            return out;
        }

        using Update = hooks::Override<&game::Actor_UpdateSprint>;
        using Drain  = hooks::Override<&game::Actor_SprintStaminaDrain>;

        /// @brief Set while Actor_UpdateSprint runs for an actor a Stamina node is active on.
        thread_local BySprint t_bySprint;

        void OnUpdate(Update::Next next, RE::Actor* actor)
        {
            struct Mark {
                explicit Mark(const BySprint& b) { t_bySprint = b; }
                ~Mark() { t_bySprint = {}; }
            } mark(Spend(actor));
            next(actor);
        }

        /// @note The game reckons the cost over the track's seconds instead of the frame's: a track of 1 for the whole frame is
        ///       the game's own drain, 0 or no track is none.
        float OnDrain(Drain::Next next, float equippedWeight, float deltaTime)
        {
            return next(equippedWeight, t_bySprint.active ? t_bySprint.seconds : deltaTime);
        }

        [[maybe_unused]] const bool s_update = Update::Subscribe(&OnUpdate, hooks::Priority::Normal, "CBAttributeDrainModifier");
        [[maybe_unused]] const bool s_drain  = Drain::Subscribe(&OnDrain, hooks::Priority::Normal, "CBAttributeDrainModifier");

    }  // namespace

    /// @brief hkbNode::m_userData's bit for a modifier without a modify of its own: hkbModifier::callModify passes over one that has it.
    static constexpr ::hkUlong kNoModify = 2;

    AttributeDrainModifier::AttributeDrainModifier(::hkFinishLoadedObjectFlag flag) : hkbModifier(flag), m_slot(flag)
    {
        m_userData &= ~kNoModify;
    }

    AttributeDrainModifier::AttributeDrainModifier(const AttributeDrainModifier& other)
    :   hkbModifier(other),
        m_condition(other.m_condition),
        m_slot(other.m_slot),
        m_rate(other.m_rate),
        m_attribute(other.m_attribute),
        m_fromSprint(other.m_fromSprint)
    {
        m_userData &= ~kNoModify;
        if (m_condition) m_condition->addReference();
    }

    AttributeDrainModifier::~AttributeDrainModifier()
    {
        Retract(*this);
        if (m_condition && m_cloneState == CLONE_STATE_CLONE) m_condition->removeReference();
    }

    const ::hkClass* AttributeDrainModifier::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kClassName));
        return cls;
    }

    void AttributeDrainModifier::activate(const ::hkbContext& context)
    {
        m_step = 0.0f;
        SetActive(*this, context, true);
    }

    void AttributeDrainModifier::update(const ::hkbContext& context, ::hkReal timestep)
    {
        m_step = std::isfinite(timestep) && timestep > 0.0f ? timestep : 0.0f;
    }

    void AttributeDrainModifier::modify(const ::hkbContext& context, ::hkbGeneratorOutput& inOut)
    {
        CB_HITCH("AttributeDrainModifier::modify");
        const float dt = m_step;
        m_step         = 0.0f;
        if (!(dt > 0.0f)) return;
        if (m_condition && !m_condition->isTrue(context)) return;
        /// @note No slot is a steady 1: for clips that carry no track (vanilla's), the node is placed over just their branch.
        float       value = 1.0f;
        const char* slot  = m_slot.cString();
        if (slot && *slot) {
            if (!inOut.m_tracks || !inOut.isValid(::hkbGeneratorOutput::TRACK_FLOAT_SLOTS)) return;
            const int index = SlotIndex(context.m_character, slot);
            if (index < 0) return;
            const auto& header  = inOut.getTrackHeader(::hkbGeneratorOutput::TRACK_FLOAT_SLOTS);
            const auto  written = platform::anim::SlotValue(static_cast<const float*>(inOut.getTrackData(::hkbGeneratorOutput::TRACK_FLOAT_SLOTS)),
                                                            header.m_numData, header.m_onFraction, index);
            if (!written || !(*written > 0.0f)) return;
            value = *written;
        }
        if (m_fromSprint) Owe(*this, context, 0.0f, value * dt);
        else if (std::isfinite(m_rate) && m_rate > 0.0f) Owe(*this, context, value * m_rate * dt, 0.0f);
    }

    void AttributeDrainModifier::deactivate(const ::hkbContext& context) { SetActive(*this, context, false); }

    bool AttributeDrainModifier::isValid(::hkStringPtr&) const { return true; }

    ::hkbNode* AttributeDrainModifier::cloneNode(::hkbBehaviorGraph&) const { return new AttributeDrainModifier(*this); }

}  // namespace CB::feature::drain
