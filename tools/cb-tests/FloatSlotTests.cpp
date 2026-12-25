/// @file
/// @brief cb-tests over platform/anim FloatSlotValue: which float slot values count as written.

#include "TestSupport.h"

#include <platform/anim/FloatSlotValue.h>

#include <bit>
#include <limits>

namespace CB::config::tests {

void RunFloatSlotTests()
{
    namespace pa = CB::platform::anim;
    const float unwritten = std::bit_cast<float>(pa::kUnwrittenBits);
    Check(!pa::Written(unwritten), "Havok's unwritten value is unwritten");
    Check(!pa::Written(-unwritten) && !pa::Written(unwritten * 0.5f), "a product of the unwritten value is unwritten");
    Check(!pa::Written(std::numeric_limits<float>::infinity()) && !pa::Written(std::numeric_limits<float>::quiet_NaN()),
          "a value that is not finite is unwritten");
    Check(pa::Written(0.0f) == 0.0f && pa::Written(-0.3f) == -0.3f, "zero and negative values are written");

    const float data[3] = { 0.25f, unwritten, -1.0f };
    Check(pa::SlotValue(data, 3, 1.0f, 0) == 0.25f && pa::SlotValue(data, 3, 0.5f, 2) == -1.0f, "a slot gives its value");
    Check(!pa::SlotValue(data, 3, 1.0f, 1), "an unwritten slot gives nothing");
    Check(!pa::SlotValue(data, 3, 1.0f, 3) && !pa::SlotValue(data, 3, 1.0f, -1), "a slot the track does not hold gives nothing");
    Check(!pa::SlotValue(data, 3, 0.0f, 0) && !pa::SlotValue(nullptr, 3, 1.0f, 0), "a track nothing generated gives nothing");

    Check(pa::NameInScope("Face:jawOpen", "Face") == "jawOpen", "a scope's slot gives its name");
    Check(pa::NameInScope("Face:jawOpen", "face").empty() && pa::NameInScope("Faces:jawOpen", "Face").empty(),
          "a scope is compared exactly");
    Check(pa::NameInScope("Face", "Face").empty() && pa::NameInScope("Face:", "Face").empty(), "a slot without a name gives nothing");
}

}  // namespace CB::config::tests
