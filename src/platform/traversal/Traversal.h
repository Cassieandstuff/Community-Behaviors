#pragma once

#include <PCH.h>

#include <hky/locomotion/CellField.h>
#include <hky/locomotion/MeshModel.h>

#include <platform/world/World.h>

#include <functional>
#include <memory>
#include <optional>
#include <string_view>

/// @file
/// @brief What nav-ai's cell builder stands on (TR-A0b's reader, A2, G2): each body's model, from the bake cache traversal-bake writes or
///        else from the body's own collision, and each attached cell's field of land and water. Over the world hook (platform/world).
/// @note  Asked on the builder's own thread, never the game's, and never taking the physics world's lock: everything read from Havok is
///        copied before, on the hook's delivery thread or at CellAttached. The answers are immutable and shared: a build keeps its pointers.
/// @note  Three answers each: the value; `later` (it is coming: ask again); neither (none, a fact).

namespace CB::platform::traversal {

    struct ModelAnswer {
        std::shared_ptr<const hky::locomotion::MeshModel> mesh;
        bool                                              later = false;
    };
    struct FieldAnswer {
        std::shared_ptr<const hky::locomotion::CellField> field;
        bool                                              later = false;
    };

    /// @brief A body's model by its base form's model path and part, byte-exact as world::Body gives them.
    /// @param part "": the model's fixed parts as one, in the reference's root frame (a whole-model bake, or failing one the fixed bodies'
    ///        collision of the first reference of it seen, put together relative to Body::root), placed by Body::root. Set: that keyframed
    ///        or dynamic part alone, in its node's frame, placed by Body::place.
    /// @param weight how much waits on it (the copies' footprints, nearer weighing more): the queue reads the highest first
    ModelAnswer ModelFor(std::string_view model, std::string_view part, float weight);

    /// @brief The cell's field: its grid square and 256 round it, the land (the neighbours' where they are attached) and water, no placed
    ///        mesh. Later until its land is read; none for an interior.
    FieldAnswer FieldFor(RE::FormID cell);

    /// @brief The body's shape box, oriented by the body, in the world at the body's place when added: from what was copied at its
    ///        BodyAdded; nullopt for one not seen, or with no shape.
    std::optional<hky::locomotion::OrientedBox> BodyBox(world::BodyId id);

    /// @brief Said, from a worker, whenever something answered `later` is in (a model read or made, a field's land read).
    void OnSourcesChanged(std::function<void()> fn);

    /// @brief Lets go of the models nobody holds past settings.ini [Traversal] iModelCacheMB, the least recently asked first
    ///        (ModelProvider::Trim). Call it after letting go of many at once (a build done): a model's arrival trims too, but no
    ///        other let-go does. Thread-safe.
    void TrimModels();
    /// @brief The bytes the models nobody else holds take, kept for a later ask (ModelProvider::KeptBytes). Thread-safe.
    std::size_t ModelsKeptBytes();

    namespace detail {
        /// @brief Calls OnSourcesChanged's function: the models' and the fields' halves both say so.
        void SourcesChangedNow();
    }  // namespace detail

}  // namespace CB::platform::traversal
