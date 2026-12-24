#include <config/components/Components.h>

#include "../../../include/CB-Components.h"

#include <hky/codec/Fnv1a.h>
#include <hky/codec/resource/PathKey.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <tuple>

namespace CB::config::components {

    namespace {

        constexpr std::uint32_t kMaxComponents = 4096;
        constexpr std::size_t   kMaxText       = 255;

        /// @return why `s` can't be a name or path, or empty when it can.
        std::string TextProblem(const char* s, bool required)
        {
            if (!s) return required ? "is missing" : std::string();
            const std::size_t n = strnlen(s, kMaxText + 1);
            if (n == 0) return required ? "is empty" : std::string();
            if (n > kMaxText) return "is longer than 255 bytes";
            for (std::size_t k = 0; k < n; ++k) {
                const auto c = static_cast<unsigned char>(s[k]);
                if (c < 0x20 || c == 0x7F) return "holds a control character";
            }
            return {};
        }

        bool Zero(const unsigned char* p, std::size_t from, std::size_t to)
        {
            for (std::size_t k = from; k < to; ++k)
                if (p[k]) return false;
            return true;
        }

        const char* TypeName(std::uint32_t type)
        {
            switch (type) {
            case CB_COMPONENT_BOOL: return "VARIABLE_TYPE_BOOL";
            case CB_COMPONENT_INT8: return "VARIABLE_TYPE_INT8";
            case CB_COMPONENT_INT16: return "VARIABLE_TYPE_INT16";
            case CB_COMPONENT_INT32: return "VARIABLE_TYPE_INT32";
            case CB_COMPONENT_REAL: return "VARIABLE_TYPE_REAL";
            case CB_COMPONENT_VECTOR3: return "VARIABLE_TYPE_VECTOR3";
            case CB_COMPONENT_VECTOR4: return "VARIABLE_TYPE_VECTOR4";
            case CB_COMPONENT_QUATERNION: return "VARIABLE_TYPE_QUATERNION";
            default: return nullptr;
            }
        }

        /// @brief Writes the outcome back into the message, each field only where `size` and `dataLen` both hold it.
        void WriteBack(void* data, std::uint32_t dataLen, std::uint32_t size, const Outcome& o)
        {
            const auto fits = [&](std::size_t end) { return end <= size && end <= dataLen; };
            auto*      m    = static_cast<CB_ComponentsMessage*>(data);
            if (fits(offsetof(CB_ComponentsMessage, status) + 4)) m->status = o.status;
            if (fits(offsetof(CB_ComponentsMessage, readVersion) + 4)) m->readVersion = CB_COMPONENTS_VERSION;
            if (fits(offsetof(CB_ComponentsMessage, detail) + sizeof m->detail)) {
                const std::size_t n = (std::min)(o.detail.size(), sizeof m->detail - 1);
                std::memcpy(m->detail, o.detail.data(), n);
                m->detail[n] = '\0';
            }
        }

    }  // namespace

