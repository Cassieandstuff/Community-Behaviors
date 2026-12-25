#include "PCH.h"

#include "core/serve/AnimationSummaries.h"

#include <hky/codec/Fnv1a.h>
#include <hky/disk/Disk.h>

#include <cstring>
#include <string>
#include <vector>

namespace CB::core::serve {

    namespace {

        /// @brief The file's first bytes; the number goes up whenever what follows changes shape.
        constexpr char          kMagic[4] = { 'C', 'B', 'A', 'S' };
        constexpr std::uint32_t kVersion  = 1;

        std::uint64_t HashOf(std::string_view text)
        {
            return hky::codec::Fnv1a64(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
        }

        struct Writer {
            std::string out;
            void        Bytes(const void* p, std::size_t n) { out.append(static_cast<const char*>(p), n); }
            template <class T>
            void Plain(T v)
            {
                Bytes(&v, sizeof v);
            }
            void Text(std::string_view s)
            {
                Plain(static_cast<std::uint32_t>(s.size()));
                Bytes(s.data(), s.size());
            }
        };

        /// @brief Reads what Writer wrote; every read past the end fails, and once failed it stays failed.
        struct Reader {
            std::string_view in;
            std::size_t      at = 0;
            bool             ok = true;
            bool             Bytes(void* p, std::size_t n)
            {
                if (!ok || n > in.size() - at) return ok = false;
                std::memcpy(p, in.data() + at, n);
                at += n;
                return true;
            }
            template <class T>
            T Plain()
            {
                T v{};
                Bytes(&v, sizeof v);
                return v;
            }
            std::string Text()
            {
                const auto n = Plain<std::uint32_t>();
                if (!ok || n > in.size() - at) {
                    ok = false;
                    return {};
                }
                std::string s(in.data() + at, n);
                at += n;
                return s;
            }
            /// @return a count, refused when even one byte an element couldn't fit in what's left.
            std::uint32_t Count()
            {
                const auto n = Plain<std::uint32_t>();
                if (ok && n > in.size() - at) ok = false;
                return ok ? n : 0;
            }
        };

        void PutDef(Writer& w, const hky::anim::AnimationDef& d)
        {
            w.Plain(d.duration);
            w.Plain(static_cast<std::uint8_t>(d.preload ? 1 : 0));
            w.Plain(static_cast<std::uint8_t>(d.motionTarget == hky::anim::AnimationDef::MotionTarget::MotionMatching ? 1 : 0));
            w.Plain(static_cast<std::uint32_t>(d.annotationTracks.size()));
            for (const auto& t : d.annotationTracks) {
                w.Text(t.trackName);
                w.Plain(static_cast<std::uint32_t>(t.annotations.size()));
                for (const auto& a : t.annotations) {
                    w.Plain(a.time);
                    w.Text(a.text);
                }
            }
            w.Plain(static_cast<std::uint8_t>(d.motion ? 1 : 0));
            if (d.motion) {
                w.Text(d.motion->duration);
                w.Plain(static_cast<std::uint32_t>(d.motion->translations.size()));
                for (const auto& s : d.motion->translations) w.Text(s);
                w.Plain(static_cast<std::uint32_t>(d.motion->rotations.size()));
                for (const auto& s : d.motion->rotations) w.Text(s);
            }
        }

        hky::anim::AnimationDef GetDef(Reader& r)
        {
            hky::anim::AnimationDef d;
            d.duration     = r.Plain<float>();
            d.preload      = r.Plain<std::uint8_t>() != 0;
            d.motionTarget = r.Plain<std::uint8_t>() != 0 ? hky::anim::AnimationDef::MotionTarget::MotionMatching
                                                          : hky::anim::AnimationDef::MotionTarget::AnimationData;
            for (std::uint32_t t = 0, nt = r.Count(); t < nt && r.ok; ++t) {
                auto& track     = d.annotationTracks.emplace_back();
                track.trackName = r.Text();
                for (std::uint32_t a = 0, na = r.Count(); a < na && r.ok; ++a) {
                    auto& ann = track.annotations.emplace_back();
                    ann.time  = r.Plain<float>();
                    ann.text  = r.Text();
                }
            }
            if (r.Plain<std::uint8_t>() != 0 && r.ok) {
                auto& m    = d.motion.emplace();
                m.duration = r.Text();
                for (std::uint32_t i = 0, n = r.Count(); i < n && r.ok; ++i) m.translations.push_back(r.Text());
                for (std::uint32_t i = 0, n = r.Count(); i < n && r.ok; ++i) m.rotations.push_back(r.Text());
            }
            return d;
        }

    }  // namespace

