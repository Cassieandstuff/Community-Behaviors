#include "PCH.h"

#include "features/Attach/BoneHold.h"

#include <platform/game/Render.h>

#include <PluginLogger.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>

namespace CB::feature::attach {

    namespace {

        namespace lc = hky::locomotion;
        namespace ph = hky::physics;

        struct Hers {
            std::mutex                               lock;
            RE::ActorHandle                          body;
            std::uint32_t                            form = 0;
            RE::NiPointer<RE::NiAVObject>            root;    ///< the 3D the bones were looked up in: another one has others
            std::vector<RE::BSFixedString>           names;
            std::vector<RE::NiPointer<RE::NiAVObject>> bones;
            std::vector<ph::Transform>               seen;    ///< scratch
            lc::MovingParts                          parts;

            int           bone = -1;   ///< the one she holds, -1 none
            lc::HoldOn    hold;
            ph::Vec3      offset;
            lc::AttachPin pin;
            ph::Vec3      leaves, from;   ///< the last step's: what she goes on with, and the hold from her feet
            bool          stepped = false;
            float         held = 0.0f, told = 0.0f, worst = 0.0f, drawn = 0.0f;   ///< the log's: seconds held, since it was told, and the furthest off, in the steps and as drawn
        };
        Hers& H()
        {
            /// @note Never destroyed: what it points to may not be let go of once the engine is down.
            static Hers* const h = new Hers;
            return *h;
        }
        /// @brief Whether there is a body to look at, for the frame: it asks every present.
        std::atomic<bool> g_follows{ false };

        /// @note Column vectors, as NiMatrix3 turns a point.
        ph::Transform Of(const RE::NiTransform& t)
        {
            const auto&   m = t.rotate.entry;
            ph::Transform out;
            out.position = { t.translate.x, t.translate.y, t.translate.z }, out.scale = t.scale;
            ph::Quat    q;
            const float trace = m[0][0] + m[1][1] + m[2][2];
            if (trace > 0.0f) {
                const float s = std::sqrt(trace + 1.0f) * 2.0f;
                q             = { (m[2][1] - m[1][2]) / s, (m[0][2] - m[2][0]) / s, (m[1][0] - m[0][1]) / s, 0.25f * s };
            } else if (m[0][0] > m[1][1] && m[0][0] > m[2][2]) {
                const float s = std::sqrt(1.0f + m[0][0] - m[1][1] - m[2][2]) * 2.0f;
                q             = { 0.25f * s, (m[0][1] + m[1][0]) / s, (m[0][2] + m[2][0]) / s, (m[2][1] - m[1][2]) / s };
            } else if (m[1][1] > m[2][2]) {
                const float s = std::sqrt(1.0f + m[1][1] - m[0][0] - m[2][2]) * 2.0f;
                q             = { (m[0][1] + m[1][0]) / s, 0.25f * s, (m[1][2] + m[2][1]) / s, (m[0][2] - m[2][0]) / s };
            } else {
                const float s = std::sqrt(1.0f + m[2][2] - m[0][0] - m[1][1]) * 2.0f;
                q             = { (m[0][2] + m[2][0]) / s, (m[1][2] + m[2][1]) / s, 0.25f * s, (m[1][0] - m[0][1]) / s };
            }
            const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
            if (n > 0.0f) out.rotation = { q.x / n, q.y / n, q.z / n, q.w / n };
            return out;
        }

        /// @return the name of a bone that isn't there, or null
        const char* LookUp(Hers& h, RE::NiAVObject& root)
        {
            h.bones.clear(), h.root.reset(&root);
            for (const auto& name : h.names) {
                RE::NiAVObject* const bone = root.GetObjectByName(name);
                if (!bone) return name.c_str();
                h.bones.emplace_back(bone);
            }
            return nullptr;
        }

        void Clear(Hers& h)
        {
            h.body = {}, h.form = 0, h.root.reset(), h.names.clear(), h.bones.clear(), h.parts.Lose();
            g_follows.store(false, std::memory_order_release);
        }

        void See(Hers& h, float dt)
        {
            const auto            body = h.body.get();
            RE::NiAVObject* const root = body ? body->Get3D(false) : nullptr;
            /// @note Its 3D may be back in a moment, so it's watched on, and held on to until the parts are too old.
            if (!root || (root != h.root.get() && LookUp(h, *root))) {
                h.root.reset(), h.bones.clear();
                return;
            }
            h.seen.clear();
            for (const auto& bone : h.bones) h.seen.push_back(Of(bone->world));
            h.parts.See(h.seen, dt);
            if (h.bone < 0 || !h.stepped || h.held < 0.5f || h.bone >= static_cast<int>(h.seen.size())) return;
            const auto* const     player = RE::PlayerCharacter::GetSingleton();
            RE::NiAVObject* const her    = player ? player->Get3D(false) : nullptr;
            if (!her) return;
            const ph::Vec3     at = lc::PlaceOn(h.seen[h.bone], {}, h.hold).at;
            const RE::NiPoint3 to = her->world.translate;
            h.drawn = (std::max)(h.drawn, std::hypot(at.x - to.x - h.from.x, at.y - to.y - h.from.y, at.z - to.z - h.from.z));
        }

