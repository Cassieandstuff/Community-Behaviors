#include "PCH.h"

#include "CharFooted.h"

#include "CharDragon.h"
#include "CharMoves.h"
#include "CharRail.h"
#include "CharThrough.h"

namespace CB::feature::controller {

    bool OffFeet()
    {
        if (dragon::On() || moves::On()) return true;
        /// @note The old parkour, while it can still be chosen: this line and its two includes go with it.
        return !moves::New() && (rail::Keeps() || through::Busy());
    }

}  // namespace CB::feature::controller
