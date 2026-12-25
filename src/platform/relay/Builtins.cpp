// Builtins.cpp — the BUILT-IN primitive/function roster.
//
// ┌─────────────────────────────────────────────────────────────────────────────────────────────┐
// │ SEAM: this file is the roster branch. It implements CB's OAR-parity condition vocabulary as    │
// │ the two lower layers of the three-layer system (see ~/.claude/plans/setdata-conditional-       │
// │ framework.md §5/§5a):                                                                          │
// │   PRIMITIVES — the ONLY layer that reads game state; memoized once per (id,args) per eval pass. │
// │   FUNCTIONS  — PURE over primitives (`c.Primitive(...)`), never touch game state directly.      │
// │ Composition is free in the expression grammar, so we ship only value-returning + boolean       │
// │ functions and let the grammar do `< == && …`; we never add per-comparison functions.           │
// │                                                                                                │
// │ Cross-VR: game-state reads go through the versioned casts                                       │
// │ (AsActorValueOwner/AsMagicTarget/GetActorRuntimeData) CommonLib resolves per runtime.           │
// └─────────────────────────────────────────────────────────────────────────────────────────────┘
#include "Relay.h"
#include <PluginLogger.h>
#include <core/debug/Settings.h>

#include <hky/relay/DynamicClip.h>
#include <hky/relay/History.h>
#include <hky/relay/Surface.h>

