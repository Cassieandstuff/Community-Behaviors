#include "PCH.h"

#include "CharDragon.h"


#include <core/debug/Settings.h>
#include <hky/locomotion/SkinHolds.h>
#include <platform/thread/Thread.h>

#include <BSHavok/bhkCharacterController.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

/// @note Declared here, not by CharHang.h and CharRail.h: those bring Holds.h, whose Hold clashes with Hop.h's, which SkinHolds.h brings.
namespace CB::feature::controller::hang {
    std::uint32_t JumpPresses();
    std::uint32_t SneakPresses();
}
namespace CB::feature::controller::rail {
    bool Stick(bool& pushing, float& heading);
}

namespace CB::feature::controller::dragon {

    namespace {

        namespace ph = hky::physics;
        namespace lc = hky::locomotion;

        constexpr float k = 69.99125f;   ///< game units per Havok unit

        /// @brief How near a dragon has to be for any of this to wake (units), and how often the game thread looks for one (seconds).
        constexpr float  kNear = 4000.0f;
        constexpr double kScanEvery = 0.5;
        /// @brief A catch within this long of her hands meeting the hold is taken (seconds); a longer one waits for a later step.
        constexpr float kCatchWithin = 0.35f;
        /// @brief How long the move from one hold to the next takes at the least and the most (seconds).
        constexpr float kMoveLeast = 0.25f, kMoveMost = 0.8f;
        /// @brief Shortcut body: on its back (skin facing up past kBack) she crouches kReach behind the hold, kOnSkin off the skin; on a
        ///        flank she hangs kDrop under it, kOut off the skin. Her hands, from her feet in flight, for the catch: kHands up.
        constexpr float kBack = 0.5f, kReach = 30.0f, kOnSkin = 4.0f, kDrop = 137.0f, kOut = 15.0f, kHands = 130.0f;
        /// @brief Off by Jump: up and along the stick on top of the hold's own speed (units/s).
        constexpr float kJumpUp = 350.0f, kJumpOn = 200.0f;
        constexpr std::uint32_t kNoCharacterCollisions = 1u << 27;

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
        ph::Vec3 Add(ph::Vec3 a, ph::Vec3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
        ph::Vec3 Sub(ph::Vec3 a, ph::Vec3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
        ph::Vec3 Mul(ph::Vec3 a, float s) { return { a.x * s, a.y * s, a.z * s }; }
        float    Len(ph::Vec3 a) { return std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z); }
        ph::Vec3 Lerp(ph::Vec3 a, ph::Vec3 b, float t) { return Add(a, Mul(Sub(b, a), t)); }

        /// @brief `m` (p' = m p, NiMatrix3's rows) as a quaternion.
        ph::Quat QuatOf(const RE::NiMatrix3& m)
        {
            const auto& e     = m.entry;
            const float trace = e[0][0] + e[1][1] + e[2][2];
            ph::Quat    q;
            if (trace > 0.0f) {
                const float s = std::sqrt(trace + 1.0f) * 2.0f;
                q             = { (e[2][1] - e[1][2]) / s, (e[0][2] - e[2][0]) / s, (e[1][0] - e[0][1]) / s, 0.25f * s };
            } else if (e[0][0] > e[1][1] && e[0][0] > e[2][2]) {
                const float s = std::sqrt(1.0f + e[0][0] - e[1][1] - e[2][2]) * 2.0f;
                q             = { 0.25f * s, (e[0][1] + e[1][0]) / s, (e[0][2] + e[2][0]) / s, (e[2][1] - e[1][2]) / s };
            } else if (e[1][1] > e[2][2]) {
                const float s = std::sqrt(1.0f + e[1][1] - e[0][0] - e[2][2]) * 2.0f;
                q             = { (e[0][1] + e[1][0]) / s, 0.25f * s, (e[1][2] + e[2][1]) / s, (e[0][2] - e[2][0]) / s };
            } else {
                const float s = std::sqrt(1.0f + e[2][2] - e[0][0] - e[1][1]) * 2.0f;
                q             = { (e[0][2] + e[2][0]) / s, (e[1][2] + e[2][1]) / s, 0.25f * s, (e[1][0] - e[0][1]) / s };
            }
            const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
            return n > 0.0f ? ph::Quat{ q.x / n, q.y / n, q.z / n, q.w / n } : ph::Quat{};
        }

        /// @brief The holds of one dragon model, found once on a worker thread.
        struct Model {
            std::shared_future<std::shared_ptr<const lc::SkinHolds>> holds;
        };

        /// @brief The nearest dragon, as the game thread last saw it.
        struct Seen {
            RE::ActorHandle dragon;
            std::string     path;    ///< its body's .nif, under meshes
            float           distance = 0.0f;
        };

        enum class Phase : std::uint8_t { None, Hung, Moving };

        struct State {
            std::mutex lock;
            std::optional<Seen>          seen;
            double                       scannedAt = -1.0e9;
            std::atomic<bool>            scanning{ false };
            std::map<std::string, Model> models;

            /// @brief The dragon she is on or near: its bones by SkinHolds::bones, their pose now and before.
            RE::ActorHandle                     dragon;
            RE::NiPointer<RE::NiAVObject>        root;
            std::shared_ptr<const lc::SkinHolds> holds;
            std::vector<RE::NiAVObject*>        bones;
            std::vector<ph::Transform>          pose, posePrev;
            double                              poseAt = -1.0, posePrevAt = -1.0;
            float                               frame = 1.0f / 60.0f;   ///< seconds between the last two distinct poses

            Phase    phase = Phase::None;
            int      hold = -1, to = -1;
            ph::Vec3 from;                 ///< Moving: her feet where it began, when it began from no hold (the catch)
            float    moved = 0.0f, moveFor = 0.0f;
            std::uint32_t jumps = 0, sneaks = 0;
            bool     hadNoCollide = false;
            double   loggedAt = -1.0e9;
            int      lines = 0;
        };

        State& S()
        {
            static State s;
            return s;
        }

        std::atomic<bool> g_on{ false };

        /// @brief settings `[Dragon] iAttachKey`, a DirectInput scan code; 0x25 (K) by default, 0 off. It does nothing with no dragon near.
        class AttachKey final : public RE::BSTEventSink<RE::InputEvent*> {
        public:
            static AttachKey& Get()
            {
                static AttachKey a;
                return a;
            }
            void Register()
            {
                if (m_registered.load(std::memory_order_acquire)) return;
                auto* devices  = RE::BSInputDeviceManager::GetSingleton();
                bool  expected = false;
                if (devices && m_registered.compare_exchange_strong(expected, true)) {
                    m_key = static_cast<std::uint32_t>(std::strtoul(core::debug::Value("Dragon", "iAttachKey", "37").c_str(), nullptr, 0));
                    devices->AddEventSink(this);
                    LOG_INFO("dragon: the key that puts her on the nearest dragon is scan code {:#x}", m_key);
                }
            }
            bool Take() { return m_pressed.exchange(false, std::memory_order_relaxed); }
            RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_event, RE::BSTEventSource<RE::InputEvent*>*) override
            {
                for (RE::InputEvent* e = a_event ? *a_event : nullptr; e && m_key; e = e->next) {
                    const RE::ButtonEvent* b = e->AsButtonEvent();
                    if (b && b->IsDown() && b->GetDevice() == RE::INPUT_DEVICE::kKeyboard && b->GetIDCode() == m_key) m_pressed.store(true, std::memory_order_relaxed);
                }
                return RE::BSEventNotifyControl::kContinue;
            }

        private:
            std::atomic<bool> m_registered{ false }, m_pressed{ false };
            std::uint32_t     m_key = 0;
        };

