#include "PCH.h"

#include "CharGround.h"

#include <core/debug/Settings.h>
#include <platform/game/Movement.h>
#include <platform/hooks/hookslib.h>
#include <platform/hooks/Override.h>
#include <platform/hooks/registry/Registry.h>
#include <platform/physics/GameWorld.h>
#include <platform/thread/Thread.h>

#include <RE/F/FindTriangleForLocationFilterCheckDeltaZ.h>
#include <RE/M/MovementControllerNPC.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>

/// @file
/// @brief The takedown's crash, tried alone (dragon-takedown.md, "Scene"; the calls in scene-editor/crash-landing-call.md): a debug key asks
///        the nearest flying dragon for a crash landing on the navmesh ahead of it, nobody on its back. One request, then a watch of 20 s that
///        logs what its flight made of it and every landing event of its graph, and ends.
/// @note  Behind the debug list's tools.dragon-crash (on by default in the test builds, off for a release), [Dragon] iCrashKey (U). Game code runs on the main thread only, and
///        only where this runtime's ids are known; otherwise it logs and does nothing.
/// @note  Refused (dragons-a-quest-needs.md): every Alduin by race, Paarthurnax and Odahviing by base form, any essential or protected
///        dragon, any in a running scene; also one that isn't cruising (fly state 2). No health is taken.

namespace CB::feature::controller::crash {

    namespace {

        namespace engine = CB::platform::hooks::engine;
        namespace hp     = hky::physics;
        using Request    = RE::BSTSmartPointer<RE::BSPathingRequest>;

        /// @brief How near a dragon must be; how far ahead of it the landing is asked for (the approach clip's own length lies before it);
        ///        how long the watch runs and how often it looks; how often and how many times the request is sent again when replaced.
        constexpr float  kNear = 4000.0f, kAhead = 3000.0f;
        constexpr double kWatchFor = 20.0, kLookEvery = 0.25, kResendEvery = 0.5;
        constexpr int    kResends = 10;
        /// @brief The request's fields past BSPathingRequest (crash-landing-call.md): the dragon's handle, the landing the path builder chose,
        ///        where it will really land, the kind (2: crash) and how far it may look for a clear spot.
        constexpr std::size_t kSize = 0x148, kActor = 0x100, kIdle = 0x108, kLands = 0x12c, kKind = 0x138, kSlack = 0x13c;
        constexpr std::uint32_t kCrash = 2;

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

        template <class T>
        T& At(const Request& r, std::size_t offset)
        {
            return *reinterpret_cast<T*>(reinterpret_cast<std::byte*>(r.get()) + offset);
        }

        bool Known()
        {
            return engine::Available(engine::FlyLandRequest_Ctor) && engine::Available(engine::FlyLandRequest_Type) &&
                   engine::Available(engine::Actor_FillFlyLandRequest) && engine::Available(engine::Actor_SendPathingRequest) &&
                   engine::Available(engine::Actor_GetPathingRequest) && engine::Available(engine::Pathing_ActorLocation) &&
                   engine::Available(engine::BSPathingLocation_SetPoint) && engine::Available(engine::Pathing_Singleton);
        }

        void Send(RE::Actor* a, Request* r)
        {
            using Fn = void (*)(RE::Actor*, Request*);
            reinterpret_cast<Fn>(engine::Resolve(engine::Actor_SendPathingRequest))(a, r);
        }
        Request Current(RE::Actor* a)
        {
            using Fn = void (*)(RE::Actor*, Request*);
            Request out;
            reinterpret_cast<Fn>(engine::Resolve(engine::Actor_GetPathingRequest))(a, &out);
            return out;
        }
        std::uint32_t FlyLandType()
        {
            using Fn = std::uint32_t (*)();
            return reinterpret_cast<Fn>(engine::Resolve(engine::FlyLandRequest_Type))();
        }

