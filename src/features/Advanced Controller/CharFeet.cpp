#include "PCH.h"

#include "CharFeet.h"
#include "CharDebugHud.h"
#include "CharMotionMatching.h"

#include <platform/game/Movement.h>
#include <platform/hooks/Override.h>
#include <platform/physics/GameWorld.h>

#include <Physics/Collide/Agent/Collidable/hkpCollidable.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <mutex>
#include <optional>
#include <vector>

namespace CB::feature::controller::feet {

    namespace {
        namespace ph   = hky::physics;
        namespace lc   = hky::locomotion;
        namespace game = CB::platform::game;
        using Frame    = platform::hooks::Override<&game::MovementControllerNPC_ComputeFrameMovement>;

        platform::physics::QueryTag kSettleTag{ "char.feet.settle" };

        constexpr float  k     = ph::kHavokToGame;
        /// @brief A landing is judged by what was told this long before it (seconds): about as long as a leg needs to be aimed.
        constexpr double kTold = 0.2;

        std::atomic<bool> g_on{ false };
        bool              Counting() { return On() || hud::On(); }
        constexpr std::size_t kEnough = 10;   ///< plants; fewer say nothing (a slider on its way)

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
        float  Run2(const ph::Vec3& a, const ph::Vec3& b) { return std::hypot(b.x - a.x, b.y - a.y); }

        /// @brief What was said of a foot's next landing, and when.
        struct Told {
            double        at = 0.0;
            float         in = 0.0f;
            ph::Vec3      clip;       ///< where the clip and the path put it
            lc::FootPlace place;
        };

        struct Foot {
            std::deque<Told> told;
            Told             next;
            bool             have = false;
            /// @brief The frame's alone: the plant under way, from the foot bone.
            bool             down = false;
            ph::Vec3         planted;
            float            slid = 0.0f;
        };

        struct State {
            std::mutex          lock;
            std::array<Foot, 2> feet;
            std::vector<float>  off, slid;   ///< each landing's distance from what was told, and each plant's slide; sorted
            int                 moved = 0, nowhere = 0, landings = 0;
            double              toldAt = -1.0e9;
            float               most = 0.0f, catchUp = 0.0f;   ///< what all of it is counted under
            int                 switches = 0;
            float               seconds  = 0.0f;   ///< played meanwhile
            std::size_t         plantsTold = 0;
        };
        State& S()
        {
            static State s;
            return s;
        }
        void  Insert(std::vector<float>& v, float x) { v.insert(std::upper_bound(v.begin(), v.end(), x), x); }
        float At(const std::vector<float>& v, float part) { return v.empty() ? 0.0f : v[static_cast<std::size_t>(part * static_cast<float>(v.size() - 1))]; }

        /// @brief The log's line for what was counted under the numbers it was counted under.
        void Tell(State& s, const char* when)
        {
            if (s.slid.size() < kEnough || s.slid.size() == s.plantsTold) return;
            s.plantsTold = s.slid.size();
            LOG_INFO("feet slide ({}): root limit {:.0f}, catch up {:.2f} s: {} plants, a foot slid {:.1f} while it was down, nine in ten within {:.1f}; {} clip changes in {:.0f} s", when, s.most,
                     s.catchUp, s.slid.size(), At(s.slid, 0.5f), At(s.slid, 0.9f), s.switches, s.seconds);
        }
        void Under(float& now, float to)
        {
            State&           s = S();
            std::scoped_lock lock(s.lock);
            if (std::fabs(now - to) < 1.0e-3f) return;
            Tell(s, "done");
            now = to;
            s.slid.clear(), s.off.clear(), s.landings = s.moved = s.nowhere = s.switches = 0, s.seconds = 0.0f, s.plantsTold = 0;
            /// @note The plant under way began under the old numbers.
            for (Foot& f : s.feet) f.down = false, f.slid = 1.0e6f;
        }

