#pragma once

#include "aether/pak/pak.h"

#include <cstdio>
#include <string_view>

namespace aether::tools {

inline bool ParsePakCompression(const char* tool, std::string_view value, pak::CompressionPolicy& policy) {
    using pak::CompressionPolicy;
    if (value == "auto") policy = CompressionPolicy::Auto;
    else if (value == "lz4") policy = CompressionPolicy::LZ4;
    else if (value == "zstd") policy = CompressionPolicy::Zstd;
    else if (value == "none") policy = CompressionPolicy::None;
    else {
        std::fprintf(stderr, "%s: invalid --compression value; expected auto, lz4, zstd, or none\n", tool);
        return false;
    }
    return true;
}

} // namespace aether::tools