        /// @brief Where `r` stands in `a`'s pathing (the review, from 1.6.1170): 0 active, 1 the current one but stopped (finished or failed),
        ///        2 not the current one; -1 without a controller or the interface. The interface is looked up by name on every call, as the
        ///        game does: it isn't counted.
        int PathingState(RE::Actor& a, const Request& r)
        {
            /// @note Read in place, not copied: CommonLib gives MovementControllerNPC no count for a copy. The main thread holds the actor.
            const auto& controller = a.GetActorRuntimeData().movementController;
            if (!controller || !r) return -1;
            static const RE::BSFixedString name{ "IMovementQueryPathingState" };
            auto* query = controller->GetInterface2(name);
            if (!query) return -1;
            using Fn = std::uint32_t (*)(void*, const Request&);
            return static_cast<int>((*reinterpret_cast<Fn**>(query))[4](query, r));
        }
        const char* StateName(int state) { return state == 0 ? "active" : state == 1 ? "stopped" : state == 2 ? "not current" : "unknown"; }

        /// @brief Why `dragon` may not be crashed, or null when it may.
        const char* Refused(RE::Actor& dragon)
        {
            static constexpr RE::FormID kAlduinRace = 0x000E7713, kNamed[] = { 0x0003C57C, 0x00045920, 0x000F6850 };   ///< Skyrim.esm
            const auto* race = dragon.GetRace();
            const auto* base = dragon.GetActorBase();
            if (race && race->GetFormID() == kAlduinRace) return "it is Alduin";
            if (base && std::ranges::find(kNamed, base->GetFormID()) != std::end(kNamed)) return "it is Paarthurnax or Odahviing";
            if (dragon.IsEssential() || dragon.IsProtected()) return "it is essential or protected";
            if (dragon.GetCurrentScene()) return "it is in a running scene";
            if (dragon.IsDead() || !dragon.Get3D() || !dragon.GetActorRuntimeData().currentProcess || !dragon.GetWorldspace()) return "it isn't alive and loaded outdoors";
            if (dragon.AsActorState()->GetFlyState() != RE::FLY_STATE::kCruising) return "it isn't cruising (fly state 2)";
            return nullptr;
        }

        /// @brief The graph's landing events of the dragon watched, logged as they come.
        class Events final : public RE::BSTEventSink<RE::BSAnimationGraphEvent> {
        public:
            double since = 0.0;
            RE::BSEventNotifyControl ProcessEvent(const RE::BSAnimationGraphEvent* e, RE::BSTEventSource<RE::BSAnimationGraphEvent>*) override
            {
                if (!e || !e->tag.c_str()) return RE::BSEventNotifyControl::kContinue;
                const std::string_view tag = e->tag.c_str();
                const bool landing = tag.find("Flight") != std::string_view::npos || tag.find("Land") != std::string_view::npos ||
                                     tag.find("Crash") != std::string_view::npos || tag.find("Forceful") != std::string_view::npos;
                if (landing) LOG_INFO("dragon crash: {:.2f} s, its graph: {}", Now() - since, tag);
                return RE::BSEventNotifyControl::kContinue;
            }
        };

        /// @brief The one request and its watch. Main thread only.
        struct Watch {
            bool            on = false;
            RE::ActorHandle dragon;
            Request         ours;
            RE::NiPoint3    asked;
            double          started = 0.0, lookedAt = 0.0, sentAt = 0.0;
            int             resends = 0;
            Events          events;
        };
        Watch& W()
        {
            static Watch* w = new Watch;   ///< never destroyed: at exit the game is down before statics go
            return *w;
        }
        std::atomic<bool>   g_watching{ false };
        std::atomic<double> g_due{ 0.0 };

        /// @pre The main thread.
        void End(const char* why)
        {
            Watch& w = W();
            if (!w.on) return;
            if (const auto dragon = w.dragon.get()) dragon->RemoveAnimationGraphEventSink(&w.events);
            w.ours.reset();
            w.on = false, g_watching.store(false);
            LOG_INFO("dragon crash: the watch ends ({})", why);
        }

        Request Build(RE::Actor& dragon, const RE::NiPoint3& want, RE::NiPoint3& at);
        bool    HasMover(const RE::Actor& a);