        /// @brief The body's .nif of `actor`'s race skin, under meshes; dragon.nif when it names none.
        std::string BodyPath(RE::Actor& actor)
        {
            std::string path;
            auto*       base = actor.GetActorBase();
            auto*       skin = base && base->skin ? base->skin : actor.GetRace() ? actor.GetRace()->skin : nullptr;
            if (skin)
                for (auto* addon : skin->armorAddons)
                    if (addon && addon->bipedModels[0].GetModel() && *addon->bipedModels[0].GetModel()) {
                        path = addon->bipedModels[0].GetModel();
                        break;
                    }
            if (path.empty()) path = "Actors\\Dragon\\Character Assets\\Dragon.nif";
            return "meshes\\" + path;
        }

        /// @brief On the game thread: the nearest living dragon within kNear of the player.
        void Scan()
        {
            std::optional<Seen> best;
            auto*               player = RE::PlayerCharacter::GetSingleton();
            auto*               lists  = RE::ProcessLists::GetSingleton();
            static auto*        key    = RE::TESForm::LookupByEditorID<RE::BGSKeyword>("ActorTypeDragon");
            if (player && lists && key) {
                const RE::NiPoint3 at = player->GetPosition();
                for (const RE::ActorHandle& handle : lists->highActorHandles) {
                    const auto actor = handle.get();
                    if (!actor || actor->IsDead() || !actor->Get3D() || !actor->HasKeyword(key)) continue;
                    const float d = actor->GetPosition().GetDistance(at);
                    if (d < kNear && (!best || d < best->distance)) best = Seen{ handle, BodyPath(*actor), d };
                }
            }
            State&           s = S();
            std::scoped_lock lock(s.lock);
            if (best && !s.models.contains(best->path)) {
                const std::string path = best->path;
                /// @note Read here, on the game thread, the way the game reads a file; the search for holds runs on a worker.
                std::vector<std::byte> bytes;
                RE::BSResourceNiBinaryStream stream(path);
                if (stream.good()) {
                    char chunk[65536];
                    for (;;) {
                        const std::uint32_t before = stream.tell();
                        stream.read(chunk, sizeof(chunk));
                        const std::uint32_t got = stream.tell() - before;
                        bytes.insert(bytes.end(), reinterpret_cast<const std::byte*>(chunk), reinterpret_cast<const std::byte*>(chunk) + got);
                        if (got < sizeof(chunk)) break;
                    }
                }
                LOG_INFO("dragon: {} is {:.0f} away; its body '{}' is {} bytes", best->dragon.get() ? best->dragon.get()->GetDisplayFullName() : "?", best->distance, path, bytes.size());
                s.models[path].holds = std::async(std::launch::async, [path, bytes = std::move(bytes)]() -> std::shared_ptr<const lc::SkinHolds> {
                                           if (bytes.empty()) return nullptr;
                                           lc::SkinMesh mesh;
                                           std::string  error;
                                           if (!lc::SkinMeshFromNif(bytes, mesh, &error)) {
                                               LOG_WARN("dragon: '{}' gave no skin: {}", path, error);
                                               return nullptr;
                                           }
                                           auto holds = std::make_shared<lc::SkinHolds>(lc::FindSkinHolds(mesh));
                                           LOG_INFO("dragon: '{}': {} points, {} bones, {} holds", path, mesh.points.size(), holds->bones.size(), holds->holds.size());
                                           return holds;
                                       }).share();
            }
            s.seen = best;
        }

