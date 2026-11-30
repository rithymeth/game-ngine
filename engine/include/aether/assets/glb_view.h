#pragma once

// @stability: experimental

#include "aether/core/base.h"

#include <span>
#include <string>

namespace aether::assets {

// Split a validated GLB 2.0 container into its JSON text and optional BIN
// chunk. The BIN span aliases bytes (including the chunk's alignment padding),
// and is valid only while the caller keeps that storage alive and unchanged.
// A missing BIN yields an empty span. Both outputs are cleared on failure.
[[nodiscard]] bool ViewGlbChunks(std::span<const u8> bytes, std::string& json, std::span<const u8>& bin);

} // namespace aether::assets