        /// @brief One look of the watch. @pre The main thread.
        void Look()
        {
            Watch&       w      = W();
            if (!w.on) return;
            const double now    = Now();
            const auto   dragon = w.dragon.get();
            if (!dragon || dragon->IsDead() || !dragon->Get3D() || !HasMover(*dragon)) return End("the dragon is gone, dead or without its mover");
            if (now - w.started >= kWatchFor) return End("20 s");
            const Request cur      = Current(dragon.get());
            const bool    mine     = cur && cur.get() == w.ours.get();
            const bool    flyLand  = cur && cur->GetType() == FlyLandType();
            std::string   idle     = "none";
            RE::NiPoint3  lands;
            std::uint32_t kind     = 0;
            if (flyLand) {
                if (const auto* form = At<RE::TESIdleForm*>(cur, kIdle))
                    idle = std::format("{:08X} '{}'", form->GetFormID(), form->animEventName.c_str() ? form->animEventName.c_str() : "");
                lands = At<RE::NiPoint3>(cur, kLands), kind = At<std::uint32_t>(cur, kKind);
            }
            const auto*   package = dragon->GetActorRuntimeData().currentProcess ? dragon->GetActorRuntimeData().currentProcess->GetRunningPackage() : nullptr;
            bool          injured = false;
            dragon->GetGraphVariableBool("Injured", injured);
            const RE::NiPoint3 at = dragon->GetPosition();
            /// @note "Ours" isn't "still running": the game keeps a finished or failed request as the current one. Stopped while it still
            ///       cruises is a landing that ended without landing it, most likely a failed path.
            const int oursState = PathingState(*dragon, w.ours), curState = cur ? PathingState(*dragon, cur) : -1;
            LOG_INFO("dragon crash: {:.2f} s, ours {}, the current {}; its request {} (fly-land {}, kind {}), the landing {}, lands at ({:.0f}, {:.0f}, {:.0f}), {:.0f} from asked; "
                     "fly state {}, at ({:.0f}, {:.0f}, {:.0f}), {:.0f}/s, {}in combat, package {:08X}, injured {}",
                     now - w.started, StateName(oursState), StateName(curState), !cur ? "none" : mine ? "ours" : "another", flyLand, kind, idle, lands.x, lands.y, lands.z, flyLand ? lands.GetDistance(w.asked) : -1.0f,
                     static_cast<int>(dragon->AsActorState()->GetFlyState()), at.x, at.y, at.z, dragon->DoGetMovementSpeed(), dragon->IsInCombat() ? "" : "not ",
                     package ? package->GetFormID() : 0u, injured);
            /// @note Replaced by its AI, sent again (the game does so for the dragon you ride): a new request, at most every kResendEvery and
            ///       kResends times, only while it still cruises, may still be asked, and what replaced ours isn't a landing of its own (the
            ///       game leaves an active fly-land request alone). A landed dragon's walk or attack is never overwritten.
            if (!mine && !(flyLand && curState == 0) && w.resends < kResends && now - w.sentAt >= kResendEvery) {
                if (const char* why = Refused(*dragon)) {
                    LOG_INFO("dragon crash: its request was replaced, not sent again: {}", why);
                    w.resends = kResends;
                } else if (RE::NiPoint3 at; (w.ours = Build(*dragon, w.asked, at))) {
                    Request sent = w.ours;
                    Send(dragon.get(), &sent);
                    w.sentAt = now, ++w.resends;
                    LOG_INFO("dragon crash: its request was replaced; a new one sent ({} of {})", w.resends, kResends);
                } else {
                    LOG_INFO("dragon crash: its request was replaced; no navmesh for a new one");
                    w.resends = kResends;
                }
            }
        }

        /// @brief Whether `a` has the mover its pathing goes through (actor +0x148): Send and Current use it unchecked, as the game's own calls do.
        /// @note `actorMover`, the field before the movement controller (+0x148 and +0x150 on 1.6.1170; CommonLib's comments are SE's).
        bool HasMover(const RE::Actor& a) { return a.GetActorRuntimeData().actorMover != nullptr; }