        /// @brief The frame: her foot bones as drawn, against what was told of them.
        void OnFrame(Frame::Next next, RE::MovementControllerNPC* controller, float deltaTime, game::MovementFrame* out)
        {
            next(controller, deltaTime, out);
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!Counting() || !player || deltaTime <= 0.0f) return;
            const auto& mc = player->GetActorRuntimeData().movementController;
            if (!mc || static_cast<void*>(mc.get()) != controller) return;
            static const RE::BSFixedString kBones[2] = { "NPC L Foot [Lft ]", "NPC R Foot [Rft ]" };
            lc::FeetPlaying   playing;
            RE::NiAVObject*   root = player->Get3D(false);
            const bool        have = root && motion::PlayerFeet(playing) && playing.feet && playing.feet->Has();
            State&            s    = S();
            const double      now  = Now();
            std::scoped_lock  lock(s.lock);
            for (std::size_t i = 0; i < 2; ++i) {
                Foot& f = s.feet[i];
                const RE::NiAVObject* bone = have ? root->GetObjectByName(kBones[i]) : nullptr;
                if (!bone) {
                    f.down = false;
                    continue;
                }
                const ph::Vec3 at{ bone->world.translate.x, bone->world.translate.y, bone->world.translate.z };
                const int      frame = std::clamp(static_cast<int>(std::lround(playing.time / playing.dt)), 0, playing.feet->Frames() - 1);
                const bool     down  = playing.feet->planted[i][static_cast<std::size_t>(frame)] != 0;
                if (down && !f.down) {
                    f.planted = at, f.slid = 0.0f;
                    const Told* told = nullptr;
                    for (const Told& t : f.told)
                        if (now - t.at >= kTold && now - t.at < 2.0 * kTold && (!told || t.at > told->at)) told = &t;
                    /// @note Only what was said of this landing: one told as further off was another's.
                    if (told && std::fabs(static_cast<float>(told->at + told->in - now)) < 0.15f) {
                        const float off = Run2(told->clip, at);
                        Insert(s.off, off), ++s.landings;
                        s.moved += told->place.fits && told->place.moved > 0.0f, s.nowhere += !told->place.fits;
                        if (s.landings <= 120)
                            LOG_INFO("feet: the {} came down {:.1f} from where it was told {:.2f} s before ({:.2f} s out); its place there {}, the bone {:.1f} over it", i ? "right" : "left",
                                     off, now - told->at, told->at + told->in - now,
                                     !told->place.fits ? std::string("is none") : told->place.moved > 0.0f ? std::format("is {:.0f} away", told->place.moved) : std::string("is the same"),
                                     told->place.fits ? at.z - told->place.at.z : 0.0f);
                    }
                    f.told.clear();
                }
                if (down) f.slid = (std::max)(f.slid, Run2(f.planted, at));
                if (!down && f.down && f.slid < 200.0f) Insert(s.slid, f.slid);
                f.down = down;
            }
            if (have) s.seconds += deltaTime;
            if (now - s.toldAt > 10.0) {
                s.toldAt = now;
                Tell(s, "so far");
                if (s.landings == 0) return;
                LOG_INFO("feet: {} landings, half within {:.1f} of where they were told and nine in ten within {:.1f}; a foot slides {:.1f} while it is down, nine in ten {:.1f}; "
                         "{} were moved to fit, {} had no place", s.landings, At(s.off, 0.5f), At(s.off, 0.9f), At(s.slid, 0.5f), At(s.slid, 0.9f), s.moved, s.nowhere);
            }
        }

        [[maybe_unused]] const bool s_subscribed = Frame::Subscribe(&OnFrame, platform::hooks::Priority::Normal, "CharFeet");
    }

    bool On() { return g_on.load(std::memory_order_relaxed); }
    void SetOn(bool on)
    {
        if (g_on.exchange(on, std::memory_order_relaxed) != on) LOG_INFO("config: the footfall test view is {} for this session", on ? "on" : "off");
    }

    void Allowed(float most) { Under(S().most, most); }
    void Played(float catchUp, bool switched)
    {
        Under(S().catchUp, catchUp);
        if (!switched) return;
        std::scoped_lock lock(S().lock);
        ++S().switches;
    }

    void Look(const Hull& hull, std::span<const lc::RootAhead> path)
    {
        if (!On() || !hull.valid || !hull.world || !hull.collidable || path.empty()) return;
        lc::FeetPlaying playing;
        State&          s   = S();
        const double    now = Now();
        if (!motion::PlayerFeet(playing)) return;
        const auto                         falls  = lc::NextFootfalls(playing, path);
        const platform::physics::GameWorld world(hull.world, kSettleTag);
        const ph::QueryFilter              filter = SceneryFilter(*hull.collidable);

        hud::Feet        out;
        const auto       at = [](const ph::Vec3& p) { return hud::Point{ p.x / k, p.y / k, p.z / k }; };
        std::scoped_lock lock(s.lock);
        for (std::size_t i = 0; i < 2; ++i) {
            const lc::Footfall& fall = falls[i];
            Foot&               f    = s.feet[i];
            hud::Feet::Foot&    h    = out.feet[i];
            h.down = fall.down;
            f.have = fall.found;
            if (!fall.found) continue;
            /// @note Asked of the world again only when it has gone somewhere else: the rays are for a place, not for a moment.
            const bool same = f.next.at > 0.0 && Run2(f.next.clip, fall.at) < 1.5f && std::fabs(f.next.clip.z - fall.at.z) < 8.0f;
            Told       told{ now, fall.in, fall.at, same ? f.next.place : lc::SettleFoot(world, filter, fall.at, fall.yaw) };
            if (same) told.clip = f.next.clip;
            f.next = told;
            told.clip = fall.at;
            f.told.push_back(told);
            while (!f.told.empty() && now - f.told.front().at > 3.0 * kTold) f.told.pop_front();
            h.found = true, h.in = fall.in, h.yaw = fall.yaw;
            h.clip  = at(fall.at);
            h.fits  = told.place.fits, h.moved = told.place.moved;
            h.place = at(told.place.fits ? told.place.at : fall.at);
            h.normal = { told.place.normal.x, told.place.normal.y, told.place.normal.z };
        }
        out.landings = s.landings, out.moved = s.moved, out.nowhere = s.nowhere;
        out.offHalf = At(s.off, 0.5f), out.offMost = At(s.off, 0.9f), out.slidHalf = At(s.slid, 0.5f), out.slidMost = At(s.slid, 0.9f);
        if (hud::On()) hud::Publish(out);
    }

}  // namespace CB::feature::controller::feet
