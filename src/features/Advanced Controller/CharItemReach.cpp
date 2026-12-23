#include "PCH.h"

#include "CharItemReach.h"

#include "CharComponents.h"
#include "CharDebugHud.h"
#include "CharGraph.h"
#include "CharGround.h"
#include "CharHands.h"
#include "CharHeldItem.h"
#include "CharNodes.h"
#include "CharRail.h"
#include "CharSpeedProfile.h"
#include "CharSprint.h"
#include "CharThrough.h"

#include <core/debug/Settings.h>
#include <core/ui/UiInput.h>
#include <platform/anim/FloatSlots.h>
#include <platform/game/Player.h>
#include <platform/hooks/hookslib.h>
#include <platform/physics/GameWorld.h>

#include <hky/locomotion/Pickup.h>
#include <hky/locomotion/Reach.h>
#include <hky/locomotion/Spots.h>

#include <Physics/Collide/Agent/Collidable/hkpCollidable.h>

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

        using Press = platform::hooks::Override<&game::PlayerCharacter_ActivatePickRef>;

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
        constexpr double kPoseIn = 0.35;
        /// @brief Seconds after which a clip that never says it touched is done with: the latest touch is at 0.85.
        constexpr double kPoseMost = 1.3;
        /// @brief Seconds from the touch to the clip's end, and to setting off for the next item instead.
        constexpr double kRises = 1.4, kNext = 0.2;
        /// @brief Seconds what she took stays in her hand at the most: the clips say when it is stowed, 0.9 to 1 after the touch.
        constexpr double kHolds = 1.3;
        /// @brief Seconds an item out of her reach waits for her to come down, or through what she is climbing, before it is taken from there.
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
        /// @brief The longest way she is led (game units along it): further round than this is no way to it.
        constexpr float       kLongest = 1500.0f;
        constexpr std::size_t kQueue   = 12;

        platform::physics::QueryTag kStandTag{ "char.itemreach.stand" };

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

        std::atomic<bool>& Flag()
        {
            static std::atomic<bool> on{ core::debug::FlagOn("char_item_reach") };
            return on;
        }

        std::atomic<bool>& TakeFlag()
        {
            static std::atomic<bool> on{ core::debug::FlagOn("char_item_take") };
            return on;
        }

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

        /// @brief Which hands hold something that keeps them from taking an item.
        /// @note  A shield and a torch are in the left hand whether or not weapons are drawn; a spell holds nothing.
        std::array<bool, 2> FreeHands(const RE::Actor& player)
        {
            const bool       drawn = player.AsActorState()->IsWeaponDrawn();
            const RE::TESForm* left  = player.GetEquippedObject(true);
            const RE::TESForm* right = player.GetEquippedObject(false);
            const auto         weapon = [](const RE::TESForm* f) {
                const auto* w = f ? f->As<RE::TESObjectWEAP>() : nullptr;
                return w && !w->IsHandToHandMelee() ? w : nullptr;
            };
            const RE::TESObjectWEAP* l = weapon(left);
            const RE::TESObjectWEAP* r = weapon(right);
            const bool               both = r && (r->IsTwoHandedSword() || r->IsTwoHandedAxe() || r->IsBow() || r->IsCrossbow());
            std::array<bool, 2>      free{ true, true };
            if (left && (left->Is(RE::FormType::Armor) || left->Is(RE::FormType::Light))) free[0] = false;
            if (drawn && (l || both)) free[0] = false;
            if (drawn && r) free[1] = false;
            return free;
        }

        /// @brief The player's shoulders, arm lengths and hands. False without her third-person skeleton.
        bool BodyOf(RE::PlayerCharacter& player, lc::ReachBody& out)
        {
            RE::NiAVObject* root = player.Get3D(false);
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
            out.feet   = V(player.GetPosition());
            out.facing = player.GetAngleZ();
            out.free   = FreeHands(player);
            out.top    = out.feet.z + player.GetHeight();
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
            Asks,      ///< where to stand is being worked out (Solve)
            Goes,      ///< she is led there, and turned (Lead)
            Reaches,   ///< the hand goes out (Settle)
            Rises,     ///< taken: the clip plays out, or the next one starts
        };

        /// @brief What the three threads that serve one item share: Tick (main), Solve (physics) and Lead (the movement update).
        struct Shared {
            std::mutex         lock;
            Phase              phase = Phase::Idle;
            lc::ReachBody      body;                       ///< the question: her ...
            ph::Vec3           at;                         ///< ... and the place on the item
            bool               fresh = true;               ///< nothing led her before this: Lead takes the stick as it is
            lc::Hand           last = lc::Hand::None;
            bool               answered = false;
            const char*        why      = "";              ///< no spot: why
            lc::Approach       walk;
            lc::StickBreak     stick;
            bool               broke = false, there = false, stuck = false, pushing = false;
            double             ledAt = -1.0e9;             ///< Lead's last frame
            float              left  = 0.0f;
        };
        Shared& Both()
        {
            static Shared s;
            return s;
        }
        /// @brief Shared::phase for who only wants to know whether there is anything to do.
        std::atomic<Phase> g_phase{ Phase::Idle };
        /// @brief Solve has a question to answer.
        std::atomic<bool>  g_asked{ false };

        /// @brief The presses not taken yet, the first one in hand. Main thread only.
        struct Queue {
            std::deque<RE::ObjectRefHandle> items;
            double                          since = 0.0;   ///< the phase's start
            int                             asks  = 0;
            ph::Vec3                        lay;           ///< where the item was when its spot was asked for
            bool                            ended = false; ///< Rises: the clip has been told to end
            std::optional<double>           waits;         ///< since when the first one has waited for her to land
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

        /// @brief What Hands puts over CharHands' answer: written by Tick on the main thread, read by the movement update.
        struct HandOut {
            std::mutex lock;
            lc::Hand   hand = lc::Hand::None;
            ph::Vec3   at;
            float      weight = 0.0f;
        };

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

        /// @return nullptr when a press on `ref` sends her to it, `look` then saying how it lies; else why it is taken at once (a literal).
        const char* WhyAtOnce(RE::PlayerCharacter& player, RE::TESObjectREFR& ref, Look& look)
        {
            if (const auto* camera = RE::PlayerCamera::GetSingleton(); camera && camera->IsInFirstPerson()) return "first person";
            if (player.IsOnMount()) return "on a horse";
            if (player.AsActorState()->IsSwimming()) return "swimming";
            if (player.IsInCombat()) return "in combat";
            Selection& sel = Sel();
            if (!LookAt(player, ref, sel.ref == ref.GetHandle() ? sel.hand : lc::Hand::None, look)) return "not an item, or not loaded";
            if (!look.body.free[0] && !look.body.free[1]) return "her hands are full";
            return nullptr;
        }

        /// @brief Why she can't be led about now, with only what is in reach of her as she stands left to take; nullptr when she can.
        const char* WhyStays(RE::PlayerCharacter& player)
        {
            move::Snapshot snap;
            if (!move::Current(snap)) return "CB does not move her now";
            if (rail::Keeps() || through::Busy() || player.IsInMidair()) return "she is not on open ground";
            if (player.AsActorState()->GetSitSleepState() != RE::SIT_SLEEP_STATE::kNormal) return "sitting";
            return nullptr;
        }

        void SetPhase(Phase p, double now)
        {
            Q().since = now;
            Shared&          b = Both();
            std::scoped_lock lock(b.lock);
            b.phase = p;
            if (p == Phase::Idle) b.fresh = true, b.broke = false;
            g_phase.store(p, std::memory_order_release);
        }

        /// @brief Takes `handle`'s item now. When it is still selected the game's own press runs (its perk choice menus and sounds); when the
        ///        selection has moved on, its activation is called directly.
        void Take(RE::PlayerCharacter& player, RE::ObjectRefHandle handle, const char* how)
        {
            const RE::NiPointer<RE::TESObjectREFR> ref = handle.get();
            if (!ref || ref->IsDeleted() || ref->IsDisabled() || !ref->GetParentCell()) return Say("gone before her hand came");
            const auto* pick = RE::CrosshairPickData::GetSingleton();
            if (pick && pick->GetActiveTarget() == handle) {
                g_passing = true;
                game::PlayerCharacter_ActivatePickRef(&player);
                g_passing = false;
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
            for (double* at : { &Q().since, &Pending().startedAt, &Back().at0 }) *at = (std::min)(*at + gone, now);
            helditem::Skip(gone);
        }

        /// @brief The pickup clip's own track for the reaching hand; with no clip, out in kHandOut.
        float Outward(const Reach& r, double now)
        {
            if (r.plays) return std::clamp(platform::anim::PlayerFloat(s_handSlot[static_cast<std::size_t>(r.hand)]).value_or(0.0f), 0.0f, 1.0f);
            return r.posed ? 0.0f : Ease((now - r.startedAt) / kHandOut);
        }

        /// @brief Ends the reach, the item taken. It stays in her hand, until that is behind her hip or, with no clip, back at her side; one her hand
        ///        did not get to is put there.
        void Finish(RE::PlayerCharacter& player, const char* how)
        {
            Reach& r = Pending();
            if (!r.active) return;
            /// @note The hand comes back from where it got to, whatever happens to the item.
            const double now = Now();
            Back()           = { r.hand, r.at, Outward(r, now), now };
            r.active         = false;
            if (const RE::NiPointer<RE::TESObjectREFR> ref = r.ref.get()) helditem::Take(player, *ref, r.hand, r.on, r.plays ? kHolds : kHandBack, now);
            Take(player, r.ref, how);
        }

        void EndPose(RE::PlayerCharacter& player)
        {
            if (!std::exchange(Pending().posed, false)) return;
            platform::physics::GameGraph(&player).SendEvent("TR_PickUpEnd");
            /// @note Cut short, the hand never gets to her hip: what it holds goes as it comes back to her side.
            helditem::Leave(kHandBack, Now());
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

        /// @brief Asks the world where she would stand for `at` (Solve, on the next physics step).
        void Ask(const Look& look, lc::Hand last, double now)
        {
            {
                Shared&          b = Both();
                std::scoped_lock lock(b.lock);
                b.body = look.body, b.at = look.at, b.last = last;
                b.answered = b.there = b.stuck = false, b.why = "";
            }
            ++Q().asks;
            Q().lay = Middle(look);
            SetPhase(Phase::Asks, now);
            g_asked.store(true, std::memory_order_release);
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
        /// @param fake It is out of her reach: the clip plays all the same, and the item is in her hand at the touch.
        void StartReach(RE::PlayerCharacter& player, RE::ObjectRefHandle item, lc::Hand hand, const ph::Vec3& on, double now, bool fake = false)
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
            if (!(sneaking && r.high > kSneakMost)) {
                /// @note Before the event: the state's first search reads them.
                if (SetGraphInt(&player, "PU_Hand", static_cast<std::int32_t>(hand)) && SetGraphFloat(&player, "PU_Height", r.high))
                    r.posed = platform::physics::GameGraph(&player).SendEvent("TR_PickUp");
            }
            SetPhase(Phase::Reaches, now);
            Note("reaching");
        }

        /// @brief Takes the first item from where she is, there being no way to it: her hand goes to it when it is in reach; when it is not, she plays
        ///        the pickup towards it and it comes to her hand.
        /// @note  Whatever could be pressed is picked up, and is seen to be: nothing goes straight into the inventory because the way to it failed.
        /// @return False when no hand is free for it.
        bool FromHere(RE::PlayerCharacter& player, RE::ObjectRefHandle item, const Look& look, const char* why, double now)
        {
            lc::Hand hand = look.pick.hand != lc::Hand::None ? look.pick.hand : look.from;
            if (!look.body.free[static_cast<std::size_t>(hand)]) hand = hand == lc::Hand::Left ? lc::Hand::Right : lc::Hand::Left;
            if (!look.body.free[static_cast<std::size_t>(hand)]) return false;
            const bool  fake = lc::CannotReach(look.body, look.pick, look.at) != nullptr;
            const float dx = look.at.x - look.body.feet.x, dy = look.at.y - look.body.feet.y;
            lc::Stand   here;
            here.feet = look.body.feet, here.hand = hand, here.here = true;
            here.facing = std::hypot(dx, dy) > 10.0f ? std::atan2(dx, dy) : look.body.facing;
            {
                Shared&          b = Both();
                std::scoped_lock lock(b.lock);
                b.walk = lc::Approach(here, {});
            }
            Say(why);
            static int lines = 0;
            if (lines++ < 200) LOG_INFO("item reach: so from where she is, {:.0f} off and {:.0f} up{}", std::hypot(dx, dy), look.at.z - look.body.feet.z,
                                        fake ? ": out of reach, it comes to her hand" : "");
            StartReach(player, item, hand, look.at, now, fake);
            return true;
        }

        /// @brief Sets about the first item in the queue: goes to it, or takes it from where she is. Only one with no hand for it (combat, a horse, both
        ///        hands full ...) is taken at once, and the next one tried.
        void Begin(RE::PlayerCharacter& player, double now)
        {
            Queue& q = Q();
            while (!q.items.empty()) {
                const RE::ObjectRefHandle              item = q.items.front();
                const RE::NiPointer<RE::TESObjectREFR> ref  = item.get();
                Look                                   look;
                const char*                            why = ref ? WhyAtOnce(player, *ref, look) : "gone before her hand came";
                if (!why) {
                    const char* stays = WhyStays(player);
                    q.asks            = 0;
                    if (!stays) return q.waits.reset(), Ask(look, look.pick.hand, now);
                    /// @note A jump or a climb is over in a moment, and she can go to it then: Rises comes back here each frame.
                    if ((through::Busy() || player.IsInMidair()) && lc::CannotReach(look.body, look.pick, look.at)) {
                        if (!q.waits) q.waits = now;
                        if (now - *q.waits < kLands) return SetPhase(Phase::Rises, now);
                    }
                    q.waits.reset();
                    if (FromHere(player, item, look, stays, now)) return;
                    why = "her hands are full";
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
            if (g_passing || !player || !TakeFlag().load(std::memory_order_relaxed)) return next(player);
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
            bool        broke, there, stuck, pushing, answered;
            const char* why;
            lc::Stand   to;
            {
                Shared&          b = Both();
                std::scoped_lock lock(b.lock);
                /// @note Not led this moment (the camera, the graph moving her): the stick it last read says nothing.
                const bool fresh = now - b.ledAt < 0.25;
                broke = b.broke, there = b.there, stuck = b.stuck, pushing = b.pushing && fresh, answered = b.answered, why = b.why;
                to = b.walk.To();
            }
            const auto* camera = RE::PlayerCamera::GetSingleton();
            const char* stop   = !TakeFlag().load(std::memory_order_relaxed) ? "switched off" :
                                 player.IsInCombat()                         ? "combat" :
                                 camera && camera->IsInFirstPerson()         ? "first person" :
                                 broke                                       ? "the stick broke it off" :
                                                                               nullptr;
            if (stop) return Drop(player, stop);

            const RE::ObjectRefHandle item = q.items.empty() ? RE::ObjectRefHandle{} : q.items.front();
            const double              t    = now - q.since;
            const auto                at   = [&](const char* how) { Take(player, item, how), Done(now); };
            /// @brief The way to it failed: from where she is, then.
            const auto here = [&](const char* how) {
                const RE::NiPointer<RE::TESObjectREFR> ref = item.get();
                Look                                   look;
                if (!ref || !LookAt(player, *ref, to.hand, look)) return at("gone before her hand came");
                if (!FromHere(player, item, look, how, now)) at("her hands are full");
            };
            switch (phase) {
            case Phase::Asks:
                if (answered && !*why) SetPhase(Phase::Goes, now);
                else if (answered) here(why);
                else if (t > kAnswerBy) here("the world did not answer");
                break;
            case Phase::Goes: {
                const RE::NiPointer<RE::TESObjectREFR> ref = item.get();
                Look                                   look;
                if (!ref || !LookAt(player, *ref, to.hand, look)) return at("gone before her hand came");
                const ph::Vec3 lies = Middle(look);
                if (std::hypot(lies.x - q.lay.x, lies.y - q.lay.y, lies.z - q.lay.z) > kMoved && q.asks < kAsks) return Ask(look, to.hand, now);
                if (there) {
                    lc::ReachBody body = look.body;
                    const ph::Vec3 place = look.handle.fixed ? look.handle.at : lc::NearestOn(look.handle.box, body.shoulder[static_cast<std::size_t>(to.hand)]);
                    StartReach(player, item, to.hand, place, now);
                } else if (stuck) here("something held her");
                else if (t > kWalkMost) here("too long on the way");
                break;
            }
            case Phase::Reaches:
                Settle(player, now);
                if (!Pending().active) Done(now);
                break;
            case Phase::Rises: {
                const bool posed = Pending().posed, more = !q.items.empty();
                if (q.ended) {
                    if (t >= kBetween) q.ended = false, Begin(player, now);
                } else if (!posed) Begin(player, now);
                else if (more ? t >= kNext : pushing) {
                    EndPose(player);
                    if (more) q.ended = true, q.since = now;
                    else SetPhase(Phase::Idle, now);
                } else if (t >= kRises) EndPose(player), SetPhase(Phase::Idle, now);
                break;
            }
            default: break;
            }
        }

        /// @brief States the reaching (or returning) hand for Hands to put over CharHands' answer.
        void PublishHand(double now)
        {
            const Reach&  r = Pending();
            const Return& b = Back();
            lc::Hand      hand   = lc::Hand::None;
            ph::Vec3      at;
            float         weight = 0.0f;
            if (r.active) hand = r.hand, at = r.at, weight = Outward(r, now);
            else if (b.hand != lc::Hand::None && now - b.at0 < kHandBack) hand = b.hand, at = b.at, weight = b.weight * (1.0f - Ease((now - b.at0) / kHandBack));
            HandOut&         o = Out();
            std::scoped_lock lock(o.lock);
            o.hand = weight > 0.0f ? hand : lc::Hand::None, o.at = at, o.weight = weight;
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
            Drive(*player, now);
            helditem::Tick(now);
            PublishHand(now);
            if (!On() || !hud::On()) return;

            Selection&                sel    = Sel();
            const RE::ObjectRefHandle target = pick->GetActiveTarget();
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
            out.take     = TakeFlag().load(std::memory_order_relaxed);
            out.reaching = Pending().active ? static_cast<float>(now - Pending().startedAt) : -1.0f;
            out.palmMiss = Pending().active ? Pending().miss : -1.0f;
            out.lastPress = Last().what;
            {
                constexpr const char* kPhases[] = { "", "finding where to stand", "on her way", "reaching", "taken" };
                Shared&               b         = Both();
                std::scoped_lock      lock(b.lock);
                out.phase  = kPhases[static_cast<std::size_t>(b.phase)];
                out.left   = b.left;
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

        /// @brief The navmesh of where she is: nodes::World::floor, the interior's own indoors; without that field `own`, which is only outside.
        /// @note  A template so that this builds with and without the nav-ai topic, whose field it is. Once that has landed: `world.floor.get()`.
        template <class World>
        const hky::nav::NavWorld* FloorOf(const World& world)
        {
            if constexpr (requires { world.floor.get(); }) return world.floor.get();
            else return world.own.get();
        }

        bool Leading(RE::Actor& actor) { return g_phase.load(std::memory_order_acquire) != Phase::Idle && actor.IsPlayerRef(); }

        /// @brief The movement update's half: her own stick is read (it breaks off what leads her), then replaced by the way to the spot, by the
        ///        turn to the item, or by nothing while her hand is out.
        void Lead(RE::Actor& actor, component::Frame& f)
        {
            Shared&          b = Both();
            std::scoped_lock lock(b.lock);
            const double     now = Now();
            const float      dt  = static_cast<float>(std::clamp(now - b.ledAt, 0.0, 0.1));
            b.ledAt              = now;
            move::Input& in      = f.input;
            b.pushing            = in.haveStick && !in.turnInPlace;
            if (b.broke || b.phase == Phase::Idle) return;
            const float held = std::atan2(in.stickX, in.stickY);
            if (std::exchange(b.fresh, false)) b.stick.Begin(b.pushing, held);
            if (b.stick.Step(b.pushing, held, dt)) {
                b.broke = true;
                return;
            }
            if (b.phase != Phase::Goes && b.phase != Phase::Reaches) return;
            if (rail::Keeps() || through::Busy() || in.airborne) {
                b.stuck = true;
                return;
            }
            const auto turnTo = [&](float heading) {
                in.haveStick = in.turnInPlace = true;
                in.stickX = std::sin(heading), in.stickY = std::cos(heading);
            };
            in.mode = move::Mode::Orient, in.haveTarget = false;
            in.carve = in.snap = in.slide = false, in.stickRate = 0.0f;
            const float facing = actor.GetAngleZ();
            if (b.phase == Phase::Reaches || b.there || b.stuck) return turnTo(b.walk.To().facing);

            /// @note Her speed as the model has it: the actor's own trails it by a frame.
            move::Snapshot snap;
            const float    going  = move::Current(snap) ? std::hypot(snap.state.vx, snap.state.vy) : 0.0f;
            sprint::State  toggle;
            const bool     hurry  = sprint::Current(toggle) && toggle.wanted;
            const Gait     gait   = hurry || b.walk.Length() > lc::ApproachTunables{}.walkIn ? Gait::Run : Gait::Walk;
            const RE::NiPoint3 at = actor.GetPosition();
            const auto     step   = b.walk.Next({ at.x, at.y, at.z }, facing, going, speed::Standing(&actor, gait), dt);
            b.left                = std::hypot(b.walk.To().feet.x - at.x, b.walk.To().feet.y - at.y);
            switch (step.does) {
            case lc::Approach::Does::Goes:
                in.haveStick = true, in.turnInPlace = false, in.gait = gait;
                in.stickX = std::sin(step.heading), in.stickY = std::cos(step.heading);
                f.caps.forward = step.speed;
                break;
            case lc::Approach::Does::There: b.there = true; [[fallthrough]];
            case lc::Approach::Does::Turns: turnTo(step.heading); break;
            case lc::Approach::Does::Stuck: b.stuck = true; break;
            }
        }

        /// @note After the movement rules (100): what they allow her is what she is led at.
        [[maybe_unused]] const bool s_lead = component::Register({ "Item reach", 200, &Leading, &Lead });

    }  // namespace

    bool Leads()
    {
        const Phase p = g_phase.load(std::memory_order_acquire);
        return p == Phase::Goes || p == Phase::Reaches;
    }

    void Solve(const Hull& hull)
    {
        if (!g_asked.load(std::memory_order_acquire) || !hull.valid || !hull.world || !hull.collidable) return;
        lc::ReachBody body;
        ph::Vec3      at;
        lc::Hand      last;
        {
            Shared&          b = Both();
            std::scoped_lock lock(b.lock);
            if (!g_asked.exchange(false, std::memory_order_acq_rel) || b.phase != Phase::Asks) return;
            body = b.body, at = b.at, last = b.last;
        }
        constexpr float k     = ph::kHavokToGame;
        const float     sinks = body.top - body.feet.z;
        body.feet             = { hull.cx * k, hull.cy * k, hull.feetZ * k };
        body.top              = body.feet.z + sinks;

        const platform::physics::GameWorld world(hull.world, kStandTag);
        const platform::physics::LiveShape live(hull.collidable);
        const ph::ShapeRef                 shape(ph::ShapeRef{}, &live);
        const float                        up = (hull.collidable->getTransform().getTranslation()(2) - hull.feetZ) * k;
        const lc::SpotBody                 fit{ shape, up, ReadHullShape(hull).other };
        /// @note Loose things (layer 4, the items themselves among them) are pushed aside and reached over: they are in no one's way.
        ph::QueryFilter filter = SceneryFilter(*hull.collidable);
        filter.ignoreLayers |= 1ull << 4;

        /// @note Without a navmesh under her she goes straight.
        const auto  known = nodes::Known();
        const auto* nav   = known ? FloorOf(*known) : nullptr;
        const auto  from  = nav ? nav->Nearest(body.feet) : std::nullopt;

        std::vector<ph::Vec3> way;
        lc::StandProbe        probe;
        probe.floor = [&](float x, float y, float high, float low) -> std::optional<float> {
            const auto hit = world.CastRay({ x, y, high }, { x, y, low }, filter);
            return hit && hit->normal.z > 0.65f ? std::optional<float>(hit->point.z) : std::nullopt;
        };
        probe.fits = [&](const ph::Vec3& feet) {
            /// @note A table's top is a floor to a ray, but nobody's to walk on: the navmesh is not there.
            if (from) {
                const auto on = nav->Nearest(feet, { 40.0f, 40.0f, 24.0f });
                if (!on || std::fabs(on->z - feet.z) > 24.0f) return false;
            } else if (std::fabs(feet.z - body.feet.z) > 24.0f) return false;
            lc::Spot spot;
            spot.at = feet;
            lc::TrySpot(world, filter, fit, spot);
            return spot.fit == lc::SpotFit::Fits;
        };
        probe.clear = [&](const ph::Vec3& a, const ph::Vec3& b) {
            /// @brief What is this near the item (units) is the item, or what it lies on.
            constexpr float kOn = 14.0f;
            const auto      hit = world.CastRay(a, b, filter);
            return !hit || std::hypot(b.x - hit->point.x, b.y - hit->point.y, b.z - hit->point.z) <= kOn;
        };
        probe.way = [&](const ph::Vec3& feet) {
            if (from) {
                /// @note Walking only: none of our jumps and climbs on the way to a cup.
                hky::nav::PathResult path = nav->FindPath(*from, feet, { 40.0f, 40.0f, 24.0f }, 0);
                float                long_ = 0.0f;
                for (std::size_t i = 1; i < path.corners.size(); ++i)
                    long_ += std::hypot(path.corners[i].x - path.corners[i - 1].x, path.corners[i].y - path.corners[i - 1].y);
                if (path.complete && path.corners.size() >= 2 && long_ <= kLongest) {
                    way = std::move(path.corners), way.front() = body.feet;
                    return true;
                }
            }
            /// @note Straight at it: her body gets there over what she steps up, and the floor goes with her all the way.
            constexpr float       kStep = 18.0f, kEach = 24.0f, kDrops = 30.0f;
            std::vector<ph::Hit>  hits;
            ph::QueryFilter       walls = filter;
            walls.maxNormalZ = 0.68f, walls.rejectLeaving = true, walls.startTolerance = 1.5f;
            ph::Transform start;
            start.position = { body.feet.x, body.feet.y, body.feet.z + up + kStep };
            world.CastShape(shape, start, { feet.x, feet.y, feet.z + up + kStep }, walls, hits);
            if (!hits.empty()) return false;
            const float run = std::hypot(feet.x - body.feet.x, feet.y - body.feet.y);
            for (float d = kEach; d < run; d += kEach) {
                const float u = d / run, z = body.feet.z + (feet.z - body.feet.z) * u;
                if (!probe.floor(body.feet.x + (feet.x - body.feet.x) * u, body.feet.y + (feet.y - body.feet.y) * u, z + kDrops, z - kDrops)) return false;
            }
            way = { body.feet, feet };
            return true;
        };

        const char* why   = "";
        const auto  stand = lc::FindStand(body, at, last, probe, why);
        if (stand && stand->here) way = { body.feet, stand->feet };
        static int lines = 0;
        if (lines++ < 200) {
            if (stand)
                LOG_INFO("item reach: takes it {:.0f} up with the {} hand from ({:.0f}, {:.0f}, {:.0f}){}, {} corners{}", stand->high, lc::Name(stand->hand), stand->feet.x,
                         stand->feet.y, stand->feet.z, stand->here ? ", where she is" : "", way.size(), from ? "" : " (no navmesh here)");
            else LOG_INFO("item reach: nowhere to take it from: {}{}", why, from ? "" : " (no navmesh here)");
        }
        Shared&          b = Both();
        std::scoped_lock lock(b.lock);
        if (b.phase != Phase::Asks) return;
        b.answered = true, b.why = stand ? "" : why;
        if (stand) b.walk = lc::Approach(*stand, std::move(way));
    }

    bool On() { return Flag().load(std::memory_order_relaxed); }

    void SetOn(bool on)
    {
        if (Flag().exchange(on, std::memory_order_relaxed) == on) return;
        core::debug::SetValue("Character", "bItemReach", on ? "true" : "false");
        LOG_INFO("config: item reach is {}", on ? "on" : "off");
    }

    bool TakeOn() { return TakeFlag().load(std::memory_order_relaxed); }

    void Hands(std::array<hky::locomotion::HandAnswer, 2>& hand)
    {
        HandOut&         o = Out();
        std::scoped_lock lock(o.lock);
        if (o.hand == lc::Hand::None) return;
        hky::locomotion::HandAnswer& h = hand[static_cast<std::size_t>(o.hand)];
        h.weight = o.weight, h.at = o.at, h.normal = { 0.0f, 0.0f, 1.0f }, h.kind = lc::HoldKind::Top, h.held = true;
    }

    void SetTakeOn(bool on)
    {
        if (TakeFlag().exchange(on, std::memory_order_relaxed) == on) return;
        core::debug::SetValue("Character", "bItemReachTake", on ? "true" : "false");
        LOG_INFO("config: reaching to take items is {}", on ? "on" : "off");
    }

}  // namespace CB::feature::controller::itemreach