#include <Common/Base/hkBase.h>
#include <Behavior/Behavior/BehaviorGraph/hkbBehaviorGraph.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace CB::platform::relay {

    namespace {

        // ── Hand convention ─────────────────────────────────────────────────────────────────────
        // Equipped-hand args: 1 = LEFT hand, anything else (0) = RIGHT hand. Matches GetEquippedObject's
        // bool leftHand and the OAR/DAR "Left hand" flag; the converter maps OAR's bool onto this.
        constexpr bool IsLeftHand(std::int32_t hand) { return hand == 1; }

        // ── MoveFlags bitfield ──────────────────────────────────────────────────────────────────
        // A single memoized snapshot of the actor's movement/pose state, so every Is<State>() predicate
        // reduces to one bit-test over ONE game-state read. The "…" in the spec's "MoveFlags(bitfield:
        // sneaking/running/sprinting/swimming/inAir/…)" — folded the pose/mount/vitals bits in here too
        // so those predicates stay pure-over-primitive without a primitive-per-flag sprawl.
        enum MoveBit : std::int32_t {
            kMB_Sneaking    = 1 << 0,
            kMB_Running     = 1 << 1,
            kMB_Sprinting   = 1 << 2,
            kMB_Swimming    = 1 << 3,
            kMB_InAir       = 1 << 4,
            kMB_Walking     = 1 << 5,
            kMB_Sitting     = 1 << 6,
            kMB_Sleeping    = 1 << 7,
            kMB_Mounted     = 1 << 8,
            kMB_Flying      = 1 << 9,
            kMB_BleedingOut = 1 << 10,
        };

        // ── Small shared helpers over memoized primitives (functions call these, never game state) ──
        bool KeywordArrayHas(const EvalContext& c, PrimId arrayPrim, const void* kw) {
            if (!kw || arrayPrim == PrimId::Invalid) return false;
            const Value v = c.Primitive(arrayPrim);
            for (const Value& e : v.arr)
                if (e.kw == kw) return true;
            return false;
        }

        bool FormArrayHas(const EvalContext& c, PrimId arrayPrim, const void* form) {
            if (!form || arrayPrim == PrimId::Invalid) return false;
            const Value v = c.Primitive(arrayPrim);
            for (const Value& e : v.arr)
                if (e.form == form) return true;
            return false;
        }

        std::int32_t MoveFlagsOf(const EvalContext& c) {
            static const PrimId kMoveFlags = LookupPrimitive("MoveFlags");
            return c.Primitive(kMoveFlags).AsInt();
        }

        // ═══════════════════════════════════════════════════════════════════════════════════════════
        //  PRIMITIVES  (game-state reads; memoized once per (id,args) per pass by the framework)
        // ═══════════════════════════════════════════════════════════════════════════════════════════

        // Keywords -> Keyword[]  (the actor's base/template keywords)
        Value Prim_Keywords(const EvalContext& c, std::span<const Value>) {
            auto& block = c.ArenaBlock();
            if (auto* actor = ActorOf(c))
                if (auto* npc = actor->GetActorBase())
                    for (RE::BGSKeyword* kw : npc->GetKeywords())
                        if (kw) block.push_back(KeywordValue(kw));
            return Value::Array(VType::KeywordArray, block);
        }

        // WornKeywords -> Keyword[]  (union of keywords across all worn armor pieces)
        Value Prim_WornKeywords(const EvalContext& c, std::span<const Value>) {
            auto& block = c.ArenaBlock();
            if (auto* actor = ActorOf(c)) {
                constexpr std::size_t kMaxSeen = 16;
                RE::TESObjectARMO* seenArmo[kMaxSeen] = {};   // dedup: multi-slot armor repeats across bits
                std::size_t seenN = 0;
                for (std::uint32_t bit = 0; bit < 32; ++bit) {
                    const auto slot = static_cast<RE::BGSBipedObjectForm::BipedObjectSlot>(1u << bit);
                    RE::TESObjectARMO* armo = actor->GetWornArmor(slot);
                    if (!armo) continue;
                    bool seen = false;
                    for (std::size_t i = 0; i < seenN; ++i)
                        if (seenArmo[i] == armo) { seen = true; break; }
                    if (seen) continue;
                    if (seenN < kMaxSeen) seenArmo[seenN++] = armo;
                    for (RE::BGSKeyword* kw : armo->GetKeywords())
                        if (kw) block.push_back(KeywordValue(kw));
                }
            }
            return Value::Array(VType::KeywordArray, block);
        }

        // EquippedForm(hand) -> Form
        Value Prim_EquippedForm(const EvalContext& c, std::span<const Value> a) {
            if (!ActorOf(c) || a.empty()) return FormValue(nullptr);
            return FormValue(ActorOf(c)->GetEquippedObject(IsLeftHand(a[0].AsInt())));
        }

        // EquippedType(hand) -> Int   (RE::WEAPON_TYPE: 0 = hand-to-hand/unarmed … 9 = crossbow; -1 = non-weapon)
        Value Prim_EquippedType(const EvalContext& c, std::span<const Value> a) {
            if (!ActorOf(c) || a.empty()) return Value::Int(0);
            RE::TESForm* form = ActorOf(c)->GetEquippedObject(IsLeftHand(a[0].AsInt()));
            if (!form) return Value::Int(0);   // empty hand = unarmed hand-to-hand
            if (auto* weap = form->As<RE::TESObjectWEAP>())
                return Value::Int(static_cast<std::int32_t>(weap->GetWeaponType()));
            return Value::Int(-1);             // equipped but not a weapon
        }

        // ActorValue(av) -> Float
        Value Prim_ActorValue(const EvalContext& c, std::span<const Value> a) {
            if (!ActorOf(c) || a.empty()) return Value::Float(0.0f);
            if (auto* avo = ActorOf(c)->AsActorValueOwner())
                return Value::Float(avo->GetActorValue(static_cast<RE::ActorValue>(a[0].AsInt())));
            return Value::Float(0.0f);
        }

        // ActorBase -> Form
        Value Prim_ActorBase(const EvalContext& c, std::span<const Value>) {
            return FormValue(ActorOf(c) ? ActorOf(c)->GetActorBase() : nullptr);
        }

        // Race -> Form
        Value Prim_Race(const EvalContext& c, std::span<const Value>) {
            return FormValue(ActorOf(c) ? ActorOf(c)->GetRace() : nullptr);
        }

        // Factions -> Form[]   (factions the actor is a member of, rank >= 0)
        Value Prim_Factions(const EvalContext& c, std::span<const Value>) {
            auto& block = c.ArenaBlock();
            if (auto* actor = ActorOf(c)) {
                std::vector<Value>* out = &block;
                actor->VisitFactions([out](RE::TESFaction* faction, std::int8_t rank) -> bool {
                    if (faction && rank >= 0) out->push_back(FormValue(faction));
                    return false;   // false = keep visiting
                });
            }
            return Value::Array(VType::FormArray, block);
        }

        // Perks -> Form[]   (the character-base perk roster; NOTE: runtime-added perks are not enumerated
        // here — HasPerk() is authoritative via the Actor::HasPerk read below).
        Value Prim_Perks(const EvalContext& c, std::span<const Value>) {
            auto& block = c.ArenaBlock();
            if (auto* actor = ActorOf(c)) {
                if (auto* base = actor->GetActorBase()) {
                    const RE::BGSPerkRankArray* pra = base;   // TESNPC -> TESActorBase -> BGSPerkRankArray
                    if (pra->perks)
                        for (std::uint32_t i = 0; i < pra->perkCount; ++i)
                            if (pra->perks[i].perk) block.push_back(FormValue(pra->perks[i].perk));
                }
            }
            return Value::Array(VType::FormArray, block);
        }

        // HasPerk(form) -> Int   (supporting predicate-primitive: authoritative incl. runtime-added perks)
        Value Prim_HasPerk(const EvalContext& c, std::span<const Value> a) {
            if (!ActorOf(c) || a.empty()) return Value::Int(0);
            auto* perk = FormOf(a[0]) ? FormOf(a[0])->As<RE::BGSPerk>() : nullptr;
            return Value::Int(perk && ActorOf(c)->HasPerk(perk) ? 1 : 0);
        }

        // Spells -> Form[]   (all spells the actor knows — base + added, via the engine visitor)
        Value Prim_Spells(const EvalContext& c, std::span<const Value>) {
            auto& block = c.ArenaBlock();
            if (auto* actor = ActorOf(c)) {
                struct Collector : RE::Actor::ForEachSpellVisitor {
                    std::vector<Value>* out = nullptr;
                    RE::BSContainer::ForEachResult Visit(RE::SpellItem* spell) override {
                        if (spell) out->push_back(FormValue(spell));
                        return RE::BSContainer::ForEachResult::kContinue;
                    }
                };
                Collector visitor;              // ForEachSpellVisitor is polymorphic → not an aggregate
                visitor.out = &block;
                actor->VisitSpells(visitor);
            }
            return Value::Array(VType::FormArray, block);
        }

        // MagicEffects -> Form[]   (base EffectSetting of every active effect)
        Value Prim_MagicEffects(const EvalContext& c, std::span<const Value>) {
            auto& block = c.ArenaBlock();
            if (auto* actor = ActorOf(c))
                if (auto* mt = actor->AsMagicTarget())
                    if (auto* list = mt->GetActiveEffectList())
                        for (RE::ActiveEffect* ae : *list)
                            if (ae)
                                if (auto* base = ae->GetBaseObject())
                                    block.push_back(FormValue(base));
            return Value::Array(VType::FormArray, block);
        }

        // MagicEffectKeywords -> Keyword[]   (union of keywords across active-effect base settings)
        Value Prim_MagicEffectKeywords(const EvalContext& c, std::span<const Value>) {
            auto& block = c.ArenaBlock();
            if (auto* actor = ActorOf(c))
                if (auto* mt = actor->AsMagicTarget())
                    if (auto* list = mt->GetActiveEffectList())
                        for (RE::ActiveEffect* ae : *list)
                            if (ae)
                                if (auto* base = ae->GetBaseObject())
                                    for (RE::BGSKeyword* kw : base->GetKeywords())
                                        if (kw) block.push_back(KeywordValue(kw));
            return Value::Array(VType::KeywordArray, block);
        }

        // Level -> Int
        Value Prim_Level(const EvalContext& c, std::span<const Value>) {
            return Value::Int(ActorOf(c) ? static_cast<std::int32_t>(ActorOf(c)->GetLevel()) : 0);
        }

        // Sex -> Int   (0 male, 1 female; -1 none)
        Value Prim_Sex(const EvalContext& c, std::span<const Value>) {
            if (auto* actor = ActorOf(c))
                if (auto* npc = actor->GetActorBase())
                    return Value::Int(static_cast<std::int32_t>(npc->GetSex()));
            return Value::Int(-1);
        }

        // MoveFlags -> Int   (see MoveBit above)
        Value Prim_MoveFlags(const EvalContext& c, std::span<const Value>) {
            std::int32_t flags = 0;
            if (auto* actor = ActorOf(c)) {
                if (auto* st = actor->AsActorState()) {
                    if (st->IsSneaking())    flags |= kMB_Sneaking;
                    if (st->IsRunning())     flags |= kMB_Running;
                    if (st->IsSprinting())   flags |= kMB_Sprinting;
                    if (st->IsSwimming())    flags |= kMB_Swimming;
                    if (st->IsWalking())     flags |= kMB_Walking;
                    if (st->IsFlying())      flags |= kMB_Flying;
                    if (st->IsBleedingOut()) flags |= kMB_BleedingOut;
                    const auto ss = st->GetSitSleepState();
                    if (ss == RE::SIT_SLEEP_STATE::kIsSitting)  flags |= kMB_Sitting;
                    if (ss == RE::SIT_SLEEP_STATE::kIsSleeping) flags |= kMB_Sleeping;
                }
                if (actor->IsInMidair()) flags |= kMB_InAir;
                if (actor->IsOnMount())  flags |= kMB_Mounted;
            }
            return Value::Int(flags);
        }

        // Weather -> Form
        Value Prim_Weather(const EvalContext&, std::span<const Value>) {
            auto* sky = RE::Sky::GetSingleton();
            return FormValue(sky ? sky->currentWeather : nullptr);
        }

        // GameTime -> Float   (current hour, 0..24)
        Value Prim_GameTime(const EvalContext&, std::span<const Value>) {
            auto* cal = RE::Calendar::GetSingleton();
            return Value::Float(cal ? cal->GetHour() : 0.0f);
        }

        // Mount -> Form
        Value Prim_Mount(const EvalContext& c, std::span<const Value>) {
            if (auto* actor = ActorOf(c)) {
                RE::NiPointer<RE::Actor> mount;
                if (actor->GetMount(mount) && mount)
                    return FormValue(mount.get());
            }
            return FormValue(nullptr);
        }

        // CombatState -> Int   (RE::ACTOR_COMBAT_STATE: 0 = none, 1 = in-combat)
        Value Prim_CombatState(const EvalContext& c, std::span<const Value>) {
            return Value::Int(ActorOf(c) && ActorOf(c)->IsInCombat() ? 1 : 0);
        }

        /// VoiceTimer -> Float
        /// @note Goes above 0 as a line's voice file starts and below it as it ends, NPC to NPC too (seen in play by CharTalk's log, 2026-12-21).
        Value Prim_VoiceTimer(const EvalContext& c, std::span<const Value>) {
            return Value::Float(ActorOf(c) ? ActorOf(c)->GetActorRuntimeData().voiceTimer : 0.0f);
        }

        /// DialogueEmotion -> Int   (RE::EmotionType)
        /// @note The game sets it and its value just before the line's voice starts, and leaves both when it ends.
        Value Prim_DialogueEmotion(const EvalContext& c, std::span<const Value>) {
            return Value::Int(ActorOf(c) ? static_cast<std::int32_t>(ActorOf(c)->GetActorRuntimeData().emotionType) : 0);
        }

        /// DialogueEmotionValue -> Int   (0 to 100)
        Value Prim_DialogueEmotionValue(const EvalContext& c, std::span<const Value>) {
            return Value::Int(ActorOf(c) ? static_cast<std::int32_t>(ActorOf(c)->GetActorRuntimeData().emotionValue) : 0);
        }

        // WeaponDrawn -> Bool   (weapons, spells or fists out; sheathing counts until they are away)
        Value Prim_WeaponDrawn(const EvalContext& c, std::span<const Value>) {
            return Value::Bool(ActorOf(c) && ActorOf(c)->AsActorState()->IsWeaponDrawn());
        }

        /// @return `name`'s declared hkbVariableInfo type in the actor's active root behavior graph, or
        ///         VARIABLE_TYPE_INVALID when that graph declares no such variable (or the actor has none)
        /// @note   The name is compared byte-exact. Cached per thread by (graph data, name) and re-checked against the
        ///         graph's name table on every hit, so a reloaded graph at a recycled address is never misread.
        std::int8_t RootVariableType(RE::Actor* actor, const char* name) {
            RE::BSTSmartPointer<RE::BSAnimationGraphManager> manager;
            if (!actor->GetAnimationGraphManager(manager) || !manager) return ::hkbVariableInfo::VARIABLE_TYPE_INVALID;
            /// @note activeGraph moved between runtimes (SE 0x98 / AE 0xA0): read through the versioned accessor.
            const std::uint32_t active = manager->GetRuntimeData().activeGraph;
            if (active >= manager->graphs.size()) return ::hkbVariableInfo::VARIABLE_TYPE_INVALID;
            const auto& graph = manager->graphs[active];
            if (!graph || !graph->behaviorGraph) return ::hkbVariableInfo::VARIABLE_TYPE_INVALID;
            /// @note CB's hkbBehaviorGraph is the exe's layout (cbmatch-proven): m_data at +0x88, as CommonLib's `data`.
            const auto* root = reinterpret_cast<const ::hkbBehaviorGraph*>(graph->behaviorGraph);
            const ::hkbBehaviorGraphData* data = root->m_data.val();
            if (!data || !data->m_stringData) return ::hkbVariableInfo::VARIABLE_TYPE_INVALID;
            const auto& names = data->m_stringData->m_variableNames;
            const auto& infos = data->m_variableInfos;
            const int   count = std::min(names.getSize(), infos.getSize());

            static thread_local std::unordered_map<const void*, std::unordered_map<const char*, int>> cache;
            auto&      slots = cache[data];
            const auto named = [&](int i) { return i >= 0 && i < count && std::strcmp(names[i].cString(), name) == 0; };
            if (const auto it = slots.find(name); it != slots.end() && (it->second < 0 || named(it->second)))
                return it->second < 0 ? ::hkbVariableInfo::VARIABLE_TYPE_INVALID : static_cast<::hkbVariableInfo::VariableType>(infos[it->second].m_type);
            int found = -1;
            for (int i = 0; i < count && found < 0; ++i)
                if (named(i)) found = i;
            slots[name] = found;
            return found < 0 ? ::hkbVariableInfo::VARIABLE_TYPE_INVALID : static_cast<::hkbVariableInfo::VariableType>(infos[found].m_type);
        }

        /// @brief DebugEntry(id) -> Bool, asked each pass: the debug page changes it in play.
        Value Prim_DebugEntry(const EvalContext&, std::span<const Value> a) {
            return Value::Bool(!a.empty() && a[0].type == VType::String && a[0].str && core::debug::On(a[0].str));
        }

        /// @brief GraphVar(name) -> the variable, typed by its declaration: Bool, Int or Float (0.0 when unreadable).
        /// @note  The context's VariableSource answers first. Otherwise the type comes from the root graph's declaration:
        ///        the engine's getters (BShkbAnimationGraph::GetGraphVariableInt/Float, AE 0x140bb6aa0 / 0x140bb69e0,
        ///        and the manager's variable cache before them) copy the raw 4-byte word whatever the type, so the word is
        ///        read once and reinterpreted here.
        /// @note  A variable the root graph does not declare (one a referenced behavior declares) is read as a float,
        ///        logged once per name: give such a variable its declaration in the root graph, or a VariableSource.
        Value Prim_GraphVar(const EvalContext& c, std::span<const Value> a) {
            if (a.empty() || a[0].type != VType::String || !a[0].str) return Value::Float(0.0f);
            const char* name = a[0].str;
            if (Value v; c.variables && c.variables->Read(name, v)) return v;
            if (!ActorOf(c)) return Value::Float(0.0f);

            std::int32_t word = 0;
            if (!ActorOf(c)->GetGraphVariableInt(RE::BSFixedString(name), word)) return Value::Float(0.0f);
            switch (RootVariableType(ActorOf(c), name)) {
                case ::hkbVariableInfo::VARIABLE_TYPE_BOOL:  return Value::Bool(word != 0);
                case ::hkbVariableInfo::VARIABLE_TYPE_INT8:
                case ::hkbVariableInfo::VARIABLE_TYPE_INT16:
                case ::hkbVariableInfo::VARIABLE_TYPE_INT32: return Value::Int(word);
                case ::hkbVariableInfo::VARIABLE_TYPE_REAL:  return Value::Float(std::bit_cast<float>(word));
                case ::hkbVariableInfo::VARIABLE_TYPE_INVALID: {
                    static std::mutex                      lock;
                    static std::unordered_set<const char*> warned;
                    bool                                   first = false;
                    {
                        std::scoped_lock guard(lock);
                        first = warned.insert(name).second;
                    }
                    if (first) LOG_WARN("[relay] GraphVar('{}'): the root behavior graph declares no such variable - read as a float", name);
                    return Value::Float(std::bit_cast<float>(word));
                }
                default: return Value::Float(0.0f);   ///< pointer / vector / quaternion: not a word value
            }
        }

        // Global(form) -> Float
        Value Prim_Global(const EvalContext&, std::span<const Value> a) {
            if (!a.empty() && a[0].form)
                if (auto* g = FormOf(a[0])->As<RE::TESGlobal>())
                    return Value::Float(g->value);
            return Value::Float(0.0f);
        }

        // FactionRank(faction) -> Int   (supporting primitive for the FactionRank() value-function; -2 = not in)
        Value Prim_FactionRank(const EvalContext& c, std::span<const Value> a) {
            if (!ActorOf(c) || a.empty()) return Value::Int(-2);
            auto* faction = FormOf(a[0]) ? FormOf(a[0])->As<RE::TESFaction>() : nullptr;
            if (!faction) return Value::Int(-2);
            const bool isPlayer = ActorOf(c)->GetFormID() == 0x14;
            return Value::Int(ActorOf(c)->GetFactionRank(faction, isPlayer));
        }

        // Location -> Form
        Value Prim_Location(const EvalContext& c, std::span<const Value>) {
            return FormValue(ActorOf(c) ? ActorOf(c)->GetCurrentLocation() : nullptr);
        }

        // LocationKeywords -> Keyword[]
        Value Prim_LocationKeywords(const EvalContext& c, std::span<const Value>) {
            auto& block = c.ArenaBlock();
            if (auto* actor = ActorOf(c))
                if (auto* loc = actor->GetCurrentLocation())
                    for (RE::BGSKeyword* kw : loc->GetKeywords())
                        if (kw) block.push_back(KeywordValue(kw));
            return Value::Array(VType::KeywordArray, block);
        }

        // Interior -> Int   (supporting primitive for IsInInterior(); 1 = interior cell)
        Value Prim_Interior(const EvalContext& c, std::span<const Value>) {
            if (auto* actor = ActorOf(c))
                if (auto* cell = actor->GetParentCell())
                    return Value::Int(cell->IsInteriorCell() ? 1 : 0);
            return Value::Int(0);
        }

        // Child -> Int   (supporting primitive for IsChild())
        Value Prim_Child(const EvalContext& c, std::span<const Value>) {
            return Value::Int(ActorOf(c) && ActorOf(c)->IsChild() ? 1 : 0);
        }

        // Unique -> Int   (supporting primitive for IsUnique(); base-flag)
        Value Prim_Unique(const EvalContext& c, std::span<const Value>) {
            if (auto* actor = ActorOf(c))
                if (auto* npc = actor->GetActorBase())
                    return Value::Int(npc->IsUnique() ? 1 : 0);
            return Value::Int(0);
        }

        // PlayerTeammate -> Int   (supporting primitive for IsPlayerTeammate())
        Value Prim_PlayerTeammate(const EvalContext& c, std::span<const Value>) {
            return Value::Int(ActorOf(c) && ActorOf(c)->IsPlayerTeammate() ? 1 : 0);
        }

        // ═══════════════════════════════════════════════════════════════════════════════════════════
        //  FUNCTIONS — value-returning (feed grammar comparisons like `GetAV(x) > 50`)
        // ═══════════════════════════════════════════════════════════════════════════════════════════

        Value Fn_GetAV(const EvalContext& c, std::span<const Value> a) {
            static const PrimId p = LookupPrimitive("ActorValue");
            if (a.empty()) return Value::Float(0.0f);
            const std::array<Value, 1> args{ a[0] };
            return Value::Float(c.Primitive(p, args).AsFloat());
        }

        Value Fn_Level(const EvalContext& c, std::span<const Value>) {
            static const PrimId p = LookupPrimitive("Level");
            return Value::Int(c.Primitive(p).AsInt());
        }

        Value Fn_GameTime(const EvalContext& c, std::span<const Value>) {
            static const PrimId p = LookupPrimitive("GameTime");
            return Value::Float(c.Primitive(p).AsFloat());
        }

        Value Fn_FactionRank(const EvalContext& c, std::span<const Value> a) {
            static const PrimId p = LookupPrimitive("FactionRank");
            if (a.empty()) return Value::Int(-2);
            const std::array<Value, 1> args{ a[0] };
            return Value::Int(c.Primitive(p, args).AsInt());
        }

        Value Fn_DebugOn(const EvalContext& c, std::span<const Value> a) {
            static const PrimId p = LookupPrimitive("DebugEntry");
            if (a.empty()) return Value::Bool(false);
            const std::array<Value, 1> args{ a[0] };
            return Value::Bool(c.Primitive(p, args).AsBool());
        }

        Value Fn_GraphVar(const EvalContext& c, std::span<const Value> a) {
            static const PrimId p = LookupPrimitive("GraphVar");
            if (a.empty()) return Value::Float(0.0f);
            const std::array<Value, 1> args{ a[0] };
            return c.Primitive(p, args);   ///< typed as declared: an INT32 compares exactly, past float precision
        }

        Value Fn_Global(const EvalContext& c, std::span<const Value> a) {
            static const PrimId p = LookupPrimitive("Global");
            if (a.empty()) return Value::Float(0.0f);
            const std::array<Value, 1> args{ a[0] };
            return Value::Float(c.Primitive(p, args).AsFloat());
        }

        // Random() -> Float in [0,1), STABLE per (actor, config) for the session (spec §5a, PINNED):
        // a naive rand() re-rolls every animation queue and strobes. Seed = hash(actor->formID, configId).
        // TODO(configId): EvalContext exposes no config id in Inc 1 — seed on formID alone for now; mix the
        // config id in once the eval context/instance carries it (Inc 2/3), so two configs on one actor
        // roll independently (matches OAR's per-(actor, submod) roll).
        Value Fn_Random(const EvalContext& c, std::span<const Value>) {
            std::uint64_t seed = ActorOf(c) ? ActorOf(c)->GetFormID() : 0u;
            // splitmix64 finalizer — good avalanche for a small integer seed.
            seed += 0x9E3779B97F4A7C15ull;
            seed = (seed ^ (seed >> 30)) * 0xBF58476D1CE4E5B9ull;
            seed = (seed ^ (seed >> 27)) * 0x94D049BB133111EBull;
            seed ^= seed >> 31;
            // top 24 bits → [0,1)
            return Value::Float(static_cast<float>(seed >> 40) / static_cast<float>(1u << 24));
        }

        // ═══════════════════════════════════════════════════════════════════════════════════════════
        //  FUNCTIONS — boolean predicates (pure over primitives)
        // ═══════════════════════════════════════════════════════════════════════════════════════════

        Value Fn_HasKeyword(const EvalContext& c, std::span<const Value> a) {
            static const PrimId p = LookupPrimitive("Keywords");
            return Value::Bool(!a.empty() && a[0].type == VType::Keyword && KeywordArrayHas(c, p, a[0].kw));
        }

        Value Fn_IsWornHasKeyword(const EvalContext& c, std::span<const Value> a) {
            static const PrimId p = LookupPrimitive("WornKeywords");
            return Value::Bool(!a.empty() && a[0].type == VType::Keyword && KeywordArrayHas(c, p, a[0].kw));
        }

        Value Fn_IsEquipped(const EvalContext& c, std::span<const Value> a) {
            static const PrimId p = LookupPrimitive("EquippedForm");
            if (a.size() < 2 || !a[0].form) return Value::Bool(false);
            const std::array<Value, 1> args{ a[1] };
            return Value::Bool(c.Primitive(p, args).form == a[0].form);
        }

        Value Fn_IsEquippedType(const EvalContext& c, std::span<const Value> a) {
            static const PrimId p = LookupPrimitive("EquippedType");
            if (a.size() < 2) return Value::Bool(false);
            const std::array<Value, 1> args{ a[1] };
            return Value::Bool(c.Primitive(p, args).AsInt() == a[0].AsInt());
        }

        Value Fn_IsEquippedHasKeyword(const EvalContext& c, std::span<const Value> a) {
            static const PrimId p = LookupPrimitive("EquippedForm");
            if (a.size() < 2 || a[0].type != VType::Keyword || !a[0].kw) return Value::Bool(false);
            const std::array<Value, 1> args{ a[1] };
            RE::TESForm* form = FormOf(c.Primitive(p, args));   // actor-state read via the memoized primitive
            if (!form) return Value::Bool(false);
            auto* kwf = form->As<RE::BGSKeywordForm>();       // pure form-data inspection
            return Value::Bool(kwf && kwf->HasKeyword(KeywordOf(a[0])));
        }

        Value Fn_IsActorBase(const EvalContext& c, std::span<const Value> a) {
            static const PrimId p = LookupPrimitive("ActorBase");
            return Value::Bool(!a.empty() && a[0].form && c.Primitive(p).form == a[0].form);
        }

        Value Fn_IsRace(const EvalContext& c, std::span<const Value> a) {
            static const PrimId p = LookupPrimitive("Race");
            return Value::Bool(!a.empty() && a[0].form && c.Primitive(p).form == a[0].form);
        }

        Value Fn_IsInFaction(const EvalContext& c, std::span<const Value> a) {
            static const PrimId p = LookupPrimitive("Factions");
            return Value::Bool(!a.empty() && FormArrayHas(c, p, a[0].form));
        }

        Value Fn_HasPerk(const EvalContext& c, std::span<const Value> a) {
            static const PrimId p = LookupPrimitive("HasPerk");
            if (a.empty()) return Value::Bool(false);
            const std::array<Value, 1> args{ a[0] };
            return Value::Bool(c.Primitive(p, args).AsInt() != 0);
        }

        Value Fn_HasSpell(const EvalContext& c, std::span<const Value> a) {
            static const PrimId p = LookupPrimitive("Spells");
            return Value::Bool(!a.empty() && FormArrayHas(c, p, a[0].form));
        }

        Value Fn_HasMagicEffect(const EvalContext& c, std::span<const Value> a) {
            static const PrimId p = LookupPrimitive("MagicEffects");
            return Value::Bool(!a.empty() && FormArrayHas(c, p, a[0].form));
        }

        Value Fn_HasMagicEffectWithKeyword(const EvalContext& c, std::span<const Value> a) {
            static const PrimId p = LookupPrimitive("MagicEffectKeywords");
            return Value::Bool(!a.empty() && a[0].type == VType::Keyword && KeywordArrayHas(c, p, a[0].kw));
        }

        Value Fn_IsFemale(const EvalContext& c, std::span<const Value>) {
            static const PrimId p = LookupPrimitive("Sex");
            return Value::Bool(c.Primitive(p).AsInt() == 1);
        }

        Value Fn_IsChild(const EvalContext& c, std::span<const Value>) {
            static const PrimId p = LookupPrimitive("Child");
            return Value::Bool(c.Primitive(p).AsInt() != 0);
        }

        Value Fn_IsUnique(const EvalContext& c, std::span<const Value>) {
            static const PrimId p = LookupPrimitive("Unique");
            return Value::Bool(c.Primitive(p).AsInt() != 0);
        }

        Value Fn_IsPlayerTeammate(const EvalContext& c, std::span<const Value>) {
            static const PrimId p = LookupPrimitive("PlayerTeammate");
            return Value::Bool(c.Primitive(p).AsInt() != 0);
        }

        // Movement/pose predicates — all one bit-test over the single memoized MoveFlags primitive.
        Value Fn_IsSneaking   (const EvalContext& c, std::span<const Value>) { return Value::Bool(MoveFlagsOf(c) & kMB_Sneaking); }
        Value Fn_IsRunning    (const EvalContext& c, std::span<const Value>) { return Value::Bool(MoveFlagsOf(c) & kMB_Running); }
        Value Fn_IsSprinting  (const EvalContext& c, std::span<const Value>) { return Value::Bool(MoveFlagsOf(c) & kMB_Sprinting); }
        Value Fn_IsSwimming   (const EvalContext& c, std::span<const Value>) { return Value::Bool(MoveFlagsOf(c) & kMB_Swimming); }
        Value Fn_IsInAir      (const EvalContext& c, std::span<const Value>) { return Value::Bool(MoveFlagsOf(c) & kMB_InAir); }
        Value Fn_IsMounted    (const EvalContext& c, std::span<const Value>) { return Value::Bool(MoveFlagsOf(c) & kMB_Mounted); }
        Value Fn_IsSitting    (const EvalContext& c, std::span<const Value>) { return Value::Bool(MoveFlagsOf(c) & kMB_Sitting); }
        Value Fn_IsSleeping   (const EvalContext& c, std::span<const Value>) { return Value::Bool(MoveFlagsOf(c) & kMB_Sleeping); }
        Value Fn_IsBleedingOut(const EvalContext& c, std::span<const Value>) { return Value::Bool(MoveFlagsOf(c) & kMB_BleedingOut); }
        Value Fn_IsFlying     (const EvalContext& c, std::span<const Value>) { return Value::Bool(MoveFlagsOf(c) & kMB_Flying); }
        /// @note The player's conversation, from either side: NPCs talking among themselves (a scene) are not in it.
        Value Fn_IsTalking(const EvalContext& c, std::span<const Value>) {
            auto*       actor  = ActorOf(c);
            const auto* topics = RE::MenuTopicManager::GetSingleton();
            if (!actor || !topics || !topics->menuOpen) return Value::Bool(false);
            return Value::Bool(actor->IsPlayerRef() || topics->speaker == actor->GetHandle());
        }

        constinit std::atomic<bool (*)(const RE::Actor*)> g_motionMatching{ nullptr };
        Value Fn_IsMotionMatching(const EvalContext& c, std::span<const Value>) {
            const auto asks = g_motionMatching.load(std::memory_order_acquire);
            return Value::Bool(asks && ActorOf(c) && asks(ActorOf(c)));
        }

        Value Fn_IsWeaponDrawn(const EvalContext& c, std::span<const Value>) {
            static const PrimId p = LookupPrimitive("WeaponDrawn");
            return Value::Bool(c.Primitive(p).AsBool());
        }

        Value Fn_IsInCombat(const EvalContext& c, std::span<const Value>) {
            static const PrimId p = LookupPrimitive("CombatState");
            return Value::Bool(c.Primitive(p).AsInt() != 0);
        }
        Value Fn_IsSpeaking(const EvalContext& c, std::span<const Value>) {
            static const PrimId p = LookupPrimitive("VoiceTimer");
            return Value::Bool(c.Primitive(p).AsFloat() > 0.0f);
        }
        Value Fn_DialogueEmotion(const EvalContext& c, std::span<const Value>) {
            static const PrimId p = LookupPrimitive("DialogueEmotion");
            return Value::Int(c.Primitive(p).AsInt());
        }
        Value Fn_DialogueEmotionValue(const EvalContext& c, std::span<const Value>) {
            static const PrimId p = LookupPrimitive("DialogueEmotionValue");
            return Value::Int(c.Primitive(p).AsInt());
        }

        Value Fn_IsInInterior(const EvalContext& c, std::span<const Value>) {
            static const PrimId p = LookupPrimitive("Interior");
            return Value::Bool(c.Primitive(p).AsInt() != 0);
        }

        Value Fn_IsCurrentWeather(const EvalContext& c, std::span<const Value> a) {
            static const PrimId p = LookupPrimitive("Weather");
            return Value::Bool(!a.empty() && a[0].form && c.Primitive(p).form == a[0].form);
        }

        // CurrentWeatherHasKeyword(kw) -> Bool
        // Registered for roster/expression completeness, but the engine's RE::TESWeather carries NO
        // keyword form — there is no weather-keyword data to test — so this is always false. (Weather
        // "type" is TESWeather::Data classification, not keywords.) The converter should not emit it.
        Value Fn_CurrentWeatherHasKeyword(const EvalContext&, std::span<const Value>) {
            return Value::Bool(false);
        }

        // IsInLocation(form) -> Bool   (current location IS the target, or a descendant of it via parentLoc)
        Value Fn_IsInLocation(const EvalContext& c, std::span<const Value> a) {
            static const PrimId p = LookupPrimitive("Location");
            if (a.empty() || !a[0].form) return Value::Bool(false);
            RE::TESForm* curForm = FormOf(c.Primitive(p));      // actor-state read via the memoized primitive
            auto* target = FormOf(a[0])->As<RE::BGSLocation>();
            auto* cur = curForm ? curForm->As<RE::BGSLocation>() : nullptr;
            for (; cur; cur = cur->parentLoc)                // walk the static parent chain (pure form data)
                if (cur == target) return Value::Bool(true);
            return Value::Bool(false);
        }

        Value Fn_LocationHasKeyword(const EvalContext& c, std::span<const Value> a) {
            static const PrimId p = LookupPrimitive("LocationKeywords");
            return Value::Bool(!a.empty() && a[0].type == VType::Keyword && KeywordArrayHas(c, p, a[0].kw));
        }

        /// @brief A bare name in an expression as a form: a FormKey (`Skyrim.esm|0x1CB87`), else an EditorID the game kept
        ///        (keywords, locations, globals...). A keyword comes back as a Keyword, any other form as a Form.
        /// @note  Resolved when an expression compiles, so it answers only once the data is loaded; before that every name
        ///        fails as it always did.
        bool ResolveArg(std::string_view token, Value& out) {
            RE::TESForm* form = nullptr;
            if (const auto key = ParseFormKey(token)) {
                if (auto* dh = RE::TESDataHandler::GetSingleton()) form = dh->LookupForm(key->id, key->plugin);
            } else {
                form = RE::TESForm::LookupByEditorID(token);
            }
            if (!form) return false;
            if (auto* keyword = form->As<RE::BGSKeyword>()) out = KeywordValue(keyword);
            else out = FormValue(form);
            return true;
        }

    }  // namespace

    void ProvideMotionMatching(bool (*asks)(const RE::Actor*)) { g_motionMatching.store(asks, std::memory_order_release); }

    void RegisterBuiltins() {
        using V = VType;
        static bool registered = false;
        if (std::exchange(registered, true)) return;
        SetWarnSink([](std::string_view message) { LOG_WARN("{}", message); });
        hky::relay::RegisterHistoryBuiltins();

        // ── Param type descriptors (static: the registry borrows the span) ──────────────────────────
        static constexpr std::array kP_Int      { V::Int };
        static constexpr std::array kP_Form      { V::Form };
        static constexpr std::array kP_String    { V::String };

        /// @note A function's signature is the catalog's (engine relay/Catalog.cpp); this file only binds implementations.
        const auto bind = [](std::string_view name, FunctionFn fn) {
            if (std::string err; !Bind(name, fn, err)) LOG_ERROR("[relay] {}", err);
        };

        // ── PRIMITIVES ──────────────────────────────────────────────────────────────────────────────
        RegisterPrimitive("Keywords",            V::KeywordArray, {},         &Prim_Keywords);
        RegisterPrimitive("WornKeywords",        V::KeywordArray, {},         &Prim_WornKeywords);
        RegisterPrimitive("EquippedForm",        V::Form,         kP_Int,     &Prim_EquippedForm);
        RegisterPrimitive("EquippedType",        V::Int,          kP_Int,     &Prim_EquippedType);
        RegisterPrimitive("ActorValue",          V::Float,        kP_Int,     &Prim_ActorValue);
        RegisterPrimitive("ActorBase",           V::Form,         {},         &Prim_ActorBase);
        RegisterPrimitive("Race",                V::Form,         {},         &Prim_Race);
        RegisterPrimitive("Factions",            V::FormArray,    {},         &Prim_Factions);
        RegisterPrimitive("Perks",               V::FormArray,    {},         &Prim_Perks);
        RegisterPrimitive("HasPerk",             V::Int,          kP_Form,    &Prim_HasPerk);   // supports HasPerk()
        RegisterPrimitive("Spells",              V::FormArray,    {},         &Prim_Spells);
        RegisterPrimitive("MagicEffects",        V::FormArray,    {},         &Prim_MagicEffects);
        RegisterPrimitive("MagicEffectKeywords", V::KeywordArray, {},         &Prim_MagicEffectKeywords);
        RegisterPrimitive("Level",               V::Int,          {},         &Prim_Level);
        RegisterPrimitive("Sex",                 V::Int,          {},         &Prim_Sex);
        RegisterPrimitive("MoveFlags",           V::Int,          {},         &Prim_MoveFlags);
        RegisterPrimitive("Weather",             V::Form,         {},         &Prim_Weather);
        RegisterPrimitive("GameTime",            V::Float,        {},         &Prim_GameTime);
        RegisterPrimitive("Mount",               V::Form,         {},         &Prim_Mount);
        RegisterPrimitive("CombatState",         V::Int,          {},         &Prim_CombatState);
        RegisterPrimitive("VoiceTimer",          V::Float,        {},         &Prim_VoiceTimer);       // supports IsSpeaking()
        RegisterPrimitive("DialogueEmotion",     V::Int,          {},         &Prim_DialogueEmotion);  // supports DialogueEmotion()
        RegisterPrimitive("DialogueEmotionValue", V::Int,         {},         &Prim_DialogueEmotionValue);  // supports DialogueEmotionValue()
        RegisterPrimitive("WeaponDrawn",         V::Bool,         {},         &Prim_WeaponDrawn);      // supports IsWeaponDrawn()
        RegisterPrimitive("GraphVar",            V::Float,        kP_String,  &Prim_GraphVar);
        RegisterPrimitive("DebugEntry",          V::Bool,         kP_String,  &Prim_DebugEntry);       // supports DebugOn()
        RegisterPrimitive("Global",              V::Float,        kP_Form,    &Prim_Global);
        RegisterPrimitive("FactionRank",         V::Int,          kP_Form,    &Prim_FactionRank); // supports FactionRank()
        RegisterPrimitive("Location",            V::Form,         {},         &Prim_Location);
        RegisterPrimitive("LocationKeywords",    V::KeywordArray, {},         &Prim_LocationKeywords);
        RegisterPrimitive("Interior",            V::Int,          {},         &Prim_Interior);        // supports IsInInterior()
        RegisterPrimitive("Child",               V::Int,          {},         &Prim_Child);           // supports IsChild()
        RegisterPrimitive("Unique",              V::Int,          {},         &Prim_Unique);          // supports IsUnique()
        RegisterPrimitive("PlayerTeammate",      V::Int,          {},         &Prim_PlayerTeammate);  // supports IsPlayerTeammate()

        // ── FUNCTIONS — value-returning ──────────────────────────────────────────────────────────────
        bind("GetAV", &Fn_GetAV);
        bind("Level", &Fn_Level);
        bind("GameTime", &Fn_GameTime);
        bind("FactionRank", &Fn_FactionRank);
        bind("GraphVar", &Fn_GraphVar);
        bind("DebugOn", &Fn_DebugOn);
        bind("Global", &Fn_Global);
        bind("Random", &Fn_Random);

        // ── FUNCTIONS — boolean predicates ───────────────────────────────────────────────────────────
        bind("HasKeyword", &Fn_HasKeyword);
        bind("IsWornHasKeyword", &Fn_IsWornHasKeyword);
        bind("IsEquipped", &Fn_IsEquipped);
        bind("IsEquippedType", &Fn_IsEquippedType);
        bind("IsEquippedHasKeyword", &Fn_IsEquippedHasKeyword);
        bind("IsActorBase", &Fn_IsActorBase);
        bind("IsRace", &Fn_IsRace);
        bind("IsInFaction", &Fn_IsInFaction);
        bind("HasPerk", &Fn_HasPerk);
        bind("HasSpell", &Fn_HasSpell);
        bind("HasMagicEffect", &Fn_HasMagicEffect);
        bind("HasMagicEffectWithKeyword", &Fn_HasMagicEffectWithKeyword);
        bind("IsSpeaking", &Fn_IsSpeaking);
        bind("DialogueEmotion", &Fn_DialogueEmotion);
        bind("DialogueEmotionValue", &Fn_DialogueEmotionValue);
        bind("IsFemale", &Fn_IsFemale);
        bind("IsChild", &Fn_IsChild);
        bind("IsUnique", &Fn_IsUnique);
        bind("IsPlayerTeammate", &Fn_IsPlayerTeammate);
        bind("IsSneaking", &Fn_IsSneaking);
        bind("IsMotionMatching", &Fn_IsMotionMatching);
        bind("IsRunning", &Fn_IsRunning);
        bind("IsSprinting", &Fn_IsSprinting);
        bind("IsSwimming", &Fn_IsSwimming);
        bind("IsInAir", &Fn_IsInAir);
        bind("IsMounted", &Fn_IsMounted);
        bind("IsSitting", &Fn_IsSitting);
        bind("IsSleeping", &Fn_IsSleeping);
        bind("IsBleedingOut", &Fn_IsBleedingOut);
        bind("IsFlying", &Fn_IsFlying);
        bind("IsTalking", &Fn_IsTalking);
        bind("IsInCombat", &Fn_IsInCombat);
        bind("IsWeaponDrawn", &Fn_IsWeaponDrawn);
        bind("IsInInterior", &Fn_IsInInterior);
        bind("IsCurrentWeather", &Fn_IsCurrentWeather);
        bind("CurrentWeatherHasKeyword", &Fn_CurrentWeatherHasKeyword);
        bind("IsInLocation", &Fn_IsInLocation);
        bind("LocationHasKeyword", &Fn_LocationHasKeyword);

        RegisterSurfaceBuiltins();
        SetArgResolver(&ResolveArg);

        for (const std::string_view name : Unbound()) LOG_ERROR("[relay] catalog function '{}' has no implementation: it never compiles", name);
    }

}  // namespace CB::platform::relay