        /// @brief Takes `s.seen`'s dragon as the one: its 3D, its holds once found, its bones by name. @pre The lock is held.
        bool Bind(State& s)
        {
            if (s.phase != Phase::None) {
                const auto on = s.dragon.get();
                return on && s.root && on->Get3D() == s.root.get();
            }
            if (!s.seen) return false;
            const auto actor = s.seen->dragon.get();
            if (!actor) return false;
            auto* root = actor->Get3D();
            auto  m    = s.models.find(s.seen->path);
            if (!root || m == s.models.end() || !m->second.holds.valid() ||
                m->second.holds.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                return false;
            const auto holds = m->second.holds.get();
            if (!holds || holds->holds.empty()) return false;
            if (s.dragon == s.seen->dragon && s.root.get() == root && s.holds == holds) return true;
            s.dragon = s.seen->dragon, s.root.reset(root), s.holds = holds;
            s.bones.assign(holds->bones.size(), nullptr);
            int missing = 0;
            for (std::size_t i = 0; i < holds->bones.size(); ++i)
                if (!(s.bones[i] = root->GetObjectByName(holds->bones[i].c_str()))) ++missing;
            s.pose.clear(), s.posePrev.clear(), s.poseAt = s.posePrevAt = -1.0;
            LOG_INFO("dragon: bound, {} holds on {} bones ({} not in its 3D)", holds->holds.size(), holds->bones.size(), missing);
            return true;
        }

        /// @brief Reads the bones' drawn pose; when it has moved since the last read, the last one becomes the one before. @pre The lock is held.
        void ReadPose(State& s)
        {
            std::vector<ph::Transform> now(s.bones.size());
            for (std::size_t i = 0; i < s.bones.size(); ++i) {
                if (!s.bones[i]) continue;
                const RE::NiTransform& w = s.bones[i]->world;
                now[i]                   = { { w.translate.x, w.translate.y, w.translate.z }, QuatOf(w.rotate), w.scale };
            }
            const double t = Now();
            if (s.pose.empty()) {
                s.pose = s.posePrev = now, s.poseAt = s.posePrevAt = t;
                return;
            }
            bool moved = false;
            for (std::size_t i = 0; i < now.size() && !moved; ++i) moved = !(now[i] == s.pose[i]);
            if (!moved) return;
            s.posePrev = std::move(s.pose), s.posePrevAt = s.poseAt;
            s.pose = std::move(now), s.poseAt = t;
            s.frame = std::clamp(static_cast<float>(s.poseAt - s.posePrevAt), 1.0f / 240.0f, 0.1f);
        }

        /// @brief Hold `i` now, led on by its own velocity for `lead` seconds; `velocity` is that velocity. @pre The lock is held.
        lc::SkinHoldNow Lead(const State& s, int i, float lead, ph::Vec3& velocity)
        {
            const lc::SkinHoldNow now  = lc::PlaceSkinHold(s.holds->holds[i], s.pose);
            const lc::SkinHoldNow prev = lc::PlaceSkinHold(s.holds->holds[i], s.posePrev);
            velocity                   = Mul(Sub(now.at, prev.at), 1.0f / s.frame);
            lc::SkinHoldNow led        = now;
            led.at                     = Add(now.at, Mul(velocity, lead));
            return led;
        }

        /// @brief Where her feet go for a hold `h` (the shortcut body). `facing` is the way the dragon heads, level, unit.
        ph::Vec3 FeetFor(const lc::SkinHoldNow& h, ph::Vec3 facing)
        {
            if (h.skin.z >= kBack) return Add(Sub(h.at, Mul(facing, kReach)), Mul(h.skin, kOnSkin));
            const float l = std::hypot(h.skin.x, h.skin.y);
            const ph::Vec3 out = l > 1.0e-3f ? ph::Vec3{ h.skin.x / l, h.skin.y / l, 0.0f } : ph::Vec3{};
            return Add(h.at, Add(Mul(out, kOut), { 0.0f, 0.0f, -kDrop }));
        }

        ph::Vec3 FacingOf(const State& s)
        {
            const auto  actor = s.dragon.get();
            const float a     = actor ? actor->GetAngleZ() : 0.0f;
            return { std::sin(a), std::cos(a), 0.0f };
        }

        void Collide(::bhkCharacterController& c, State& s, bool on)
        {
            if (on) s.hadNoCollide = (c.m_flags & kNoCharacterCollisions) != 0, c.m_flags |= kNoCharacterCollisions;
            else if (!s.hadNoCollide) c.m_flags &= ~kNoCharacterCollisions;
        }

        void Begin(::bhkCharacterController& c, State& s, int hold, const ph::Vec3& feet, float seconds, const char* how)
        {
            s.phase = Phase::Moving, s.hold = -1, s.to = hold, s.from = feet, s.moved = 0.0f;
            s.moveFor = std::clamp(seconds, 0.12f, kMoveMost);
            Collide(c, s, true);
            g_on.store(true, std::memory_order_relaxed);
            const auto& h = s.holds->holds[hold];
            LOG_INFO("dragon: {} hold {} on '{}' (in the bone at ({:.1f}, {:.1f}, {:.1f}), size {:.0f}, weight {:.2f}), {:.2f} s to it", how, hold,
                     s.holds->bones[h.bone], h.at.x, h.at.y, h.at.z, h.size, h.weight, s.moveFor);
        }

    }  // namespace

