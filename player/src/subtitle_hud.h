#pragma once

#include "aether/ui/draw.h"

#include <algorithm>
#include <string_view>

namespace aether::player {

inline void DrawSubtitle(ui::DrawList& list, const ui::Font& font, std::string_view line,
                         std::string_view speaker, f32 width, f32 height) {
    if (line.empty() || width <= 0.0f || height <= 0.0f) return;

    const f32 margin = std::min(24.0f, width / 12.0f);
    const f32 box_width = std::min(720.0f, width - 2.0f * margin);
    const f32 padding = std::min(16.0f, box_width / 8.0f);
    const f32 text_width = box_width - 2.0f * padding;
    constexpr f32 speaker_size = 12.0f, line_size = 17.0f;
    constexpr f32 speaker_top = 6.0f, bottom_padding = 7.0f;
    const f32 speaker_height = speaker.empty() ? 0.0f : ui::LayoutText(font, speaker, speaker_size, text_width).size.y;
    const f32 line_top = speaker.empty() ? 16.0f : std::max(24.0f, speaker_top + speaker_height + 2.0f);
    const f32 line_height = ui::LayoutText(font, line, line_size, text_width).size.y;
    const f32 box_height = std::min(height, std::max(54.0f, line_top + line_height + bottom_padding));

    // Keep the desktop anchor where it fits; lift the entire caption rather than clipping its body.
    const f32 bottom_margin = std::min(8.0f, height - box_height);
    const ui::Rect panel{(width - box_width) * 0.5f, std::min(height * 0.88f, height - box_height - bottom_margin),
                         box_width, box_height};
    list.AddQuad(panel, {0.0f, 0.0f, 0.0f, 0.72f});
    // Extremely long, unbreakable words or lines taller than the viewport must not spill over the HUD.
    list.PushClip(panel);
    if (!speaker.empty()) {
        list.AddText(font, speaker, speaker_size, {panel.x + padding, panel.y + speaker_top, text_width, speaker_height},
                     {0.18f, 0.82f, 0.95f, 1.0f}, ui::TextAlign::Left, text_width);
    }
    list.AddText(font, line, line_size, {panel.x + padding, panel.y + line_top, text_width, line_height},
                 {1.0f, 1.0f, 1.0f, 1.0f}, ui::TextAlign::Left, text_width);
    list.PopClip();
}

} // namespace aether::player
