#pragma once

#include "aether/ui/draw.h"

#include <algorithm>
#include <string_view>

namespace aether::player {

// The reference menu is 480 x 380. Compress its layout only when the
// original placement would clip; text gets its own uniform scale.
struct PauseMenuLayout {
    static constexpr f32 kWidth = 480.0f, kHeight = 380.0f;
    ui::Rect panel;
    f32 scale_x = 1.0f, scale_y = 1.0f;

    explicit PauseMenuLayout(f32 width, f32 height) {
        panel = {std::max(24.0f, (width - kWidth) * 0.5f),
                 std::max(24.0f, (height - kHeight) * 0.5f), kWidth, kHeight};
        if (panel.Right() <= width && panel.Bottom() <= height) return;
        // Leave room for a frame even on the smallest accepted capture size.
        const f32 margin = std::min(12.0f, std::min(width, height) / 24.0f);
        panel.w = std::min(kWidth, width - margin * 2.0f);
        panel.h = std::min(kHeight, height - margin * 2.0f);
        panel.x = (width - panel.w) * 0.5f;
        panel.y = (height - panel.h) * 0.5f;
        scale_x = panel.w / kWidth;
        scale_y = panel.h / kHeight;
    }

    bool Compact() const { return scale_x < 1.0f || scale_y < 1.0f; }

    ui::Rect Place(f32 x, f32 y, f32 w, f32 h) const {
        return {panel.x + x * scale_x, panel.y + y * scale_y, w * scale_x, h * scale_y};
    }

    void Text(ui::DrawList& list, const ui::Font& font, std::string_view value,
              f32 x, f32 y, f32 size, ui::Color color, f32 width) const {
        ui::Rect box = Place(x, y, width, size + 6.0f);
        if (Compact()) {
            // Keep labels larger than the compressed row spacing would
            // otherwise imply, while fitting long instructions and key names.
            size *= std::min({1.0f, scale_x, scale_y * 1.5f});
            const f32 measured = ui::LayoutText(font, value, size).size.x;
            if (measured > box.w) size *= box.w / measured;
        }
        list.AddText(font, value, size, box, color);
    }
};

} // namespace aether::player
