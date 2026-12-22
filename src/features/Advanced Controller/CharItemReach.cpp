#include "PCH.h"

#include "CharItemReach.h"

#include "CharDebugHud.h"
#include "CharHands.h"

#include <core/debug/Settings.h>
#include <core/ui/UiInput.h>
#include <platform/game/Player.h>
#include <platform/hooks/hookslib.h>

#include <hky/locomotion/Reach.h>

#include <PluginLogger.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <mutex>
#include <string_view>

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
        /// @brief She has moved this far from where she pressed: the reach ends at once, and the item is still taken.
        constexpr float kWalkedOff = 30.0f;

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
            float               miss = -1.0f;        ///< how far the palm is from it now; -1 unknown
            bool                active = false;
        };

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

        /// @return nullptr when a press on `ref` should be held for her hand, `look` then saying which and where; else why it is
        ///         taken at once (a literal).
        const char* WhyAtOnce(RE::PlayerCharacter& player, RE::TESObjectREFR& ref, Look& look)
        {
            if (const auto* camera = RE::PlayerCamera::GetSingleton(); camera && camera->IsInFirstPerson()) return "first person";
            if (player.IsOnMount()) return "on a horse";
            if (player.AsActorState()->IsSwimming()) return "swimming";
            if (player.IsInCombat()) return "in combat";
            Selection& sel = Sel();
            if (!LookAt(player, ref, sel.ref == ref.GetHandle() ? sel.hand : lc::Hand::None, look)) return "not an item, or not loaded";
            return lc::CannotReach(look.body, look.pick, look.at);
        }

        /// @brief Takes the held item now. When it is still selected the game's own press runs (its perk choice menus and
        ///        sounds); when the selection has moved on, its activation is called directly.
        void Finish(RE::PlayerCharacter& player, const char* how)
        {
            Reach& r = Pending();
            if (!r.active) return;
            r.active = false;
            /// @note The hand comes back from where it got to, whatever happens to the item.
            const double now = Now();
            Back()           = { r.hand, r.at, Ease((now - r.startedAt) / kHandOut), now };
            const RE::NiPointer<RE::TESObjectREFR> ref = r.ref.get();
            if (!ref || ref->IsDeleted() || ref->IsDisabled() || !ref->GetParentCell()) return Note("gone before her hand came");
            const auto* pick = RE::CrosshairPickData::GetSingleton();
            if (pick && pick->GetActiveTarget() == r.ref) {
                g_passing = true;
                game::PlayerCharacter_ActivatePickRef(&player);
                g_passing = false;
            } else {
                ref->ActivateRef(&player, 0, nullptr, ref->extraList.GetCount(), false);
            }
            Note(how);
        }

        /// @brief The Activate press. A short press on an item she can reach is held; anything else runs as before.
        /// @note  A press while one is held takes that item at once, so quick looting stays quick and no press is lost; on
        ///        the same item it is that press's pickup.
        void OnPress(Press::Next next, RE::PlayerCharacter* player)
        {
            if (g_passing || !player || !TakeFlag().load(std::memory_order_relaxed)) return next(player);
            const auto*               pick   = RE::CrosshairPickData::GetSingleton();
            const RE::ObjectRefHandle target = pick ? pick->GetActiveTarget() : RE::ObjectRefHandle{};
            if (Pending().active) {
                const bool same = target == Pending().ref;
                Finish(*player, "pressed again");
                if (same) return;
            }
            const RE::NiPointer<RE::TESObjectREFR> ref = target.get();
            if (!ref) return next(player);
            Look look;
            if (const char* why = WhyAtOnce(*player, *ref, look)) {
                Note(why);
                return next(player);
            }
            Pending() = { target, Now(), V(player->GetPosition()), look.pick.hand, look.at, -1.0f, true };
            Note("reaching");
        }

        [[maybe_unused]] const bool s_press = Press::Subscribe(&OnPress, platform::hooks::Priority::Normal, "Item reach");

        /// @brief Moves a held reach on: the place again (an item can be knocked), how near the palm is, and the end: the palm
        ///        touches, or her arm has gone as far as it goes, or at once when she moves off, fights, or it is switched off.
        void Settle(RE::PlayerCharacter& player, double now)
        {
            Reach& r = Pending();
            if (!r.active) return;
            const RE::NiPointer<RE::TESObjectREFR> ref = r.ref.get();
            if (Look look; ref && LookAt(player, *ref, r.hand, look)) {
                const ph::Vec3 shoulder = look.body.shoulder[static_cast<std::size_t>(r.hand)];
                r.at = look.handle.fixed ? look.handle.at : lc::NearestOn(look.handle.box, shoulder);
            }
            r.miss = hands::PalmOff(&player, static_cast<std::size_t>(r.hand), { r.at.x, r.at.y, r.at.z });
            const double   t    = now - r.startedAt;
            const ph::Vec3 feet = V(player.GetPosition());
            if (!TakeFlag().load(std::memory_order_relaxed)) Finish(player, "switched off");
            else if (t >= kHandOut && r.miss >= 0.0f && r.miss <= kTouch) Finish(player, "her hand touched it");
            else if (t >= kHandOut + kGiveUp) Finish(player, "as near as her arm gets");
            else if (std::hypot(feet.x - r.feet.x, feet.y - r.feet.y) > kWalkedOff) Finish(player, "she moved off");
            else if (player.IsInCombat()) Finish(player, "combat");
        }

        /// @brief States the reaching (or returning) hand for Hands to put over CharHands' answer.
        void PublishHand(double now)
        {
            const Reach&  r = Pending();
            const Return& b = Back();
            lc::Hand      hand   = lc::Hand::None;
            ph::Vec3      at;
            float         weight = 0.0f;
            if (r.active) hand = r.hand, at = r.at, weight = Ease((now - r.startedAt) / kHandOut);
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
            Settle(*player, now);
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