        /// @brief A new crash-landing request for `dragon` toward `want`, put on the navmesh (`at`: where): made, filled from where it is now,
        ///        its fields set after the fill as the game does. Empty without a navmesh there. A new one each time: the fill writes its start.
        /// @pre The main thread.
        Request Build(RE::Actor& dragon, const RE::NiPoint3& want, RE::NiPoint3& at)
        {
            void* pathing = *reinterpret_cast<void**>(engine::Resolve(engine::Pathing_Singleton));
            if (!pathing) return {};
            alignas(RE::BSPathingLocation) std::byte raw[sizeof(RE::BSPathingLocation)]{};
            auto& place = *reinterpret_cast<RE::BSPathingLocation*>(raw);
            using LocFn = void* (*)(void*, RE::BSPathingLocation*, RE::Actor*);
            using SetFn = void (*)(RE::BSPathingLocation*, const RE::NiPoint3*);
            reinterpret_cast<LocFn>(engine::Resolve(engine::Pathing_ActorLocation))(pathing, &place, &dragon);
            reinterpret_cast<SetFn>(engine::Resolve(engine::BSPathingLocation_SetPoint))(&place, &want);
            RE::FindTriangleForLocationFilterCheckDeltaZ any;
            if (!place.ResolveToClosestNavmeshAndTriangle(any)) {
                std::destroy_at(&place);
                return {};
            }
            at = place.location;
            using MakeFn = RE::BSPathingRequest* (*)(void*);
            using FillFn = void (*)(RE::Actor*, Request*, const RE::NiPoint3*, RE::TESObjectCELL*, RE::TESWorldSpace*, float, void*);
            void*   mem = RE::malloc(kSize);
            Request req(reinterpret_cast<MakeFn>(engine::Resolve(engine::FlyLandRequest_Ctor))(mem));
            reinterpret_cast<FillFn>(engine::Resolve(engine::Actor_FillFlyLandRequest))(&dragon, &req, &place.location, dragon.GetParentCell(), dragon.GetWorldspace(), -1.0f,
                                                                                         nullptr);
            std::destroy_at(&place);
            At<RE::ActorHandle>(req, kActor) = dragon.GetHandle();
            At<std::uint32_t>(req, kKind)    = kCrash;
            At<float>(req, kSlack)           = (std::numeric_limits<float>::max)();
            return req;
        }

        /// @brief The key's ask. @pre The main thread.
        void Ask()
        {
            if (W().on) {
                End("asked again");
                return;
            }
            if (!Known()) {
                LOG_WARN("dragon crash: this game's version lacks one of the request's ids: nothing asked");
                return;
            }
            auto* player = RE::PlayerCharacter::GetSingleton();
            auto* lists  = RE::ProcessLists::GetSingleton();
            static auto* key = RE::TESForm::LookupByEditorID<RE::BGSKeyword>("ActorTypeDragon");
            if (!key) {
                LOG_WARN("dragon crash: no ActorTypeDragon keyword in the load order: nothing asked");
                return;
            }
            if (!player || !lists) return;
            RE::NiPointer<RE::Actor> best;
            float                    nearest = kNear;
            const RE::NiPoint3       me      = player->GetPosition();
            for (const RE::ActorHandle& handle : lists->highActorHandles) {
                const auto a = handle.get();
                if (!a || !a->HasKeyword(key)) continue;
                const float d = a->GetPosition().GetDistance(me);
                if (d >= nearest) continue;
                if (const char* why = !HasMover(*a) ? "it has no mover" : Refused(*a)) {
                    LOG_INFO("dragon crash: not {} ({:.0f} away): {}", a->GetDisplayFullName(), d, why);
                    continue;
                }
                best = a, nearest = d;
            }
            if (!best) {
                LOG_INFO("dragon crash: no dragon that may be asked within {:.0f}", kNear);
                return;
            }
            /// @note The ground ahead of it, by one ray down against the scenery, then the navmesh under it: the path builder wants a triangle.
            auto* ctrl = reinterpret_cast<::bhkCharacterController*>(player->GetCharController());
            if (!ctrl || !IsProxy(*ctrl)) return;
            const Hull                              hull = GetHull(*ctrl);
            if (!hull.valid || !hull.world || !hull.collidable) return;
            static platform::physics::QueryTag      tag{ "char.dragon.crash" };
            const platform::physics::GameWorld      world(hull.world, tag);
            const RE::NiPoint3 at   = best->GetPosition();
            const float        yaw  = best->GetAngleZ();
            const hp::Vec3     over { at.x + std::sin(yaw) * kAhead, at.y + std::cos(yaw) * kAhead, at.z + 500.0f };
            const auto         hit  = world.CastRay(over, { over.x, over.y, over.z - 30000.0f }, SceneryFilter(*hull.collidable));
            if (!hit) {
                LOG_INFO("dragon crash: no ground under ({:.0f}, {:.0f}) ahead of {}", over.x, over.y, best->GetDisplayFullName());
                return;
            }
            const RE::NiPoint3 ground{ hit->point.x, hit->point.y, hit->point.z };
            RE::NiPoint3  point;
            const Request req = Build(*best, ground, point);
            if (!req) {
                LOG_INFO("dragon crash: no navmesh at ({:.0f}, {:.0f}, {:.0f}) ahead of {}: nothing asked", ground.x, ground.y, ground.z, best->GetDisplayFullName());
                return;
            }
            Request sent = req;
            Send(best.get(), &sent);

            Watch& w = W();
            w.on = true, w.dragon = best->GetHandle(), w.ours = req, w.asked = point;
            w.started = w.lookedAt = w.sentAt = Now(), w.resends = 0, w.events.since = w.started;
            best->AddAnimationGraphEventSink(&w.events);
            g_due.store(w.started + kLookEvery), g_watching.store(true);
            LOG_INFO("dragon crash: asked {} ({:.0f} away, fly state {}) for a crash landing at ({:.0f}, {:.0f}, {:.0f}) on the navmesh, {:.0f} ahead",
                     best->GetDisplayFullName(), nearest, static_cast<int>(best->AsActorState()->GetFlyState()), point.x, point.y, point.z, kAhead);
        }

