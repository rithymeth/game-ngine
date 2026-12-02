#pragma once

#include "aether/core/base.h"

namespace aether::assets {

// Exclusive v1 limit for collision flag IDs stored in a dense byte table.
// This is not a limit on art IDs, tilemap cells, or autotile variants.
inline constexpr i32 kTilesetSolidIdLimit = 1 << 20;

} // namespace aether::assets