    Outcome Read(void* data, std::uint32_t dataLen, std::string_view sender, bool closed, std::vector<Declaration>& out)
    {
        Outcome o;
        if (!data || dataLen < 8) {
            o.status = CB_COMPONENTS_INVALID;
            o.detail = "the message is too short to hold its version and size";
            return o;
        }
        const auto*         bytes   = static_cast<const unsigned char*>(data);
        const std::uint32_t version = *static_cast<const std::uint32_t*>(data);
        const std::uint32_t size    = static_cast<const std::uint32_t*>(data)[1];
        const auto          finish  = [&](std::uint32_t status, std::string detail) {
            o.status = status;
            o.detail = std::move(detail);
            WriteBack(data, dataLen, size, o);
            return o;
        };
        if (closed) return finish(CB_COMPONENTS_LATE, "declarations closed before this message: send from kPostLoad or kPostPostLoad");
        if (size < sizeof(CB_ComponentsMessage))
            return finish(CB_COMPONENTS_INVALID, std::format("size {} is below version 1's {}", size, sizeof(CB_ComponentsMessage)));
        if (size > dataLen) return finish(CB_COMPONENTS_INVALID, std::format("size {} is past the {} bytes sent", size, dataLen));
        if (version == 0) return finish(CB_COMPONENTS_INVALID, "version 0");
        if (version > CB_COMPONENTS_VERSION)
            return finish(CB_COMPONENTS_NEWER, std::format("version {}; this Community Behaviors reads {}", version, CB_COMPONENTS_VERSION));
        if (!Zero(bytes, sizeof(CB_ComponentsMessage), size))
            return finish(CB_COMPONENTS_NEWER, "the message has fields past version 1's that are not 0");

        const auto& m = *static_cast<const CB_ComponentsMessage*>(data);
        if (m.componentSize < sizeof(CB_Component) || m.componentSize % 8)
            return finish(CB_COMPONENTS_INVALID, std::format("componentSize {} is below {} or not a multiple of 8", m.componentSize,
                                                             sizeof(CB_Component)));
        if (m.count > kMaxComponents)
            return finish(CB_COMPONENTS_INVALID, std::format("{} components; at most {} a message", m.count, kMaxComponents));
        if (m.count && !m.components) return finish(CB_COMPONENTS_INVALID, "components is null");

        std::vector<Declaration> taken;
        taken.reserve(m.count);
        const std::string source = "plugin:" + std::string(sender);
        for (std::uint32_t i = 0; i < m.count; ++i) {
            const auto* raw = reinterpret_cast<const unsigned char*>(m.components) + static_cast<std::size_t>(i) * m.componentSize;
            const auto& c   = *reinterpret_cast<const CB_Component*>(raw);
            const auto  bad = [&](std::uint32_t status, std::string why) {
                const std::string who = c.name && TextProblem(c.name, true).empty() ? std::format(" '{}'", c.name) : std::string();
                return finish(status, std::format("component {}{}: {}", i, who, why));
            };
            if (!Zero(raw, sizeof(CB_Component), m.componentSize)) return bad(CB_COMPONENTS_NEWER, "fields past version 1's that are not 0");
            if (c.reserved0 || c.reserved1) return bad(CB_COMPONENTS_NEWER, "a reserved field is not 0");
            if (c.kind == 0) return bad(CB_COMPONENTS_INVALID, "kind 0");
            if (c.kind > CB_COMPONENT_VARIABLE) return bad(CB_COMPONENTS_NEWER, std::format("kind {} is unknown", c.kind));
            if (auto p = TextProblem(c.name, true); !p.empty()) return bad(CB_COMPONENTS_INVALID, "the name " + p);
            if (auto p = TextProblem(c.project, true); !p.empty()) return bad(CB_COMPONENTS_INVALID, "the project " + p);
            if (auto p = TextProblem(c.graph, false); !p.empty()) return bad(CB_COMPONENTS_INVALID, "the graph " + p);

            Declaration d;
            d.source  = source;
            d.isEvent = c.kind == CB_COMPONENT_EVENT;
            d.project = hky::codec::resource::PathKey(c.project);
            d.graph   = c.graph ? hky::codec::resource::PathKey(c.graph) : std::string();
            d.name    = c.name;
            if (d.isEvent) {
                if (c.type) return bad(CB_COMPONENTS_INVALID, "an event has type 0");
            } else {
                if (c.type < CB_COMPONENT_BOOL)
                    return bad(CB_COMPONENTS_INVALID, std::format("type {} (a Havok type number? use CB_COMPONENT_*)", c.type));
                const char* type = TypeName(c.type);
                if (!type) return bad(CB_COMPONENTS_NEWER, std::format("type {} is unknown", c.type));
                d.type = type;
                switch (c.type) {
                case CB_COMPONENT_BOOL:
                    if (c.value.i != 0 && c.value.i != 1) return bad(CB_COMPONENTS_INVALID, std::format("a BOOL of {}", c.value.i));
                    d.word = c.value.i;
                    break;
                case CB_COMPONENT_INT8:
                    if (c.value.i < -128 || c.value.i > 127) return bad(CB_COMPONENTS_INVALID, std::format("an INT8 of {}", c.value.i));
                    d.word = c.value.i;
                    break;
                case CB_COMPONENT_INT16:
                    if (c.value.i < -32768 || c.value.i > 32767) return bad(CB_COMPONENTS_INVALID, std::format("an INT16 of {}", c.value.i));
                    d.word = c.value.i;
                    break;
                case CB_COMPONENT_INT32: d.word = c.value.i; break;
                case CB_COMPONENT_REAL:
                    if (!std::isfinite(c.value.f[0])) return bad(CB_COMPONENTS_INVALID, "a REAL that is not a finite number");
                    d.word = std::bit_cast<std::int32_t>(c.value.f[0]);
                    break;
                default: {
                    const int n = c.type == CB_COMPONENT_VECTOR3 ? 3 : 4;
                    for (int k = 0; k < n; ++k) {
                        if (!std::isfinite(c.value.f[k])) return bad(CB_COMPONENTS_INVALID, "a component that is not a finite number");
                        d.quad[static_cast<std::size_t>(k)] = c.value.f[k];
                    }
                }
                }
            }
            taken.push_back(std::move(d));
        }
        out.insert(out.end(), std::make_move_iterator(taken.begin()), std::make_move_iterator(taken.end()));
        return finish(CB_COMPONENTS_TAKEN, std::format("{} component(s) taken", taken.size()));
    }

    void Sort(std::vector<Declaration>& decls)
    {
        const auto key = [](const Declaration& d) {
            return std::tie(d.isEvent, d.name, d.project, d.graph, d.type, d.word, d.quad);
        };
        std::stable_sort(decls.begin(), decls.end(), [&](const Declaration& a, const Declaration& b) { return key(a) < key(b); });
    }

    std::uint64_t Hash(const std::vector<Declaration>& decls)
    {
        std::string text;
        for (const Declaration& d : decls)
            text += std::format("{}\t{}\t{}\t{}\t{}\t{}\t{:08x}\t{:08x} {:08x} {:08x} {:08x}\n", d.source, d.isEvent ? "event" : "variable",
                                d.project, d.graph, d.name, d.type, static_cast<std::uint32_t>(d.word), std::bit_cast<std::uint32_t>(d.quad[0]),
                                std::bit_cast<std::uint32_t>(d.quad[1]), std::bit_cast<std::uint32_t>(d.quad[2]),
                                std::bit_cast<std::uint32_t>(d.quad[3]));
        return hky::codec::Fnv1a64(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    }

}  // namespace CB::config::components