    bool On() { return g_on.load(std::memory_order_relaxed); }

    Out Step(::bhkCharacterController& c, const Hull& hull, const ph::Vec3& velocity, bool falling, float dt)
    {
        State& s = S();
        AttachKey::Get().Register();
        {
            /// @note The look for a dragon runs on the game thread, every kScanEvery: the process lists are its.
            const double now = Now();
            bool         idle = false;
            {
                std::scoped_lock lock(s.lock);
                idle = now - s.scannedAt >= kScanEvery && !s.scanning.load();
                if (idle) s.scannedAt = now, s.scanning.store(true);
            }
            if (idle && !platform::thread::OnGameThread([] {
                    Scan();
                    S().scanning.store(false);
                }))
                s.scanning.store(false);
        }
        std::scoped_lock lock(s.lock);
        const bool          attach = AttachKey::Get().Take();
        const std::uint32_t jumps = hang::JumpPresses(), sneaks = hang::SneakPresses();
        const bool          jump = jumps != std::exchange(s.jumps, jumps), sneak = sneaks != std::exchange(s.sneaks, sneaks);
        if (s.phase == Phase::None && (!s.seen || !hull.valid)) {
            if (attach) LOG_INFO("dragon: the attach key, but no dragon within {:.0f}", kNear);
            return {};
        }
        if (!Bind(s)) {
            if (attach) LOG_INFO("dragon: the attach key, but its holds aren't found yet");
            if (s.phase != Phase::None) {
                s.phase = Phase::None, g_on.store(false), Collide(c, s, false);
                LOG_INFO("dragon: lost it (gone, or its 3D changed); she falls");
                return { Does::Off, velocity };
            }
            return {};
        }
        ReadPose(s);
        const ph::Vec3 feet{ hull.cx * k, hull.cy * k, hull.feetZ * k };
        const ph::Vec3 facing = FacingOf(s);
        const float    lead   = s.frame;   ///< the drawn bones are a frame old: led on by one
        lc::SkinAsk    ask;
        ask.pose = s.pose, ask.posePrev = s.posePrev, ask.dt = s.frame;
        ask.hands = Add(feet, { 0.0f, 0.0f, kHands }), ask.velocity = velocity;
        {
            bool  pushing = false;
            float heading = 0.0f;
            rail::Stick(pushing, heading);
            ask.stick = pushing ? ph::Vec3{ std::sin(heading), std::cos(heading), 0.0f } : ph::Vec3{};
        }

        if (s.phase == Phase::None) {
            if (attach) {
                int   best = -1;
                float near_ = 1.0e9f;
                for (std::size_t i = 0; i < s.holds->holds.size(); ++i) {
                    const lc::SkinHoldNow h = lc::PlaceSkinHold(s.holds->holds[i], s.pose);
                    if (h.skin.z < kBack) continue;
                    if (const float d = Len(Sub(h.at, feet)); d < near_) near_ = d, best = static_cast<int>(i);
                }
                if (best < 0) {
                    LOG_INFO("dragon: the attach key, but none of its {} holds faces up", s.holds->holds.size());
                    return {};
                }
                /// @note At once: put where she hangs from it on the game thread, then hung there; the follow takes up what it moved since.
                Begin(c, s, best, feet, 0.0f, "the attach key puts her on");
                s.phase = Phase::Hung, s.hold = best, s.to = -1;
                ph::Vec3 v;
                const ph::Vec3 there = FeetFor(Lead(s, best, s.frame, v), facing);
                platform::thread::OnGameThread([there] {
                    if (auto* player = RE::PlayerCharacter::GetSingleton()) player->SetPosition({ there.x, there.y, there.z + 2.0f }, true);
                });
            } else if (falling && jump && velocity.z < 0.0f) {
                const lc::SkinPick pick = lc::CatchSkinHold(*s.holds, ask);
                LOG_INFO("dragon: Jump falling at ({:.0f}, {:.0f}, {:.0f}), {:.0f} from it: {}", velocity.x, velocity.y, velocity.z, s.seen ? s.seen->distance : 0.0f,
                         pick.hold < 0 ? std::string("no hold in reach") : std::format("hold {} in {:.2f} s at {:.0f}/s", pick.hold, pick.seconds, pick.speed));
                if (pick.hold < 0 || pick.seconds > kCatchWithin) return {};
                Begin(c, s, pick.hold, feet, pick.seconds, "she catches");
            } else
                return {};
        }

        Out out;
        out.does = Does::Holds;
        ph::Vec3 holdVelocity;
        ph::Vec3 want;
        if (s.phase == Phase::Moving) {
            const lc::SkinHoldNow to = Lead(s, s.to, lead, holdVelocity);
            ph::Vec3              v;
            const ph::Vec3        start = s.hold >= 0 ? FeetFor(Lead(s, s.hold, lead, v), facing) : s.from;
            s.moved += dt;
            const float u = std::clamp(s.moved / s.moveFor, 0.0f, 1.0f), e = u * u * (3.0f - 2.0f * u);
            want = Lerp(start, FeetFor(to, facing), e);
            if (u >= 1.0f) s.phase = Phase::Hung, s.hold = s.to, s.to = -1;
        } else {
            const lc::SkinHoldNow h = Lead(s, s.hold, lead, holdVelocity);
            want                    = FeetFor(h, facing);
            if (jump || sneak) {
                out.does     = Does::Off;
                out.velocity = jump ? Add(holdVelocity, Add(Mul(ask.stick, kJumpOn), { 0.0f, 0.0f, kJumpUp })) : holdVelocity;
            } else if (Len(ask.stick) > 0.0f) {
                ask.on                  = s.hold;
                const lc::SkinPick pick = lc::NextSkinHold(*s.holds, ask);
                if (pick.hold >= 0 && pick.hold != s.hold) {
                    s.phase = Phase::Moving, s.to = pick.hold, s.moved = 0.0f, s.moveFor = std::clamp(pick.seconds, kMoveLeast, kMoveMost);
                    LOG_INFO("dragon: on from hold {} to hold {} on '{}', {:.2f} s{}", s.hold, pick.hold, s.holds->bones[s.holds->holds[pick.hold].bone], s.moveFor,
                             pick.leap ? ", a leap" : "");
                }
            }
        }
        if (out.does == Does::Off) {
            LOG_INFO("dragon: off hold {} by {} at ({:.0f}, {:.0f}, {:.0f}), {:.0f}/s of it the hold's", s.hold, jump ? "Jump" : "Sneak (let go)", out.velocity.x, out.velocity.y,
                     out.velocity.z, Len(holdVelocity));
            s.phase = Phase::None, s.hold = s.to = -1, g_on.store(false), Collide(c, s, false);
            return out;
        }
        out.velocity = Mul(Sub(want, feet), 1.0f / (std::max)(dt, 1.0e-4f));
        if (const double now = Now(); now - s.loggedAt >= 0.1 && s.lines < 3000) {
            s.loggedAt = now, ++s.lines;
            const int       on = s.phase == Phase::Moving ? s.to : s.hold;
            const auto&     h  = s.holds->holds[on];
            const auto      at = lc::PlaceSkinHold(h, s.pose);
            const auto      actor = s.dragon.get();
            LOG_INFO("dragon: {} hold {} '{}' at ({:.0f}, {:.0f}, {:.0f}) skin z {:.2f}, at {:.0f}/s, led {:.0f} over {:.3f} s; feet ({:.0f}, {:.0f}, {:.0f}) "
                     "want ({:.0f}, {:.0f}, {:.0f}), {:.0f} off; her v ({:.0f}, {:.0f}, {:.0f}); the dragon {:.0f} from her",
                     s.phase == Phase::Moving ? "moving to" : "on", on, s.holds->bones[h.bone], at.at.x, at.at.y, at.at.z, at.skin.z, Len(holdVelocity),
                     Len(holdVelocity) * lead, lead, feet.x, feet.y, feet.z, want.x, want.y, want.z, Len(Sub(want, feet)), out.velocity.x, out.velocity.y,
                     out.velocity.z, actor ? actor->GetPosition().GetDistance({ feet.x, feet.y, feet.z }) : -1.0f);
        }
        return out;
    }

}  // namespace CB::feature::controller::dragon
