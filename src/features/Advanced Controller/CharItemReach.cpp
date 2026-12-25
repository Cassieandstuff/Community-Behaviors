#include "PCH.h"

#include "CharItemReach.h"

#include "CharDebugHud.h"
#include "CharFooted.h"
#include "CharGraph.h"
#include "CharHands.h"
#include "CharHeldItem.h"
#include "CharMotionMatching.h"
#include "CharMovementModel.h"

#include "features/Path/PathWalk.h"

#include <core/debug/Settings.h>
#include <core/ui/UiInput.h>
#include <platform/anim/FloatSlots.h>
#include <platform/game/Player.h>
#include <platform/hooks/hookslib.h>
#include <platform/physics/GameGraph.h>

#include <hky/locomotion/Pickup.h>
#include <hky/locomotion/Reach.h>
#include <hky/locomotion/WayWalk.h>

#include <PluginLogger.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <deque>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace CB::feature::controller::itemreach {

    namespace {

        namespace lc   = hky::locomotion;
        namespace ph   = hky::physics;
        namespace game = platform::game;
        namespace walk = CB::feature::path::walk;

        using Press     = platform::hooks::Override<&game::PlayerCharacter_ActivatePickRef>;
        using Pick      = platform::hooks::Override<&game::CrosshairPickData_Pick>;
        using CanTarget = platform::hooks::Override<&game::CrosshairPickData_CanTarget>;

        /// @brief Seconds her hand takes to go out to the item, eased, and to come back once it is taken.
        constexpr double kHandOut  = 0.3;
        constexpr double kHandBack = 0.3;
        /// @brief The palm this near the place (game units) touches it: the item is taken.
        constexpr float kTouch = 6.0f;
        /// @brief Seconds past the hand's way out after which it is taken however near the palm got: as far as her arm goes, until
        ///        her body helps (stages 3 and 5).
        constexpr double kGiveUp = 0.25;
        /// @brief She has moved this far from where the reach began: her hand no longer goes to the item, the item comes to it (Reach::fake).
        constexpr float kWalkedOff = 30.0f;

        /// @brief Seconds within which the pickup clip must be playing (its hand track read), else the graph has none and the hand goes alone.
        /// @note  Three graph updates of it go to the events on the way: she has arrived, she is held, the clip starts.
        constexpr double kPoseIn = 0.45;
        /// @brief Seconds after which a clip that never says it touched is done with: the latest touch is at 0.85.
        constexpr double kPoseMost = 1.3;
        /// @brief Seconds from the touch to the clip's end, and to setting off for the next item instead.
        constexpr double kRises = 1.4, kNext = 0.2;
        /// @brief Seconds a hand takes to bring what it took behind her hip when its clip was cut short, or there was none; and to come back from there.
        constexpr double kStows = 0.55, kFromHip = 0.25;
        /// @brief Where that is, off the pelvis: out to the hand's own side, ahead, up. The pickup clips' own, 1.6 to 1.7 s in, all fourteen alike.
        constexpr ph::Vec3 kHip{ 19.5f, -17.7f, 3.4f };
        /// @brief What its way there bends towards: straight, it would go through her.
        constexpr ph::Vec3 kBeside{ 34.0f, 8.0f, 4.0f };
        /// @brief Seconds in which her hands are asked free when both hold something, and after which it is not waited for any longer.
        constexpr float  kFreeIn   = 0.8f;
        constexpr double kSheathes = 1.5;
        /// @brief Seconds what she took stays in her hand at the most: the clips say when it is stowed, 0.9 to 1 after the touch.
        constexpr double kHolds = 1.3;
        /// @brief Seconds an item waits for her to come down from a jump, or off a move, before it is taken from there.
        constexpr double kLands = 2.0;
        /// @brief Seconds the graph needs between one pickup's end and the next one's start: a state does not go over into itself.
        constexpr double kBetween = 0.15;
        /// @brief Sneaking she plays only the clips that keep her down; higher up the hand goes alone, out of the crouch.
        constexpr float kSneakMost = 62.0f;
        /// @brief Seconds the world's answer is waited for, and a whole walk.
        constexpr double kAnswerBy = 0.5, kWalkMost = 15.0;
        /// @brief An item moved this far since its spot was found is asked about again, this many times.
        constexpr float kMoved = 15.0f;
        constexpr int   kAsks  = 3;
        constexpr std::size_t kQueue = 12;

        /// @brief What the pickup clips say (Advanced Locomotion's inject/Pickups.json): how far each hand belongs to the item, and the touch.
        const platform::anim::FloatSlotId s_handSlot[2] = { platform::anim::AskFloatSlot("Interact:HandL"), platform::anim::AskFloatSlot("Interact:HandR") };
        const platform::anim::FloatSlotId s_takeSlot    = platform::anim::AskFloatSlot("Interact:Take");

        /// @brief Seconds an empty selection is ridden out: pickers that run every frame leave gaps.
        constexpr double kKeepSelection = 0.1;
        /// @brief From the wrist to the middle of the palm (the hand IK data's handOffsetLS).
        constexpr float kPalm = 3.8f;
        constexpr int   kMaxDepth = 10;

        /// @brief Where on an object the hand goes, and what said so.
        struct Handle {
            ph::Vec3      at;
            lc::HandleBox box;
            bool          hasBox = false;
            bool          fixed  = false;   ///< `at` is the place itself; else it is the box's point nearest the hand
            const char*   source = "";      ///< a literal
        };

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        ph::Vec3 V(const RE::NiPoint3& p) { return { p.x, p.y, p.z }; }
        ph::Vec3 V(const RE::hkVector4& v)
        {
            alignas(16) float f[4];
            _mm_store_ps(f, v.quad);
            return { f[0], f[1], f[2] };
        }
        bool Finite(const ph::Vec3& p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }

        /// @brief Whether `ref` is something a hand picks up: it goes into the inventory.
        /// @note  A light counts only when it can be carried: IsInventoryObject says yes to every one.
        bool IsItem(const RE::TESObjectREFR& ref)
        {
            const RE::TESBoundObject* base = ref.GetBaseObject();
            if (!base || !base->IsInventoryObject()) return false;
            if (const auto* light = base->As<RE::TESObjectLIGH>()) return light->CanBeCarried();
            return true;
        }

        /// @brief The collision body under `object` on its largest node (an object can carry small extra ones).
        void FindBody(RE::NiAVObject* object, int depth, float& radius, const RE::hkpWorldObject*& body)
        {
            if (!object || depth > kMaxDepth) return;
            if (RE::NiCollisionObject* collision = object->collisionObject.get())
                if (const RE::bhkNiCollisionObject* bhk = collision->AsBhkNiCollisionObject(); bhk && bhk->body)
                    if (const auto* world = static_cast<const RE::hkpWorldObject*>(bhk->body->referencedObject.get());
                        world && world->GetShape() && world->collidable.motion && (!body || object->worldBound.radius > radius)) {
                        radius = object->worldBound.radius;
                        body   = world;
                    }
            if (RE::NiNode* node = object->AsNode())
                for (const auto& child : node->GetChildren()) FindBody(child.get(), depth + 1, radius, body);
        }

        /// @brief The shape's own box, turned and placed as the body is.
        /// @note  The shape is measured unturned, so the box fits a sword lying askew; its world AABB would not.
        /// @note  The body's transform is read without the world's lock: a step running now can only misplace what is drawn
        ///        for a frame.
        bool BodyBox(const RE::hkpWorldObject& body, lc::HandleBox& out)
        {
            RE::hkTransform still;
            still.rotation.col0 = RE::hkVector4(1.0f, 0.0f, 0.0f, 0.0f);
            still.rotation.col1 = RE::hkVector4(0.0f, 1.0f, 0.0f, 0.0f);
            still.rotation.col2 = RE::hkVector4(0.0f, 0.0f, 1.0f, 0.0f);
            RE::hkAabb local;
            body.GetShape()->GetAabbImpl(still, 0.0f, local);
            const ph::Vec3 lo = V(local.min), hi = V(local.max);
            if (!Finite(lo) || !Finite(hi) || hi.x < lo.x || hi.y < lo.y || hi.z < lo.z) return false;

            const RE::hkTransform& t = static_cast<const RE::hkMotionState*>(body.collidable.motion)->transform;
            constexpr float        k = ph::kHavokToGame;
            const ph::Vec3         mid{ 0.5f * (lo.x + hi.x), 0.5f * (lo.y + hi.y), 0.5f * (lo.z + hi.z) };
            out.axes = { V(t.rotation.col0), V(t.rotation.col1), V(t.rotation.col2) };
            const ph::Vec3 at = V(t.translation);
            out.centre = { (at.x + out.axes[0].x * mid.x + out.axes[1].x * mid.y + out.axes[2].x * mid.z) * k,
                           (at.y + out.axes[0].y * mid.x + out.axes[1].y * mid.y + out.axes[2].y * mid.z) * k,
                           (at.z + out.axes[0].z * mid.x + out.axes[1].z * mid.y + out.axes[2].z * mid.z) * k };
            out.half   = { 0.5f * (hi.x - lo.x) * k, 0.5f * (hi.y - lo.y) * k, 0.5f * (hi.z - lo.z) * k };
            return Finite(out.centre);
        }

        /// @brief The record's own bounds (OBND), placed as the mesh is.
        /// @return False for a record that states none (many armours and foods).
        bool RecordBox(const RE::TESBoundObject& base, const RE::NiTransform& t, lc::HandleBox& out)
        {
            const auto&    b = base.boundData;
            const ph::Vec3 lo{ static_cast<float>(b.boundMin.x), static_cast<float>(b.boundMin.y), static_cast<float>(b.boundMin.z) };
            const ph::Vec3 hi{ static_cast<float>(b.boundMax.x), static_cast<float>(b.boundMax.y), static_cast<float>(b.boundMax.z) };
            if (lo == hi) return false;
            const RE::NiPoint3 mid{ 0.5f * (lo.x + hi.x), 0.5f * (lo.y + hi.y), 0.5f * (lo.z + hi.z) };
            out.centre = V(t.translate + t.rotate * (mid * t.scale));
            out.axes   = { V(t.rotate * RE::NiPoint3{ 1.0f, 0.0f, 0.0f }), V(t.rotate * RE::NiPoint3{ 0.0f, 1.0f, 0.0f }),
                           V(t.rotate * RE::NiPoint3{ 0.0f, 0.0f, 1.0f }) };
            out.half   = { 0.5f * std::fabs(hi.x - lo.x) * t.scale, 0.5f * std::fabs(hi.y - lo.y) * t.scale, 0.5f * std::fabs(hi.z - lo.z) * t.scale };
            return Finite(out.centre);
        }

        /// @brief Where `ref` is taken hold of. Read again every frame, never kept: what it names may be moving.
        /// @note  A handle authored in the mesh comes before all of these, once its node's name is settled.
        bool HandleOf(const RE::TESObjectREFR& ref, RE::NiAVObject& root, Handle& out)
        {
            const RE::TESBoundObject* base = ref.GetBaseObject();
            float                     radius = 0.0f;
            const RE::hkpWorldObject* body   = nullptr;
            FindBody(&root, 0, radius, body);
            if (body && BodyBox(*body, out.box)) out.hasBox = true, out.source = "collision";
            else if (base && RecordBox(*base, root.world, out.box)) out.hasBox = true, out.source = "record bounds";
            else if (root.worldBound.radius > 0.0f) {
                /// @note The cube inside the sphere: the sphere's own near side is usually in the air.
                const float half = root.worldBound.radius * 0.577f;
                out.box          = {};
                out.box.centre   = V(root.worldBound.center);
                out.box.half     = { half, half, half };
                out.hasBox = true, out.source = "mesh sphere";
            }
            /// @note A weapon's mesh is modelled round its grip: its origin is where the hand holds it when drawn.
            if (base && base->Is(RE::FormType::Weapon)) {
                out.at    = V(root.world.translate);
                out.fixed = true, out.source = "weapon grip";
            }
            return out.hasBox || out.fixed;
        }

        bool Drawn(const RE::Actor& player) { return player.AsActorState()->IsWeaponDrawn(); }

        /// @brief Which hands hold nothing that keeps them from taking an item, her weapons being `drawn` or away.
        /// @note  A shield and a torch are in the left hand whether or not weapons are drawn; a spell holds nothing.
        /// @note  A two-handed weapon is in one hand between blows: a bow in the left, every other in the right. That is where the game hangs them (on
        ///        SHIELD and on WEAPON: 0x140283190, 1.6.1170); which hand it says they are equipped in does not tell.
        std::array<bool, 2> FreeHands(const RE::Actor& player, bool drawn)
        {
            const std::array<const RE::TESForm*, 2> held{ player.GetEquippedObject(true), player.GetEquippedObject(false) };
            std::array<bool, 2>                     free{ true, true };
            if (held[0] && (held[0]->Is(RE::FormType::Armor) || held[0]->Is(RE::FormType::Light))) free[0] = false;
            if (!drawn) return free;
            for (std::size_t h = 0; h < 2; ++h) {
                const auto* w = held[h] ? held[h]->As<RE::TESObjectWEAP>() : nullptr;
                if (!w || w->IsHandToHandMelee()) continue;
                const bool twoHanded = w->IsTwoHandedSword() || w->IsTwoHandedAxe() || w->IsCrossbow();
                free[w->IsBow() ? 0 : twoHanded ? 1 : h] = false;
            }
            return free;
        }

        /// @brief Since when she has been putting her weapons away for an item, both hands having been full. Main thread only.
        std::optional<double>& Puts()
        {
            static std::optional<double> since;
            return since;
        }

        /// @brief Body for the player, her weapons on their way back counting as away: she goes to the item meanwhile (Ready waits for the hand itself).
        bool BodyOf(RE::PlayerCharacter& player, lc::ReachBody& out)
        {
            if (!Body(player, out)) return false;
            if (Puts()) out.free = FreeHands(player, false);
            return true;
        }

        hud::Point Draw(const ph::Vec3& p) { return { p.x / ph::kHavokToGame, p.y / ph::kHavokToGame, p.z / ph::kHavokToGame }; }

        struct Selection {
            RE::ObjectRefHandle ref;
            double              seenAt = -1.0e9;
            lc::Hand            hand   = lc::Hand::None;
        };

        /// @brief A pickup held while her hand goes out. Main thread only: the press and Tick both run there.
        struct Reach {
            RE::ObjectRefHandle ref;
            double              startedAt = 0.0;
            ph::Vec3            feet;
            lc::Hand            hand = lc::Hand::None;
            ph::Vec3            at;                  ///< where the palm goes, updated each frame
            ph::Vec3            on;                  ///< the place on the item: `at`, unless it is faked
            float               miss = -1.0f;        ///< how far the palm is from it now; -1 unknown
            bool                active = false;
            bool                posed  = false;      ///< a pickup clip was asked for: its tracks say where the hand is on its way, and when it touches
            bool                plays  = false;      ///< ... and has been seen to play
            bool                fake   = false;      ///< the item is out of her reach: the hand goes where the clip's own does, and the item is put in it
            float               high   = 0.0f;       ///< the height the clip is for
        };

        enum class Phase : std::uint8_t {
            Idle,
            Asks,      ///< where to stand is being worked out (the graph's CB_InteractPath, Go)
            Goes,      ///< she is led there, and turned
            Frees,     ///< she takes it from where she is, once the hand for it is free (Ready)
            Reaches,   ///< the hand goes out (Settle)
            Rises,     ///< taken: the clip plays out, or the next one starts
        };

        /// @brief The phase, for who only wants to know whether there is anything to do.
        std::atomic<Phase> g_phase{ Phase::Idle };
        /// @brief Whether a pickup had her or an arm at the end of the last Tick (Claims).
        /// @note  The phase is in it too: it goes Idle a moment before the hand it leaves on its way is stated.
        std::atomic<bool> g_claims{ false };

        /// @brief The presses not taken yet, the first one in hand. Main thread only.
        struct Queue {
            std::deque<RE::ObjectRefHandle> items;
            double                          since = 0.0;   ///< the phase's start
            int                             asks  = 0;
            ph::Vec3                        lay;           ///< where the item was when its spot was asked for
            bool                            ended = false; ///< Rises: the clip has been told to end
            std::optional<double>           waits;         ///< since when the first one has waited for her to land
            lc::Hand                        last = lc::Hand::None;   ///< the hand that took the last one: with both free it is the other's turn
            const char*                     why  = "";     ///< Frees: why from where she is (a literal)
        };
        Queue& Q()
        {
            static Queue q;
            return q;
        }

        /// @brief The hand that goes back once the item is taken (or lost).
        struct Return {
            lc::Hand hand = lc::Hand::None;
            ph::Vec3 at;
            float    weight = 0.0f;
            double   at0    = -1.0e9;
        };

        /// @brief A hand bringing what it took behind her hip, the clip that would have done it having been cut short.
        struct Stow {
            bool     on = false;
            ph::Vec3 from;                 ///< where it set out: out to its own side, ahead and up, off the pelvis
            float    weight = 0.0f;        ///< how far the hand was not the pose's then
            double   at     = -1.0e9;
        };
        std::array<Stow, 2>& Stows()
        {
            static std::array<Stow, 2> s;
            return s;
        }

        /// @brief What Hands puts over CharHands' answer: written by Tick on the main thread, read by the movement update.
        struct HandOut {
            struct Aim {
                ph::Vec3 at;
                float    weight = 0.0f;
            };
            std::mutex         lock;
            std::array<Aim, 2> hand;
            bool               yields = false;   ///< a move or a hold has her: a hand it wants more is its own
        };

        /// @brief What is queued, for the game's pick to leave out: written by Tick, read where the game picks.
        struct Hidden {
            std::mutex                       lock;
            std::vector<RE::ObjectRefHandle> items;
        };
        Hidden& Hides()
        {
            static Hidden h;
            return h;
        }

        /// @brief What the last press did, for the HUD.
        struct LastPress {
            const char* what = "";
            double      at   = -1.0e9;
        };

        Selection& Sel()
        {
            static Selection s;
            return s;
        }
        Reach& Pending()
        {
            static Reach r;
            return r;
        }
        LastPress& Last()
        {
            static LastPress l;
            return l;
        }
        Return& Back()
        {
            static Return b;
            return b;
        }
        HandOut& Out()
        {
            static HandOut o;
            return o;
        }
        /// @brief 0 to 1, slow at both ends.
        float Ease(double t)
        {
            const float x = static_cast<float>(std::clamp(t, 0.0, 1.0));
            return x * x * (3.0f - 2.0f * x);
        }
        void Note(const char* what) { Last() = { what, Now() }; }

        /// @brief Note, and in the log too: how a pickup or the queue ended.
        void Say(const char* what)
        {
            static int lines = 0;
            if (lines++ < 400) LOG_INFO("item reach: {}", what);
            Note(what);
        }

        /// @brief True while Finish calls the press itself, so OnPress lets it through.
        bool g_passing = false;

        /// @brief How a hand would take `ref`: the body, the place on it, the hand.
        struct Look {
            lc::ReachBody body;
            Handle        handle;
            lc::HandPick  pick;
            lc::Hand      from = lc::Hand::None;   ///< the hand, or with none the nearer side's
            ph::Vec3      at;
        };

        bool LookAt(RE::PlayerCharacter& player, RE::TESObjectREFR& ref, lc::Hand last, Look& out)
        {
            if (ref.IsDeleted() || ref.IsDisabled() || !IsItem(ref)) return false;
            const RE::NiPointer<RE::NiAVObject> root(ref.Get3D());
            if (!root || !BodyOf(player, out.body) || !HandleOf(ref, *root, out.handle)) return false;
            /// @note The hand is chosen by the object as a whole, then the place on it by the hand that comes.
            out.pick = lc::PickHand(out.body, out.handle.fixed ? out.handle.at : out.handle.box.centre, last);
            /// @note With no hand, the place as the nearer shoulder would take it, so there is still something to look at.
            out.from = out.pick.hand != lc::Hand::None ? out.pick.hand : out.pick.angle > 0.0f ? lc::Hand::Right : lc::Hand::Left;
            out.at   = out.handle.fixed ? out.handle.at : lc::NearestOn(out.handle.box, out.body.shoulder[static_cast<std::size_t>(out.from)]);
            return true;
        }

        /// @brief Since when something but her feet has had her (OffFeet), as Tick saw it.
        std::optional<double>& OffSince()
        {
            static std::optional<double> at;
            return at;
        }

        /// @return nullptr when a press on `ref` sends her to it, `look` then saying how it lies; else why it is taken at once (a literal).
        const char* WhyAtOnce(RE::PlayerCharacter& player, RE::TESObjectREFR& ref, Look& look)
        {
            if (const auto* camera = RE::PlayerCamera::GetSingleton(); camera && camera->IsInFirstPerson()) return "first person";
            if (player.IsOnMount()) return "on a horse";
            if (player.AsActorState()->IsSwimming()) return "swimming";
            if (player.IsInCombat()) return "in combat";
            /// @note A vault is over in a moment and waited for (Begin). On a hold there is no pickup to play: it'd take a hand off it.
            if (const auto& off = OffSince(); off && Now() - *off >= kLands) return "climbing";
            Selection& sel = Sel();
            if (!LookAt(player, ref, sel.ref == ref.GetHandle() ? sel.hand : lc::Hand::None, look)) return "not an item, or not loaded";
            return nullptr;
        }

        /// @brief Why she can't be led about now, with only what is in reach of her as she stands left to take; nullptr when she can.
        const char* WhyStays(RE::PlayerCharacter& player)
        {
            move::Snapshot snap;
            if (!move::Current(snap)) return "CB does not move her now";
            if (player.IsInMidair()) return "she is not on open ground";
            if (player.AsActorState()->GetSitSleepState() != RE::SIT_SLEEP_STATE::kNormal) return "sitting";
            return nullptr;
        }

        /// @brief The graph's CB_InteractPath on, to walk her to IN_Target, or off.
        /// @return False when her graph has none (an older Advanced Locomotion): then nothing answers, and she takes it from where she is.
        bool Go(bool on)
        {
            static bool was = false;
            if (!on && !was) return true;
            was          = on;
            auto* player = RE::PlayerCharacter::GetSingleton();
            const bool has = player && SetGraphBool(player, "IN_Walk", on);
            static bool told = false;
            if (!has && !std::exchange(told, true)) LOG_WARN("item reach: her graph has no IN_Walk, so nothing walks her to an item: is Advanced Locomotion older than this?");
            return has;
        }

        void SetPhase(Phase p, double now)
        {
            Q().since = now;
            /// @note Taken, or dropped: her graph lets go of her (CB_Attach). The clip has its own end (EndPose).
            if (g_phase.load(std::memory_order_acquire) == Phase::Reaches && (p == Phase::Idle || p == Phase::Rises))
                if (auto* player = RE::PlayerCharacter::GetSingleton()) platform::physics::GameGraph(player).SendEvent("Interact:Done");
            if (p == Phase::Idle) Q().last = lc::Hand::None, Puts().reset();
            if (p == Phase::Idle) walk::End();
            else if (p == Phase::Rises) walk::Begin(), walk::Rest();
            else walk::Begin();
            if (p == Phase::Idle || p == Phase::Rises) Go(false);
            g_phase.store(p, std::memory_order_release);
        }

        /// @brief Takes `handle`'s item now, by the game's own press (its perk choice menus and sounds), whatever is selected by then: the press asks
        ///        only for the selection, which is this item while it runs.
        void Take(RE::PlayerCharacter& player, RE::ObjectRefHandle handle, const char* how)
        {
            const RE::NiPointer<RE::TESObjectREFR> ref = handle.get();
            if (!ref || ref->IsDeleted() || ref->IsDisabled() || !ref->GetParentCell()) return Say("gone before her hand came");
            if (auto* pick = RE::CrosshairPickData::GetSingleton()) {
                const RE::ObjectRefHandle selected = std::exchange(pick->target[0], handle);
                g_passing                          = true;
                game::PlayerCharacter_ActivatePickRef(&player);
                g_passing       = false;
                pick->target[0] = selected;
            } else {
                ref->ActivateRef(&player, 0, nullptr, ref->extraList.GetCount(), false);
            }
            Say(how);
        }

        /// @brief The pickup clip stands still while the game is paused (a book taken opens to be read), so what is timed against it waits too.
        void SkipPause(double now)
        {
            constexpr double kPause = 0.25;   ///< seconds between two frames that are no slow frame
            static double    last   = now;
            const double     gone   = now - std::exchange(last, now);
            if (gone <= kPause) return;
            for (double* at : { &Q().since, &Pending().startedAt, &Back().at0, &Stows()[0].at, &Stows()[1].at }) *at = (std::min)(*at + gone, now);
            for (std::optional<double>* at : { &Q().waits, &Puts(), &OffSince() })
                if (*at) **at = (std::min)(**at + gone, now);
            helditem::Skip(gone);
        }

        /// @brief The pickup clip's own track for the reaching hand; with no clip, out in kHandOut.
        float Outward(const Reach& r, double now)
        {
            if (r.plays) return std::clamp(platform::anim::PlayerFloat(s_handSlot[static_cast<std::size_t>(r.hand)]).value_or(0.0f), 0.0f, 1.0f);
            return r.posed ? 0.0f : Ease((now - r.startedAt) / kHandOut);
        }

        /// @brief How far the hand coming back is still where it took the item; 0 when it is not `hand`.
        float Lingers(lc::Hand hand, double now)
        {
            const Return& b = Back();
            return b.hand == hand && now - b.at0 < kHandBack ? b.weight * (1.0f - Ease((now - b.at0) / kHandBack)) : 0.0f;
        }

        /// @brief Her pelvis and the way she faces: what a hand going behind her hip is carried along with.
        struct Hips {
            ph::Vec3 at;
            float    s = 0.0f, c = 1.0f;
        };
        std::optional<Hips> HipsOf(RE::PlayerCharacter& player)
        {
            static const RE::BSFixedString kPelvis("NPC Pelvis [Pelv]");
            RE::NiAVObject*                root   = player.Get3D(false);
            const RE::NiAVObject*          pelvis = root ? root->GetObjectByName(kPelvis) : nullptr;
            if (!pelvis) return std::nullopt;
            return Hips{ V(pelvis->world.translate), std::sin(player.GetAngleZ()), std::cos(player.GetAngleZ()) };
        }
        float    SideOf(std::size_t hand) { return hand == 0 ? -1.0f : 1.0f; }
        ph::Vec3 OffHips(const Hips& h, std::size_t hand, const ph::Vec3& p)
        {
            const float x = p.x - h.at.x, y = p.y - h.at.y;
            return { SideOf(hand) * (x * h.c - y * h.s), x * h.s + y * h.c, p.z - h.at.z };
        }
        ph::Vec3 ByHips(const Hips& h, std::size_t hand, const ph::Vec3& off)
        {
            const float right = SideOf(hand) * off.x;
            return { h.at.x + off.y * h.s + right * h.c, h.at.y + off.y * h.c - right * h.s, h.at.z + off.z };
        }

        std::optional<ph::Vec3> PalmOf(RE::PlayerCharacter& player, std::size_t hand)
        {
            static const RE::BSFixedString kBones[2] = { "NPC L Hand [LHnd]", "NPC R Hand [RHnd]" };
            RE::NiAVObject*                root      = player.Get3D(false);
            const RE::NiAVObject*          bone      = root ? root->GetObjectByName(kBones[hand]) : nullptr;
            if (!bone) return std::nullopt;
            const RE::NiPoint3 palm{ hand ? 0.16f : -0.16f, -0.04f, kPalm };
            return V(bone->world.rotate * (palm * bone->world.scale) + bone->world.translate);
        }

        /// @brief What `hand` holds goes behind her hip by the hand alone, no clip being there to bring it: the other hand can go out meanwhile.
        /// @param weight how far the hand is not the pose's now
        /// @return False when it holds nothing.
        bool PutBehind(RE::PlayerCharacter& player, lc::Hand hand, float weight, double now)
        {
            if (hand == lc::Hand::None || !helditem::Holds(hand)) return false;
            const auto i    = static_cast<std::size_t>(hand);
            const auto hips = HipsOf(player);
            const auto palm = PalmOf(player, i);
            if (!hips || !palm) return helditem::Leave(hand, now + kHandBack), false;
            Stows()[i] = { true, OffHips(*hips, i, *palm), weight, now };
            helditem::Leave(hand, now + kStows);
            return true;
        }

        /// @brief Both hands full: her weapons go away, as they do for a leap to a hold, and stay away. A shield stays on her arm and a torch in her
        ///        hand, so it is the right that this frees, or both.
        /// @return Whether she began to just now.
        bool PutAway(RE::PlayerCharacter& player, double now)
        {
            std::optional<double>& puts = Puts();
            if (puts || !Drawn(player)) return false;
            const auto free = FreeHands(player, true);
            if (free[0] || free[1]) return false;
            puts = now;
            motion::FreeHands(&player, kFreeIn);
            Say("her hands are full: she puts her weapons away");
            return true;
        }

        /// @brief Whether `hand` can go out now: it is not busy with what it took last, and her weapon is out of it, or has been waited for long enough.
        bool Ready(const RE::PlayerCharacter& player, lc::Hand hand, double now)
        {
            const auto i = static_cast<std::size_t>(hand);
            return !Stows()[i].on && (!Puts() || now - *Puts() >= kSheathes || FreeHands(player, Drawn(player))[i]);
        }

        lc::Hand Other(lc::Hand hand) { return hand == lc::Hand::Left ? lc::Hand::Right : lc::Hand::Left; }

        /// @brief The hand whose turn it is: the free one, and of two the one that did not take the last item.
        /// @return None with both free and nothing taken yet: the item's own side says, then.
        /// @note  The turn holds wherever the item lies: she turns to it so that it is on that hand's side, and no arm crosses her.
        lc::Hand NextHand(const lc::ReachBody& body)
        {
            if (body.free[0] != body.free[1]) return body.free[0] ? lc::Hand::Left : lc::Hand::Right;
            return Q().last == lc::Hand::None ? lc::Hand::None : Other(Q().last);
        }

        /// @brief Ends the reach, the item taken. It stays in her hand until that is behind her hip: the clip brings it there, or with none the hand
        ///        alone. One her hand did not get to is put there.
        void Finish(RE::PlayerCharacter& player, const char* how)
        {
            Reach& r = Pending();
            if (!r.active) return;
            /// @note The hand comes back from where it got to, whatever happens to the item.
            const double now = Now();
            const float  out = Outward(r, now);
            Back()           = { r.hand, r.at, out, now };
            r.active         = false;
            Q().last         = r.hand;
            if (const RE::NiPointer<RE::TESObjectREFR> ref = r.ref.get()) helditem::Take(player, *ref, r.hand, r.on, kHolds, now);
            Take(player, r.ref, how);
            if (!r.plays && PutBehind(player, r.hand, out, now)) Back().hand = lc::Hand::None;
        }

        void EndPose(RE::PlayerCharacter& player)
        {
            if (!std::exchange(Pending().posed, false)) return;
            platform::physics::GameGraph(&player).SendEvent("TR_PickUpEnd");
            /// @note Cut short, the clip never gets the hand to her hip.
            const double   now  = Now();
            const lc::Hand hand = Pending().hand;
            if (PutBehind(player, hand, Lingers(hand, now), now)) Back().hand = lc::Hand::None;
        }

        /// @brief Drops what is queued: what her hand is already going to is taken, the rest stay where they are.
        void Drop(RE::PlayerCharacter& player, const char* why)
        {
            Finish(player, why);
            Q().items.clear();
            EndPose(player);
            SetPhase(Phase::Idle, Now());
            Say(why);
        }

        /// @brief Where the thing itself is, whichever place on it is meant: that goes round a long one as she does.
        ph::Vec3 Middle(const Look& look) { return look.handle.hasBox ? look.handle.box.centre : look.at; }

        /// @brief Sends her to it through her graph, to take it with `hand`, or with the other when that one has nowhere to stand; None: whichever suits.
        void Ask(RE::PlayerCharacter& player, const Look& look, lc::Hand hand, double now)
        {
            ++Q().asks;
            Q().lay = Middle(look);
            SetPhase(Phase::Asks, now);
            /// @note In this order: the node asks again for another goal and after another Prepare, so whatever it reads between these it puts right.
            SetGraphPoint(&player, "IN_Target", { look.at.x, look.at.y, look.at.z });
            walk::Prepare(look.body, hand);
            Go(true);
        }

        /// @brief Where the clip for `high` has its palm at the touch, from where she stands now.
        ph::Vec3 ClipPalm(RE::PlayerCharacter& player, float high, lc::Hand hand)
        {
            const ph::Vec3        feet  = V(player.GetPosition());
            const lc::PickupTouch touch = lc::TouchAt(high);
            const float           s = std::sin(player.GetAngleZ()), c = std::cos(player.GetAngleZ()), out = hand == lc::Hand::Left ? -touch.out : touch.out;
            return { feet.x + touch.ahead * s + out * c, feet.y + touch.ahead * c - out * s, feet.z + touch.high };
        }

        /// @brief The hand goes out, with the pickup for the item's height when the graph has one.
        /// @param on   The place on the item.
        /// @param led  Her graph walked her here, and says itself that she has arrived; else it is said for it. Either way it is the graph that
        ///             starts the clip: Interact:Arrived has CB_Attach hold her, and that raises TR_PickUp.
        /// @param fake It is out of her reach: the clip plays all the same, and the item is in her hand at the touch.
        void StartReach(RE::PlayerCharacter& player, RE::ObjectRefHandle item, lc::Hand hand, const ph::Vec3& on, double now, bool led, bool fake = false)
        {
            const ph::Vec3 feet     = V(player.GetPosition());
            const bool     sneaking = player.AsActorState()->IsSneaking();
            Reach&         r        = Pending();
            r                       = {};
            r.ref = item, r.startedAt = now, r.feet = feet, r.hand = hand, r.on = on, r.active = true, r.fake = fake;
            r.high = on.z - feet.z;
            /// @note Of a faked one only the way up or down counts, so it is one there is a clip for, sneaking too.
            if (fake) r.high = lc::TouchAt(sneaking ? (std::min)(r.high, kSneakMost) : r.high).high;
            r.at = fake ? ClipPalm(player, r.high, hand) : on;
            /// @note With no clip to play the graph is not told at all: she is held as she is, by the walk.
            if (!(sneaking && r.high > kSneakMost)) {
                /// @note Before the event: the state's first search reads them.
                if (SetGraphInt(&player, "PU_Hand", static_cast<std::int32_t>(hand)) && SetGraphFloat(&player, "PU_Height", r.high)) {
                    if (led) walk::Arrive();
                    r.posed = led || platform::physics::GameGraph(&player).SendEvent("Interact:Arrived");
                }
            }
            SetPhase(Phase::Reaches, now);
            Note("reaching");
        }

        /// @brief Takes the first item from where she is, there being no way to it: her hand goes to it when it is in reach; when it is not, she plays
        ///        the pickup towards it and it comes to her hand.
        /// @note  Whatever could be pressed is picked up, and is seen to be: nothing goes straight into the inventory because the way to it failed.
        void FromHere(RE::PlayerCharacter& player, RE::ObjectRefHandle item, const Look& look, const char* why, double now)
        {
            lc::Hand hand = NextHand(look.body);
            /// @note In the air she does not turn to it, so there it is the item's side that says, not whose turn it is.
            if (hand == lc::Hand::None || player.IsInMidair()) hand = look.pick.hand != lc::Hand::None ? look.pick.hand : look.from;
            if (!look.body.free[static_cast<std::size_t>(hand)]) hand = Other(hand);
            const bool  fake = lc::CannotReach(look.body, look.pick, look.at) != nullptr;
            const float dx = look.at.x - look.body.feet.x, dy = look.at.y - look.body.feet.y;
            lc::Stand   here;
            here.feet = look.body.feet, here.hand = hand, here.here = true;
            here.facing = std::hypot(dx, dy) > 10.0f ? std::atan2(dx, dy) : look.body.facing;
            walk::Hold(here);
            Go(false);
            if (!Ready(player, hand, now)) {
                Q().why = why;
                return SetPhase(Phase::Frees, now);
            }
            Say(why);
            static int lines = 0;
            if (lines++ < 200) LOG_INFO("item reach: so from where she is, {:.0f} off and {:.0f} up{}", std::hypot(dx, dy), look.at.z - look.body.feet.z,
                                        fake ? ": out of reach, it comes to her hand" : "");
            /// @note After Go(false): with its walk still on, the graph would look for a way to it again.
            SetGraphPoint(&player, "IN_Target", { look.at.x, look.at.y, look.at.z });
            StartReach(player, item, hand, look.at, now, false, fake);
        }

        /// @brief Sets about the first item in the queue: goes to it, or takes it from where she is. Only where there is no pickup to play (combat, a
        ///        horse ...) is it taken at once, and the next one tried.
        void Begin(RE::PlayerCharacter& player, double now)
        {
            Queue& q = Q();
            while (!q.items.empty()) {
                const RE::ObjectRefHandle              item = q.items.front();
                const RE::NiPointer<RE::TESObjectREFR> ref  = item.get();
                Look                                   look;
                const char*                            why = ref ? WhyAtOnce(player, *ref, look) : "gone before her hand came";
                if (!why) {
                    /// @note Pressed on a move: once it is over she goes to it. Weapons stay where they are till then.
                    if (OffFeet()) {
                        if (!q.waits) q.waits = now;
                        return SetPhase(Phase::Rises, now);
                    }
                    if (PutAway(player, now)) LookAt(player, *ref, lc::Hand::None, look);
                    const char*    stays = WhyStays(player);
                    const lc::Hand turn  = NextHand(look.body);
                    q.asks               = 0;
                    if (!stays) return q.waits.reset(), Ask(player, look, turn != lc::Hand::None ? turn : look.pick.hand, now);
                    /// @note A jump is over in a moment, and she can go to it then: Rises comes back here each frame.
                    if (player.IsInMidair() && lc::CannotReach(look.body, look.pick, look.at)) {
                        if (!q.waits) q.waits = now;
                        if (now - *q.waits < kLands) return SetPhase(Phase::Rises, now);
                    }
                    q.waits.reset();
                    return FromHere(player, item, look, stays, now);
                }
                q.waits.reset();
                q.items.pop_front();
                Take(player, item, why);
            }
            SetPhase(Phase::Idle, now);
        }

        /// @brief The first item is done with (taken, or lost): on to the next, once the clip has let her go.
        void Done(double now)
        {
            Queue& q = Q();
            if (!q.items.empty()) q.items.pop_front();
            q.ended = false;
            SetPhase(Phase::Rises, now);
        }

        /// @brief The Activate press. On an item it joins the queue, and she goes to it; on anything else the queue is dropped and the press runs as
        ///        before.
        /// @note  A press on an item already in the queue changes nothing: it is coming. (It took it at once before, so pressing fast emptied the queue
        ///        into the inventory.)
        void OnPress(Press::Next next, RE::PlayerCharacter* player)
        {
            if (g_passing || !player) return next(player);
            const auto*               pick   = RE::CrosshairPickData::GetSingleton();
            const RE::ObjectRefHandle target = pick ? pick->GetActiveTarget() : RE::ObjectRefHandle{};
            Queue&                    q      = Q();
            const double              now    = Now();
            const bool                busy   = g_phase.load(std::memory_order_acquire) != Phase::Idle;
            const RE::NiPointer<RE::TESObjectREFR> ref = target.get();
            if (!ref) return next(player);
            if (busy && std::find(q.items.begin(), q.items.end(), target) != q.items.end()) return Note("it is queued already");
            Look look;
            if (const char* why = WhyAtOnce(*player, *ref, look)) {
                if (busy && !IsItem(*ref)) Drop(*player, "pressed on something else");
                Note(why);
                return next(player);
            }
            if (q.items.size() >= kQueue) return Note("the queue is full");
            q.items.push_back(target);
            if (busy) return Note("queued");
            Begin(*player, now);
        }

        [[maybe_unused]] const bool s_press = Press::Subscribe(&OnPress, platform::hooks::Priority::Normal, "Item reach");

        /// @brief The pick, with what is queued out of it: it is coming already, and the crosshair is for the next one.
        /// @note  Better Third Person Selection does its own scan inside this call and passes over what is blocked from activation, so that flag is on for
        ///        just this long. It never outlives the call, so no save has it and no item is left untakeable; nor does setting it mark the item
        ///        changed (Papyrus BlockActivation does that itself). One a script has blocked keeps its own.
        void OnPick(Pick::Next next, RE::CrosshairPickData* pick, RE::bhkWorld* world, const RE::NiPoint3* from, const RE::NiPoint3* along)
        {
            std::vector<RE::NiPointer<RE::TESObjectREFR>> blocked;
            {
                Hidden&          h = Hides();
                std::scoped_lock lock(h.lock);
                for (const RE::ObjectRefHandle& item : h.items)
                    if (RE::NiPointer<RE::TESObjectREFR> ref = item.get(); ref && !ref->IsActivationBlocked()) blocked.push_back(std::move(ref));
            }
            for (const auto& ref : blocked) ref->SetActivationBlocked(true);
            next(pick, world, from, along);
            for (const auto& ref : blocked) ref->SetActivationBlocked(false);
        }

        /// @note The game's own pick does not look at that flag, and BTPS takes what it picked back in unasked: so it is no target there either.
        bool OnCanTarget(CanTarget::Next next, RE::CrosshairPickData* pick, RE::TESObjectREFR* ref)
        {
            if (ref) {
                Hidden&          h = Hides();
                std::scoped_lock lock(h.lock);
                if (!h.items.empty() && std::find(h.items.begin(), h.items.end(), ref->GetHandle()) != h.items.end()) return false;
            }
            return next(pick, ref);
        }

        [[maybe_unused]] const bool s_pick      = Pick::Subscribe(&OnPick, platform::hooks::Priority::Normal, "Item reach");
        [[maybe_unused]] const bool s_canTarget = CanTarget::Subscribe(&OnCanTarget, platform::hooks::Priority::Normal, "Item reach");

        /// @brief Moves a reach on: the place again (an item can be knocked), how near the palm is, and the end: the clip says it touches, or with no
        ///        clip the palm does, or her arm has gone as far as it goes.
        void Settle(RE::PlayerCharacter& player, double now)
        {
            Reach& r = Pending();
            if (!r.active) return;
            const RE::NiPointer<RE::TESObjectREFR> ref = r.ref.get();
            if (Look look; ref && LookAt(player, *ref, r.hand, look)) {
                const ph::Vec3 shoulder = look.body.shoulder[static_cast<std::size_t>(r.hand)];
                r.on = look.handle.fixed ? look.handle.at : lc::NearestOn(look.handle.box, shoulder);
            }
            const ph::Vec3 feet = V(player.GetPosition());
            if (!r.fake && std::hypot(feet.x - r.feet.x, feet.y - r.feet.y) > kWalkedOff) r.fake = true, r.high = lc::TouchAt(r.on.z - feet.z).high;
            r.at   = r.fake ? ClipPalm(player, r.high, r.hand) : r.on;
            r.miss = hands::PalmOff(&player, static_cast<std::size_t>(r.hand), { r.at.x, r.at.y, r.at.z });
            const double t    = now - r.startedAt;
            const float  take = platform::anim::PlayerFloat(s_takeSlot).value_or(-1.0f);
            if (r.posed && !r.plays) {
                /// @note Its own hand's track on the way up, not Interact:Take: that one a pickup just ended may still be easing out.
                if (platform::anim::PlayerFloat(s_handSlot[static_cast<std::size_t>(r.hand)]).value_or(0.0f) > 0.02f) r.plays = true;
                /// @note An older Advanced Locomotion, or a graph busy with something else: the hand goes alone, from now. The end is sent all the same,
                ///       or a graph that did enter would be left in the pose.
                else if (t > kPoseIn) EndPose(player), r.startedAt = now;
            }
            const char* touched = r.fake ? "it came to her hand" : "her hand touched it";
            if (r.plays) {
                if (take >= 0.5f) Finish(player, touched);
                else if (t >= kPoseMost) Finish(player, "the clip never touched");
            } else if (!r.posed && t >= kHandOut && r.miss >= 0.0f && r.miss <= kTouch) Finish(player, touched);
            else if (!r.posed && t >= kHandOut + kGiveUp) Finish(player, "as near as her arm gets");
        }

        /// @brief Carries the queue on, a frame at a time.
        void Drive(RE::PlayerCharacter& player, double now)
        {
            const Phase phase = g_phase.load(std::memory_order_acquire);
            if (phase == Phase::Idle) return;
            Queue&      q = Q();
            using At = lc::WayWalk::At;
            const walk::Now  led = walk::State();
            const lc::Stand& to  = led.to;
            const auto* camera = RE::PlayerCamera::GetSingleton();
            const char* stop   = player.IsInCombat()                 ? "combat" :
                                 camera && camera->IsInFirstPerson() ? "first person" :
                                 led.broke                           ? "the stick broke it off" :
                                 OffFeet() && !Q().waits             ? "she climbs" :   ///< a move of her own, as the stick; what waits was pressed on one
                                                                       nullptr;
            if (stop) return Drop(player, stop);
            if (!Drawn(player)) Puts().reset();
            /// @note A weapon drawn on the way can fill the hand she was going to take it with.
            if (phase == Phase::Asks || phase == Phase::Goes || phase == Phase::Frees) PutAway(player, now);

            const RE::ObjectRefHandle item = q.items.empty() ? RE::ObjectRefHandle{} : q.items.front();
            const double              t    = now - q.since;
            const auto                at   = [&](const char* how) { Take(player, item, how), Done(now); };
            /// @brief The way to it failed: from where she is, then.
            const auto here = [&](const char* how) {
                const RE::NiPointer<RE::TESObjectREFR> ref = item.get();
                Look                                   look;
                if (!ref || !LookAt(player, *ref, to.hand, look)) return at("gone before her hand came");
                FromHere(player, item, look, how, now);
            };
            switch (phase) {
            case Phase::Asks:
                if (led.at == At::Goes) SetPhase(Phase::Goes, now);
                else if (led.at == At::Fails) here(led.why);
                else if (t > kAnswerBy) here("the world did not answer");
                break;
            case Phase::Goes: {
                const RE::NiPointer<RE::TESObjectREFR> ref = item.get();
                Look                                   look;
                if (!ref || !LookAt(player, *ref, to.hand, look)) return at("gone before her hand came");
                const ph::Vec3 lies = Middle(look);
                if (std::hypot(lies.x - q.lay.x, lies.y - q.lay.y, lies.z - q.lay.z) > kMoved && q.asks < kAsks) return Ask(player, look, to.hand, now);
                if (to.hand == lc::Hand::None) return here("her graph gave no hand for it");
                if (!look.body.free[static_cast<std::size_t>(to.hand)]) return here("that hand is full now");
                if (led.there) {
                    if (!Ready(player, to.hand, now)) break;
                    lc::ReachBody body = look.body;
                    const ph::Vec3 place = look.handle.fixed ? look.handle.at : lc::NearestOn(look.handle.box, body.shoulder[static_cast<std::size_t>(to.hand)]);
                    StartReach(player, item, to.hand, place, now, true);
                } else if (led.at != At::Goes) here(led.at == At::Fails ? led.why : "her graph let her go");
                else if (t > kWalkMost) here("too long on the way");
                break;
            }
            case Phase::Frees:
                if (Ready(player, to.hand, now)) here(q.why);
                break;
            case Phase::Reaches:
                Settle(player, now);
                if (!Pending().active) Done(now);
                break;
            case Phase::Rises: {
                const bool posed = Pending().posed, more = !q.items.empty();
                if (q.ended) {
                    if (t >= kBetween) q.ended = false, Begin(player, now);
                } else if (!posed) Begin(player, now);
                else if (more ? t >= kNext : led.pushing) {
                    EndPose(player);
                    if (more) q.ended = true, q.since = now;
                    else SetPhase(Phase::Idle, now);
                } else if (t >= kRises) EndPose(player), SetPhase(Phase::Idle, now);
                break;
            }
            default: break;
            }
        }

        /// @brief Where a hand bringing what it took behind her hip is now, and how much it is there rather than in the pose; ends it when it is done.
        HandOut::Aim Behind(RE::PlayerCharacter& player, std::size_t hand, double now)
        {
            /// @brief Seconds in which it leaves the pose for its own way.
            constexpr double kLeaves = 0.12;
            Stow&            s       = Stows()[hand];
            const double     t       = now - s.at;
            const auto       hips    = s.on ? HipsOf(player) : std::nullopt;
            if (!hips || t >= kStows + kFromHip) return s.on = false, HandOut::Aim{};
            const float u = Ease(t / kStows), a = (1.0f - u) * (1.0f - u), b = 2.0f * u * (1.0f - u), c = u * u;
            const ph::Vec3 off{ a * s.from.x + b * kBeside.x + c * kHip.x, a * s.from.y + b * kBeside.y + c * kHip.y, a * s.from.z + b * kBeside.z + c * kHip.z };
            return { ByHips(*hips, hand, off), t < kStows ? (std::max)(s.weight, Ease(t / kLeaves)) : 1.0f - Ease((t - kStows) / kFromHip) };
        }

        /// @brief States the hands for Hands to put over CharHands' answer: the one reaching, the one coming back, the one going behind her hip.
        void PublishHand(RE::PlayerCharacter& player, double now)
        {
            const Reach&                r = Pending();
            const Return&               b = Back();
            /// @brief Seconds in which a hand still on its way with what it took is given up to a move or a hold.
            constexpr double kYields = 0.12;
            std::array<HandOut::Aim, 2> aim{ Behind(player, 0, now), Behind(player, 1, now) };
            if (b.hand != lc::Hand::None)
                if (const float weight = Lingers(b.hand, now); weight > 0.0f) aim[static_cast<std::size_t>(b.hand)] = { b.at, weight };
            if (r.active) aim[static_cast<std::size_t>(r.hand)] = { r.at, Outward(r, now) };
            const auto& off = OffSince();
            if (off)
                for (auto& a : aim) a.weight *= 1.0f - Ease((now - *off) / kYields);
            g_claims.store(g_phase.load(std::memory_order_acquire) != Phase::Idle || r.active || Stows()[0].on || Stows()[1].on || Lingers(b.hand, now) > 0.0f,
                           std::memory_order_release);
            HandOut&         o = Out();
            std::scoped_lock lock(o.lock);
            o.hand = aim, o.yields = off.has_value();
        }

        /// @note Main thread, once a game frame, after the input dispatch: the player's update, where the game (and BTPS) pick,
        ///       runs there too, so this never reads the half-made pick that empties the target first.
        void Tick()
        {
            auto* player = RE::PlayerCharacter::GetSingleton();
            auto* ui     = RE::UI::GetSingleton();
            auto* pick   = RE::CrosshairPickData::GetSingleton();
            if (!player || !ui || !pick || ui->GameIsPaused()) return;
            const double now = Now();
            SkipPause(now);
            if (!OffFeet()) OffSince().reset();
            else if (!OffSince()) OffSince() = now;
            Drive(*player, now);
            helditem::Tick(now);
            PublishHand(*player, now);
            {
                Hidden&          h = Hides();
                std::scoped_lock lock(h.lock);
                h.items.assign(Q().items.begin(), Q().items.end());
            }
            /// @note From here on it is only what the debug HUD shows; the pickup itself is all above.
            if (!core::debug::On("hands.item-box") && !core::debug::On("text.item")) return;

            Selection&          sel    = Sel();
            RE::ObjectRefHandle target = pick->GetActiveTarget();
            /// @note What is queued is not selected any more (OnPick): with nothing else selected, the one she is after is shown.
            if (const auto& items = Q().items; !items.empty() && (!target || std::find(items.begin(), items.end(), target) != items.end())) target = items.front();
            if (target) {
                if (target != sel.ref) sel.ref = target, sel.hand = lc::Hand::None;
                sel.seenAt = now;
            } else if (now - sel.seenAt > kKeepSelection) {
                sel = {};
                return;
            }

            const RE::NiPointer<RE::TESObjectREFR> ref = sel.ref.get();
            Look                                   look;
            if (!ref || !LookAt(*player, *ref, sel.hand, look)) return;
            sel.hand = look.pick.hand;

            hud::ItemReach out;
            const char*    name = ref->GetDisplayFullName();
            std::snprintf(out.name, sizeof(out.name), "%s", name ? name : "");
            const ph::Vec3 shoulder = look.body.shoulder[static_cast<std::size_t>(look.from)];
            out.source   = look.handle.source;
            out.hand     = lc::Name(look.pick.hand);
            out.why      = look.pick.why;
            out.hasHand  = look.pick.hand != lc::Hand::None;
            out.at       = Draw(look.at);
            out.shoulder = Draw(shoulder);
            out.height   = look.at.z - look.body.feet.z;
            out.ahead    = std::hypot(look.at.x - look.body.feet.x, look.at.y - look.body.feet.y);
            out.armShort = lc::ArmShort(look.body, look.from, look.at);
            const char* cannot = lc::CannotReach(look.body, look.pick, look.at);
            out.reach    = cannot ? cannot : "in reach";
            out.reaching = Pending().active ? static_cast<float>(now - Pending().startedAt) : -1.0f;
            out.palmMiss = Pending().active ? Pending().miss : -1.0f;
            out.lastPress = Last().what;
            {
                constexpr const char* kPhases[] = { "", "finding where to stand", "on her way", "freeing her hand", "reaching", "taken" };
                out.phase  = kPhases[static_cast<std::size_t>(g_phase.load(std::memory_order_acquire))];
                out.left   = walk::State().left;
                out.queued = static_cast<int>(Q().items.size());
                out.posed  = Pending().plays;
            }
            out.lastPressAgo = static_cast<float>(now - Last().at);
            out.hasBox   = look.handle.hasBox;
            if (look.handle.hasBox)
                for (int i = 0; i < 8; ++i) {
                    const lc::HandleBox& box  = look.handle.box;
                    const float          s[3] = { i & 1 ? 1.0f : -1.0f, i & 2 ? 1.0f : -1.0f, i & 4 ? 1.0f : -1.0f };
                    const float          h[3] = { box.half.x, box.half.y, box.half.z };
                    ph::Vec3             c    = box.centre;
                    for (std::size_t a = 0; a < 3; ++a) {
                        const ph::Vec3& axis = box.axes[a];
                        c.x += axis.x * s[a] * h[a], c.y += axis.y * s[a] * h[a], c.z += axis.z * s[a] * h[a];
                    }
                    out.box[static_cast<std::size_t>(i)] = Draw(c);
                }
            hud::Publish(out);
        }

        [[maybe_unused]] const bool s_dispatch = core::ui::AfterInputDispatch(&Tick, "Item reach");

    }  // namespace

    bool Leads() { return walk::Leads(); }

    bool Busy()
    {
        const Phase phase = g_phase.load(std::memory_order_acquire);
        return phase == Phase::Frees || phase == Phase::Reaches || phase == Phase::Rises;
    }

    bool Body(RE::Actor& actor, hky::locomotion::ReachBody& out)
    {
        RE::NiAVObject* root = actor.Get3D(false);
        if (!root) return false;
        static const RE::BSFixedString kBones[2][3] = {
            { "NPC L UpperArm [LUar]", "NPC L Forearm [LLar]", "NPC L Hand [LHnd]" },
            { "NPC R UpperArm [RUar]", "NPC R Forearm [RLar]", "NPC R Hand [RHnd]" },
        };
        for (std::size_t h = 0; h < 2; ++h) {
            const RE::NiAVObject* upper = root->GetObjectByName(kBones[h][0]);
            const RE::NiAVObject* fore  = root->GetObjectByName(kBones[h][1]);
            const RE::NiAVObject* hand  = root->GetObjectByName(kBones[h][2]);
            if (!upper || !fore || !hand) return false;
            out.shoulder[h] = V(upper->world.translate);
            out.arm[h]      = (fore->world.translate - upper->world.translate).Length() + (hand->world.translate - fore->world.translate).Length() +
                         kPalm * hand->world.scale;
        }
        out.feet   = V(actor.GetPosition());
        out.facing = actor.GetAngleZ();
        out.free   = FreeHands(actor, Drawn(actor));
        out.top    = out.feet.z + actor.GetHeight();
        return true;
    }

    bool Claims() { return g_phase.load(std::memory_order_acquire) != Phase::Idle || g_claims.load(std::memory_order_acquire); }

    void Hands(std::array<hky::locomotion::HandAnswer, 2>& hand)
    {
        HandOut&         o = Out();
        std::scoped_lock lock(o.lock);
        for (std::size_t i = 0; i < 2; ++i) {
            const HandOut::Aim& aim = o.hand[i];
            hky::locomotion::HandAnswer& h = hand[i];
            if (aim.weight <= 0.0f || (o.yields && h.weight > aim.weight)) continue;
            h.weight = aim.weight, h.at = aim.at, h.normal = { 0.0f, 0.0f, 1.0f }, h.kind = lc::HoldKind::Top, h.held = true;
        }
    }

}  // namespace CB::feature::controller::itemreach
