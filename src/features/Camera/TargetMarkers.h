#pragma once

#include "CameraLock.h"

/// @file
/// @brief TrueHUD markers over the combat targets the camera lock blends between: a white chevron over each, yellow over
///        the primary. TrueHUD's own target (its target info bar) follows the primary.
/// @note  A soft dependency: without TrueHUD.dll (or with settings.ini [Camera] bTargetMarkers=false) nothing is drawn.
///        The markers come from CB_TargetMarkers.swf (swf/CB_TargetMarkers, compiled by BUILDER), which TrueHUD loads.

namespace CB::feature::camera::markers {

    /// @brief This camera frame's targets: markers appear for new ones, fade out for gone ones.
    /// @pre   Main thread, once per camera frame, right after lock::Step.
    /// @note  When the camera stops calling (first person, a menu, the camera off), every marker fades out after a
    ///        quarter second.
    void Show(const lock::Frame& frame);

}  // namespace CB::feature::camera::markers