    void AnimationSummaries::Load(const std::filesystem::path& path, std::string_view stamp)
    {
        m_stamp.assign(stamp);
        m_loaded.clear();
        std::error_code ec;
        if (!std::filesystem::exists(path, ec)) return;
        const auto file = hky::disk::ReadFile(path);
        const auto drop = [&](const char* why) {
            m_loaded.clear();
            LOG_INFO("AnimData: the kept animation summaries are not used ({}): every animation is read again.", why);
        };
        /// @note The last 8 bytes are the FNV-1a 64 of all before them: a file cut short or changed in any byte fails.
        if (!file || file->size() < sizeof kMagic + 8) return drop("unreadable or too short");
        const std::string_view body(file->data(), file->size() - 8);
        std::uint64_t          sum = 0;
        std::memcpy(&sum, file->data() + body.size(), 8);
        if (sum != HashOf(body)) return drop("broken or half-written");

        Reader r{ body };
        char   magic[4]{};
        r.Bytes(magic, sizeof magic);
        if (!r.ok || std::memcmp(magic, kMagic, sizeof kMagic) != 0) return drop("not a summaries file");
        if (r.Plain<std::uint32_t>() != kVersion) return drop("another version");
        if (r.Text() != stamp || !r.ok) return drop("written by another build of the plugin");
        const std::uint32_t n = r.Count();
        m_loaded.reserve(n);
        for (std::uint32_t i = 0; i < n && r.ok; ++i) {
            std::string key = r.Text();
            Entry       e;
            e.size = r.Plain<std::uint64_t>();
            e.hash = r.Plain<std::uint64_t>();
            e.def  = GetDef(r);
            if (r.ok) m_loaded.insert_or_assign(std::move(key), std::move(e));
        }
        if (!r.ok || r.at != body.size()) return drop("its entries don't add up");
    }

    std::optional<hky::anim::AnimationDef> AnimationSummaries::Find(const std::string& key, std::string_view text) const
    {
        const auto it = m_loaded.find(key);
        if (it == m_loaded.end() || it->second.size != text.size() || it->second.hash != HashOf(text)) return std::nullopt;
        std::scoped_lock l(m_lock);
        ++m_hits;
        m_kept.insert_or_assign(key, it->second);
        return it->second.def;
    }

    void AnimationSummaries::Keep(const std::string& key, std::string_view text, const hky::anim::AnimationDef& def)
    {
        Entry e;
        e.size                      = text.size();
        e.hash                      = HashOf(text);
        e.def.duration              = def.duration;
        e.def.preload               = def.preload;
        e.def.motionTarget          = def.motionTarget;
        e.def.annotationTracks      = def.annotationTracks;
        if (def.motion) {
            auto& m        = e.def.motion.emplace();
            m.duration     = def.motion->duration;
            m.translations = def.motion->translations;
            m.rotations    = def.motion->rotations;
        }
        std::scoped_lock l(m_lock);
        m_kept.insert_or_assign(key, std::move(e));
    }

    std::size_t AnimationSummaries::Hits() const
    {
        std::scoped_lock l(m_lock);
        return m_hits;
    }

    bool AnimationSummaries::Save(const std::filesystem::path& path, std::string& err) const
    {
        Writer w;
        w.Bytes(kMagic, sizeof kMagic);
        w.Plain(kVersion);
        w.Text(m_stamp);
        std::scoped_lock l(m_lock);
        w.Plain(static_cast<std::uint32_t>(m_kept.size()));
        for (const auto& [key, e] : m_kept) {
            w.Text(key);
            w.Plain(e.size);
            w.Plain(e.hash);
            PutDef(w, e.def);
        }
        w.Plain(HashOf(w.out));
        return hky::disk::WriteFile(path, w.out, { .atomic = true }, &err);
    }

}  // namespace CB::core::serve
