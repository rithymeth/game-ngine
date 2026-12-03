#pragma once

#include "aether/core/base.h"

namespace aether::assets {

// Inclusive v1 limit for each map dimension and the total number of cells per layer.
inline constexpr u32 kMaxTilemapCells = 16u * 1024u * 1024u;

} // namespace aether::assets