        /// @brief [Dragon] iCrashKey, 0x16 (U) by default; only with tools.dragon-crash on, and not in a menu.
        class Key final : public RE::BSTEventSink<RE::InputEvent*> {
        public:
            static Key& Get()
            {
                static Key k;
                return k;
            }
            void Register()
            {
                if (m_registered.load(std::memory_order_acquire)) return;
                auto* devices  = RE::BSInputDeviceManager::GetSingleton();
                bool  expected = false;
                if (devices && m_registered.compare_exchange_strong(expected, true)) {
                    m_key = static_cast<std::uint32_t>(std::strtoul(core::debug::Value("Dragon", "iCrashKey", "22").c_str(), nullptr, 0));
                    devices->AddEventSink(this);
                }
            }
            RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_event, RE::BSTEventSource<RE::InputEvent*>*) override
            {
                auto* ui = RE::UI::GetSingleton();
                if (!m_key || !ui || ui->GameIsPaused() || ui->IsMenuOpen(RE::Console::MENU_NAME)) return RE::BSEventNotifyControl::kContinue;
                for (RE::InputEvent* e = a_event ? *a_event : nullptr; e; e = e->next) {
                    const RE::ButtonEvent* b = e->AsButtonEvent();
                    if (b && b->IsDown() && b->GetDevice() == RE::INPUT_DEVICE::kKeyboard && b->GetIDCode() == m_key)
                        platform::thread::OnGameThread([] { Ask(); });
                }
                return RE::BSEventNotifyControl::kContinue;
            }

        private:
            std::atomic<bool> m_registered{ false };
            std::uint32_t     m_key = 0;
        };

        /// @brief The player's frame registers the key once (with the debug entry on) and posts the watch's looks to the main thread when due.
        using Frame = platform::hooks::Override<&platform::game::MovementControllerNPC_ComputeFrameMovement>;
        void OnFrame(Frame::Next next, RE::MovementControllerNPC* controller, float deltaTime, platform::game::MovementFrame* out)
        {
            next(controller, deltaTime, out);
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!out || !player) return;
            const auto& mc = player->GetActorRuntimeData().movementController;
            if (!mc || static_cast<void*>(mc.get()) != controller) return;
            static const bool on = core::debug::On("tools.dragon-crash");
            if (!on) return;
            Key::Get().Register();
            if (!g_watching.load(std::memory_order_relaxed)) return;
            const double now = Now();
            if (now < g_due.load()) return;
            g_due.store(now + kLookEvery);
            platform::thread::OnGameThread([] { Look(); });
        }

        [[maybe_unused]] const bool s_subscribed = Frame::Subscribe(&OnFrame, platform::hooks::Priority::Normal, "CharDragonCrash");

    }  // namespace

}  // namespace CB::feature::controller::crash
