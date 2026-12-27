// juiced2-nx: Custom TryCustomOverride specializations for hot bulk-localized guest functions.
// As of Build 0.10.0, all handwritten natives are wired directly via REX_HOOK_RAW (in juiced2_natives.cpp /
// juiced2_sync_hooks.cpp) or as inline hand-written natives in app/src/cpu/hot/hand.txt (banjo_hand_natives.h)
// so no bulk-localized caller can ever bypass them via an inlined f_sub_<ID> copy.
#pragma once

#include <rex/ppc/context.h>

#include "cpu/banjo_hot_guest.h"