        /// @brief The frame is drawn: every bone is where the player sees it, and no job is writing it.
        void OnPresent(platform::game::PresentCall::Next next, std::uint32_t arg)
        {
            next(arg);
            if (!g_follows.load(std::memory_order_acquire)) return;
            auto* const ui = RE::UI::GetSingleton();
            const float dt = ui && ui->GameIsPaused() ? 0.0f : RE::GetSecondsSinceLastFrame();
            if (!(dt > 0.0f)) return;
            Hers&            h = H();
            std::scoped_lock lock(h.lock);
            if (h.form) See(h, dt);
        }

        [[maybe_unused]] const bool s_subscribed = platform::game::PresentCall::Subscribe(&OnPresent, platform::hooks::Priority::Normal, "Bone hold");

    }  // namespace

    bool Follow(RE::Actor& body, std::span<const std::string> bones)
    {
        Hers&            h = H();
        std::scoped_lock lock(h.lock);
        Clear(h);
        RE::NiAVObject* const root = body.Get3D(false);
        if (!root || bones.empty()) return false;
        for (const auto& name : bones) h.names.emplace_back(name.c_str());
        if (const char* missing = LookUp(h, *root)) {
            LOG_WARN("attach: {:08X} has no bone '{}': it is not followed", body.GetFormID(), missing);
            Clear(h);
            return false;
        }
        h.body = body.GetHandle(), h.form = body.GetFormID();
        See(h, 0.0f);
        g_follows.store(true, std::memory_order_release);
        LOG_INFO("attach: {} bone(s) of {:08X} are followed", h.bones.size(), h.form);
        return true;
    }

    void Unfollow()
    {
        Hers&            h = H();
        std::scoped_lock lock(h.lock);
        Clear(h);
    }

    std::uint32_t Followed()
    {
        Hers&            h = H();
        std::scoped_lock lock(h.lock);
        return h.form;
    }

    bool Pose(Bones& out)
    {
        Hers&            h = H();
        std::scoped_lock lock(h.lock);
        if (h.bones.empty() || !h.parts.Has(0)) return false;
        const auto now = h.parts.Seen(), before = h.parts.Before();
        out.now.assign(now.begin(), now.end()), out.before.assign(before.begin(), before.end()), out.dt = h.parts.Between();
        return true;
    }

    void Hold(int bone, const lc::HoldOn& hold, const ph::Vec3& offset, const lc::AttachPin::Tunables& t)
    {
        Hers&            h = H();
        std::scoped_lock lock(h.lock);
        /// @note The heading is kept from hold to hold: a pin begun anew would turn her in one step.
        if (h.bone < 0) h.pin.Begin(t), h.worst = h.drawn = h.held = h.told = 0.0f;
        else h.pin.Blend();
        h.bone = bone, h.hold = hold, h.offset = offset, h.stepped = false;
        LOG_INFO("attach: she holds on to bone {} ('{}')", bone, bone >= 0 && bone < static_cast<int>(h.names.size()) ? h.names[bone].c_str() : "none");
    }

    ph::Vec3 LetGo()
    {
        Hers&            h = H();
        std::scoped_lock lock(h.lock);
        if (h.bone < 0) return {};
        h.bone = -1, h.stepped = false;
        LOG_INFO("attach: she lets go of it, at {:.0f}/s", std::hypot(h.leaves.x, h.leaves.y, h.leaves.z));
        return h.leaves;
    }

    bool Holds()
    {
        Hers&            h = H();
        std::scoped_lock lock(h.lock);
        return h.bone >= 0;
    }

    std::optional<lc::AttachPin::Out> Carried(const ph::Vec3& feet, float facing, float dt, bool stopped)
    {
        Hers&            h = H();
        std::scoped_lock lock(h.lock);
        if (h.bone < 0) return std::nullopt;
        lc::AttachPin::In in;
        if (h.parts.Has(h.bone)) in.place = lc::PlaceOn(h.parts.Now(h.bone), h.parts.Motion(h.bone), h.hold);
        in.offset = h.offset, in.feet = feet, in.facing = facing, in.stopped = stopped, in.dt = dt;
        const auto out = h.pin.Step(in);
        h.parts.Step(dt), h.leaves = out.leaves;
        if (out.lost) {
            h.bone = -1, h.stepped = false;
            LOG_INFO("attach: she lost it ({}), at {:.0f}/s", out.why, std::hypot(out.leaves.x, out.leaves.y, out.leaves.z));
            return out;
        }
        const ph::Vec3 at = in.place->at;
        h.from = { at.x - feet.x - out.closes.x * dt, at.y - feet.y - out.closes.y * dt, at.z - feet.z - out.closes.z * dt }, h.stepped = true;
        /// @note As drawn is the one that counts: whether the steps and the frames agree on where the bone is, nothing but the game can say.
        h.held += dt, h.told += dt;
        if (h.held > 0.5f) h.worst = (std::max)(h.worst, out.miss);
        if (h.told >= 2.0f) {
            LOG_INFO("attach: on it for {:.1f} s, going {:.0f}/s, at the most {:.1f} off in the steps and {:.1f} as drawn", h.held,
                     std::hypot(out.rides.x, out.rides.y, out.rides.z), h.worst, h.drawn);
            h.told = h.worst = h.drawn = 0.0f;
        }
        return out;
    }

    std::optional<ph::Vec3> HoldFrom(const ph::Vec3& feet)
    {
        Hers&            h = H();
        std::scoped_lock lock(h.lock);
        if (h.bone < 0 || !h.stepped) return std::nullopt;
        return ph::Vec3{ feet.x + h.from.x, feet.y + h.from.y, feet.z + h.from.z };
    }

}  // namespace CB::feature::attach
