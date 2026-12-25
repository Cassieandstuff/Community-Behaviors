#include "PCH.h"

#include "platform/nav/Sources.h"

#include "platform/traversal/Traversal.h"

/// @file
/// @brief The builder's sources, answered by traversal's (CB platform/traversal: the bake cache and collision, the land and water). Needs
///        traversal's CB d0c5c092: it builds in the wave.

namespace CB::platform::nav {

    hky::locomotion::NavSourced<hky::locomotion::MeshModel> ModelFor(std::string_view model, std::string_view part, float weight)
    {
        const traversal::ModelAnswer a = traversal::ModelFor(model, part, weight);
        return a.later ? hky::locomotion::NavSourced<hky::locomotion::MeshModel>::Later() : hky::locomotion::NavSourced<hky::locomotion::MeshModel>{ a.mesh };
    }

    hky::locomotion::NavSourced<hky::locomotion::CellField> FieldFor(RE::FormID cell)
    {
        const traversal::FieldAnswer a = traversal::FieldFor(cell);
        return a.later ? hky::locomotion::NavSourced<hky::locomotion::CellField>::Later() : hky::locomotion::NavSourced<hky::locomotion::CellField>{ a.field };
    }

}  // namespace CB::platform::nav
