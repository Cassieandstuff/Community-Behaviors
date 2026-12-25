#include "PCH.h"

#include "features/Hand IK/HandIkBend.h"

#include <algorithm>
#include <atomic>

namespace CB::feature::handik {

    namespace {
        std::atomic<float> g_bend{ 0.2094395f };
    }

    float ElbowBend() { return g_bend.load(std::memory_order_relaxed); }
    void  SetElbowBend(float radians) { g_bend.store(std::clamp(radians, 0.0f, 0.5235988f), std::memory_order_relaxed); }

}  // namespace CB::feature::handik
