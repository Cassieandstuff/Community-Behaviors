#include "PCH.h"

#include "CharMotionModifier.h"
#include "CharMovementTuning.h"

#include <platform/profile/Hitch.h>
#include <nlohmann/json.hpp>
#include <platform/classes/ClassRegistry.h>
#include <platform/game/Character.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>

namespace CB::feature::controller {

    namespace {

        constexpr const char* kClassName = "CBMotionModifier";

        void Finish(void* object)
        {
            if (object) new (object) MotionModifier(::hkFinishLoadedObjectFlag{});
        }
        void Cleanup(void* object) { static_cast<MotionModifier*>(object)->~MotionModifier(); }
        /// @note As the exe's own type infos take it: a finish constructor run on a scratch buffer, its vtable read off.
        const void* Vtable()
        {
            alignas(MotionModifier) unsigned char scratch[sizeof(MotionModifier)] = {};
            Finish(scratch);
            return *reinterpret_cast<const void* const*>(scratch);
        }
        /// @note Registered whatever the flags: a behavior holding this class must load, and an unregistered class name
        ///       loads with a null vtable.
        [[maybe_unused]] const bool s_declared =
            platform::classes::Declare({ kClassName, sizeof(MotionModifier), &Finish, &Cleanup, &Vtable });

        using platform::game::ActorOf;

        std::string Text(const ::hkStringPtr& s) { return s.cString() ? std::string(s.cString()) : std::string(); }

        /// @brief The rows as a movement rule file's document (HKY LoadRules), so they load, merge and compose exactly as
        ///        the files' rules do.
        std::string RulesDocument(const ::hkArray<MotionRule>& rows, const ::hkArray<MotionMaterialGroup>& groups)
        {
            static constexpr const char* kGaits[] = { "", "Walk", "Run", "Sprint" };
            nlohmann::json rules = nlohmann::json::array();
            for (int i = 0; i < rows.getSize(); ++i) {
                const MotionRule& r = rows[i];
                nlohmann::json    o;
                o["id"] = Text(r.m_id);
                if (const std::string c = Text(r.m_condition); !c.empty()) o["condition"] = c;
                if (r.m_priority != 0) o["priority"] = r.m_priority;
                if (r.m_disabled) o["disabled"] = true;
                if (r.m_halflife > 0.0f) o["halflife"] = r.m_halflife;
                if (r.m_maxGait >= 1 && r.m_maxGait <= 3) o["maxGait"] = kGaits[r.m_maxGait];
                nlohmann::json halflives = nlohmann::json::object();
                for (int k = 0; k < r.m_outputs.getSize(); ++k) {
                    const MotionRuleOutput& out  = r.m_outputs[k];
                    const std::string       name = Text(out.m_output);
                    if (name.empty() || name == "id") continue;
                    o[name] = out.m_value;
                    if (out.m_halflife > 0.0f) halflives[name] = out.m_halflife;
                }
                if (!halflives.empty()) o["halflives"] = std::move(halflives);
                if (r.m_tags.getSize() > 0) {
                    nlohmann::json tags = nlohmann::json::object();
                    for (int k = 0; k < r.m_tags.getSize(); ++k)
                        if (const std::string tag = Text(r.m_tags[k].m_tag); !tag.empty()) tags[tag] = r.m_tags[k].m_weight;
                    o["tags"] = std::move(tags);
                }
                rules.push_back(std::move(o));
            }
            nlohmann::json doc{ { "rules", std::move(rules) } };
            /// @note The node's groups as a rule file's: rules and the grip table name them alike.
            if (groups.getSize() > 0) {
                nlohmann::json named = nlohmann::json::object();
                for (int i = 0; i < groups.getSize(); ++i) {
                    const std::string name = Text(groups[i].m_name);
                    if (name.empty()) continue;
                    nlohmann::json members = nlohmann::json::array();
                    for (int k = 0; k < groups[i].m_members.getSize(); ++k)
                        if (const std::string m = Text(groups[i].m_members[k]); !m.empty()) members.push_back(m);
                    named[name] = std::move(members);
                }
                doc["materialGroups"] = std::move(named);
            }
            return doc.dump();
        }

        /// @brief What a node's rows make, built once: its rule document and its grip table.
        struct Built {
            std::shared_ptr<const std::string>                  doc;
            std::shared_ptr<const std::vector<tuning::GripRow>> grips;
        };

        /// @note Keyed by the node, and dropped by its destructor: a clone per actor (cloneNode) shares its template's, and an
        ///       address freed and used again never finds another node's rows.
        /// @note Never destroyed: a node freed while the game exits must still find them.
        struct BuiltTable {
            std::mutex                             lock;
            std::unordered_map<const void*, Built> byNode;
        };
        BuiltTable& Table()
        {
            static auto* const t = new BuiltTable;
            return *t;
        }

        Built Build(const MotionModifier& node)
        {
            Built b;
            if (node.m_rules.getSize() > 0 || node.m_materialGroups.getSize() > 0)
                b.doc = std::make_shared<const std::string>(RulesDocument(node.m_rules, node.m_materialGroups));
            if (node.m_materials.getSize() > 0) {
                std::vector<tuning::GripRow> rows;
                for (int i = 0; i < node.m_materials.getSize(); ++i)
                    if (const std::string m = Text(node.m_materials[i].m_material); !m.empty() && std::isfinite(node.m_materials[i].m_grip))
                        rows.push_back({ m, node.m_materials[i].m_grip });
                b.grips = std::make_shared<const std::vector<tuning::GripRow>>(std::move(rows));
            }
            return b;
        }

