/// @file
/// @brief cb-tests over the face tracks' values (features/Face Tracks/FaceValues.h).

#include "TestSupport.h"

#include <features/Face Tracks/FaceValues.h>

namespace CB::config::tests {

void RunFaceValueTests()
{
    namespace f = CB::feature::face;
    Check(f::Percent(0.0f) == 0 && f::Percent(1.0f) == 100, "a track's 0 to 1 is MFEE's 0 to 100");
    Check(f::Percent(0.426f) == 43 && f::Percent(0.004f) == 0, "a value is rounded to the nearest percent");
    Check(f::Percent(-0.2f) == 0 && f::Percent(1.7f) == 100, "a value outside 0 to 1 is held at its end");
    Check(f::Shared(0.8f, 1.0f) == 0.8f && f::Shared(0.8f, 0.0f) == 0.0f, "the game's face is whole at 1 and gone at 0");
    Check(f::Shared(0.8f, 0.5f) == 0.4f && f::Shared(0.8f, 3.0f) == 0.8f, "a share is a factor, never above 1");
}

}  // namespace CB::config::tests
