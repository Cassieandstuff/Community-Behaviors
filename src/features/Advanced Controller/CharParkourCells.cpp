#include "PCH.h"

#include "CharParkourCells.h"

#include "CharCells.h"
#include "platform/world/World.h"

#include <hky/locomotion/NavCells.h>
#include <hky/locomotion/PlaceNodes.h>

#include <array>
#include <vector>

namespace CB::feature::controller::cells {

    namespace {
        namespace lc    = hky::locomotion;
        namespace ph    = hky::physics;
        namespace world = CB::platform::world;

        constexpr int   kSlotBits = 23, kSlots = 64;
        constexpr int   kLocal    = (1 << kSlotBits) - 1;
        constexpr float kCell     = 4096.0f;
    }

    struct ParkourCells::Impl {
        struct Slot {
            std::shared_ptr<const lc::NavCellBuild> build;
            std::unique_ptr<lc::PlaceNodes>         nodes;
            RE::FormID                              cell = 0;
        };
        lc::HopBody                   body;
        std::array<Slot, kSlots>      slots;
        int                           here = -1, held = -1;
        /// @brief The next slot a new build takes: round the ring, so an id let go is not soon another build's.
        int                           next = 0;
        std::vector<lc::ParkourNode>  found, old;   ///< reused

        void Drop(int s)
        {
            Slot& slot = slots[static_cast<std::size_t>(s)];
            slot.nodes.reset();
            Release(std::move(slot.build));
            slot = {};
        }

        static int SlotOf(int id) { return id < 0 ? -1 : (id >> kSlotBits) < kSlots ? id >> kSlotBits : -1; }

        int Take(RE::FormID cell, std::shared_ptr<const lc::NavCellBuild> b, int keep)
        {
            for (int s = 0; s < kSlots; ++s)
                if (slots[static_cast<std::size_t>(s)].build == b) return s;
            for (int k = 0; k < kSlots; ++k) {
                const int s = (next + k) % kSlots;
                if (s == keep || slots[static_cast<std::size_t>(s)].build) continue;
                Slot& slot = slots[static_cast<std::size_t>(s)];
                slot.build = std::move(b), slot.cell = cell;
                slot.nodes = std::make_unique<lc::PlaceNodes>(*slot.build->place, *slot.build->chain, slot.build->field.get(), slot.build->models, body);
                next       = (s + 1) % kSlots;
                return s;
            }
            return -1;
        }
    };

    ParkourCells::ParkourCells(const lc::HopBody& body) : m(std::make_unique<Impl>()) { m->body = body; }
    ParkourCells::~ParkourCells() = default;

    void ParkourCells::Update(const ph::Vec3& at, int on)
    {
        const int held = Impl::SlotOf(on);
        m->held        = held >= 0 && m->slots[static_cast<std::size_t>(held)].build ? held : -1;
        const RE::FormID cell = world::CellAt(at);
        auto             b    = cell ? Built(cell) : nullptr;
        m->here               = b && b->place && b->chain ? m->Take(cell, std::move(b), m->held) : -1;
        for (int s = 0; s < kSlots; ++s)
            if (s != m->here && s != m->held && m->slots[static_cast<std::size_t>(s)].build) m->Drop(s);
    }

    void ParkourCells::Clear()
    {
        for (int s = 0; s < kSlots; ++s)
            if (m->slots[static_cast<std::size_t>(s)].build) m->Drop(s);
        m->here = m->held = -1;
    }

    lc::ParkourWorld ParkourCells::World()
    {
        lc::ParkourWorld w;
        w.nodes = [this](const ph::Vec3& at, int on, std::vector<lc::ParkourNode>& out) {
            out.clear();
            const int  onSlot = Impl::SlotOf(on);
            const auto take   = [&](int s, const std::vector<lc::ParkourNode>& from, int keep) {
                for (lc::ParkourNode n : from)
                    if (keep < -1 || n.joined || n.id == keep) n.id = (s << kSlotBits) | n.id, out.push_back(n);
            };
            const int here = m->here >= 0 && m->slots[static_cast<std::size_t>(m->here)].nodes ? m->here : -1;
            const int held = m->held >= 0 && m->held != here && m->slots[static_cast<std::size_t>(m->held)].nodes ? m->held : -1;
            if (held < 0) {
                if (here < 0) return;
                m->slots[static_cast<std::size_t>(here)].nodes->Near(at, onSlot == here ? on & kLocal : -1, m->found);
                return take(here, m->found, -2);
            }
            /// @note She is on a build older than her cell's now (built again under her, or she came from the next cell): the new build's
            ///       stop at her hold's place takes its part, and the old build is left out; with none there, only the old stops along her
            ///       line are offered beside the new build's, never a stop of the old one that may have moved or gone (the review, 2026-12-25).
            const int mine = on & kLocal;
            m->slots[static_cast<std::size_t>(held)].nodes->Near(at, mine, m->old);
            const auto hers = std::find_if(m->old.begin(), m->old.end(), [&](const lc::ParkourNode& n) { return n.id == mine; });
            if (here >= 0) {
                lc::PlaceNodes& now = *m->slots[static_cast<std::size_t>(here)].nodes;
                now.Near(at, -1, m->found);
                if (hers != m->old.end()) {
                    const ph::Vec3& p    = hers->spot.at;
                    const auto      same = std::find_if(m->found.begin(), m->found.end(), [&](const lc::ParkourNode& n) {
                        return std::hypot(n.spot.at.x - p.x, n.spot.at.y - p.y, n.spot.at.z - p.z) < 1.0f;
                    });
                    if (same != m->found.end()) {
                        now.Near(at, same->id, m->found);
                        return take(here, m->found, -2);
                    }
                }
                take(here, m->found, -2);
            }
            take(held, m->old, mine);
        };
        w.blocked = [this](const ph::Vec3& a, const ph::Vec3& b) {
            for (const int s : { m->here, m->held })
                if (s >= 0 && m->slots[static_cast<std::size_t>(s)].nodes) return m->slots[static_cast<std::size_t>(s)].nodes->Blocked(a, b);
            return -1;
        };
        /// @note Her own cell's build only: on a beam she holds nothing, so no older build is kept for her (moves' beams).
        w.beam = [this](const ph::Vec3& at, lc::Rail& out) {
            const int s = m->here;
            return s >= 0 && m->slots[static_cast<std::size_t>(s)].nodes && m->slots[static_cast<std::size_t>(s)].nodes->Beam(at, out);
        };
        return w;
    }

    bool ParkourCells::Here(const ph::Vec3& at) const
    {
        const RE::FormID cell = world::CellAt(at);
        return cell && Ready(cell);
    }

    bool ParkourCells::Around(const ph::Vec3& at) const
    {
        for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx)
                if (!Here({ at.x + static_cast<float>(dx) * kCell, at.y + static_cast<float>(dy) * kCell, at.z })) return false;
        return true;
    }

    bool ParkourCells::Stale(int id) const
    {
        const int s = Impl::SlotOf(id);
        if (s < 0) return false;
        const Impl::Slot& slot = m->slots[static_cast<std::size_t>(s)];
        return slot.build && Built(slot.cell) != slot.build;
    }

}  // namespace CB::feature::controller::cells