        Built BuiltOf(const MotionModifier& node)
        {
            BuiltTable&      t = Table();
            std::scoped_lock held(t.lock);
            const auto       it = t.byNode.find(&node);
            if (it != t.byNode.end()) return it->second;
            return t.byNode[&node] = Build(node);
        }

        void Share(const MotionModifier& from, const MotionModifier& to)
        {
            /// @note The template never updates: its entry is made here, for its first clone, and every later one shares it.
            const Built      built = BuiltOf(from);
            BuiltTable&      t     = Table();
            std::scoped_lock held(t.lock);
            t.byNode[&to] = built;
        }

        void Forget(const MotionModifier& node)
        {
            BuiltTable&      t = Table();
            std::scoped_lock held(t.lock);
            t.byNode.erase(&node);
        }

    }  // namespace

    MotionModifier::MotionModifier(::hkFinishLoadedObjectFlag flag) : hkbModifier(flag), m_rules(flag), m_materials(flag), m_materialGroups(flag)
    {
        m_userData |= 2;
    }

    MotionModifier::MotionModifier(const MotionModifier& other) : hkbModifier(other)
    {
        std::copy(std::begin(other.m_values), std::end(other.m_values), std::begin(m_values));
        m_rules          = other.m_rules;
        m_brace          = other.m_brace;
        m_materials      = other.m_materials;
        m_materialGroups = other.m_materialGroups;
        m_userData |= 2;
        Share(other, *this);
    }

    MotionModifier::~MotionModifier() { Forget(*this); }

    const ::hkClass* MotionModifier::getClassType() const
    {
        static const auto* const cls = static_cast<const ::hkClass*>(platform::classes::ClassOf(kClassName));
        return cls;
    }

    void MotionModifier::update(const ::hkbContext& context, ::hkReal timestep)
    {
        CB_HITCH("MotionModifier::update");
        RE::Actor* actor = ActorOf(context.m_character);
        if (!actor) return;
        tuning::Published out;
        const auto        fields = tuning::Fields();
        /// @note A negative or non-finite member keeps the default: an authored node spells every member.
        const auto have = [&](std::size_t i) { return std::isfinite(m_values[i]) && m_values[i] >= 0.0f; };
        for (std::size_t i = 0; i < fields.size() && i < kControlsFirst; ++i)
            if (have(i)) out.profile.*fields[i].member = m_values[i] / fields[i].shown;
        if (have(kControlsFirst)) out.controls.turnRateScale = m_values[kControlsFirst];
        constexpr float kRad = 0.017453292f;
        tuning::Extras& x  = out.extras;
        float* const    to[] = { &x.attackTurnRate, &x.attackCommitTurnRate, &x.slopeSpeedDown, &x.slopeSpeedUp, &x.slidePullStart,
                                 &x.slidePullFull,  &x.walkSpeedScale,       &x.runSpeedScale,  &x.sideSpeedScale, &x.backSpeedScale };
        const float     unit[] = { kRad, kRad, 1.0f, 1.0f, kRad, kRad, 1.0f, 1.0f, 1.0f, 1.0f };
        static_assert(std::size(to) == kIntentFirst - kExtraFirst);
        for (std::size_t k = 0; k < std::size(to); ++k)
            if (have(kExtraFirst + k)) *to[k] = m_values[kExtraFirst + k] * unit[k];
        hky::locomotion::IntentRules& r = out.intent;
        float* const intent[] = { &r.moveEnter,   &r.moveExit,       &r.runEnter,   &r.runExit,    &r.commitTime,
                                  &r.commitLength, &r.turnFirstAngle, &r.gaitSettle, &r.pushRate,   &r.standingSpeed,
                                  &r.sweepWindow,  &r.sweepMinRate,   &r.snapStep,   &r.spinRate,   &r.spinHold };
        const float  intentUnit[] = { 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, kRad, 1.0f, 1.0f, 1.0f, 1.0f, kRad, kRad, kRad, 1.0f };
        static_assert(std::size(intent) == kValues - kIntentFirst);
        for (std::size_t k = 0; k < std::size(intent); ++k)
            if (have(kIntentFirst + k)) *intent[k] = m_values[kIntentFirst + k] * intentUnit[k];
        const Built built = BuiltOf(*this);
        out.rules         = built.doc;
        out.grips         = built.grips;
        /// @note NPCs always brace, until nav-ai has checked where they stand (grip-law.md).
        out.brace = !actor->IsPlayerRef() ? 1.0f : std::isfinite(m_brace) ? std::clamp(m_brace, 0.0f, 1.0f) : 0.0f;
        tuning::Publish(actor->GetFormID(), out, this);
    }

    bool MotionModifier::isValid(::hkStringPtr& errorString) const { return true; }

    ::hkbNode* MotionModifier::cloneNode(::hkbBehaviorGraph& rootBehavior) const { return new MotionModifier(*this); }

}  // namespace CB::feature::controller
