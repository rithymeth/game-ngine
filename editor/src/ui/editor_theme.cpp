#include "ui/editor_theme.h"

#include <imgui.h>

#include <system_error>
#include <vector>

namespace aether::editor {

namespace {

ImVec4 Rgb(int r, int g, int b, float a = 1.0f) {
    return ImVec4(static_cast<float>(r) / 255.0f, static_cast<float>(g) / 255.0f, static_cast<float>(b) / 255.0f, a);
}

std::filesystem::path FindFont() {
    std::vector<std::filesystem::path> candidates;
    std::filesystem::path dir = std::filesystem::current_path();
    for (int up = 0; up < 5; ++up) {
        candidates.push_back(dir / "assets" / "fonts" / "Roboto-Medium.ttf");
        if (!dir.has_parent_path() || dir.parent_path() == dir) break;
        dir = dir.parent_path();
    }
    for (const auto& c : candidates) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(c, ec)) return c;
    }
    return {};
}

} // namespace

bool ApplyEditorTheme(float font_size, const std::filesystem::path& font_file) {
    ImGuiStyle& s = ImGui::GetStyle();
    // Tight enough that a toolbar row stays one line, with rounding small enough that docked panels
    // read as one surface instead of a stack of cards.
    s.WindowPadding = ImVec2(10, 8);
    s.FramePadding = ImVec2(8, 4);
    s.ItemSpacing = ImVec2(8, 6);
    s.ItemInnerSpacing = ImVec2(6, 4);
    s.IndentSpacing = 16.0f;
    s.ScrollbarSize = 12.0f;
    s.GrabMinSize = 10.0f;
    s.WindowBorderSize = 1.0f;
    s.FrameBorderSize = 0.0f;
    s.PopupBorderSize = 1.0f;
    s.WindowRounding = 3.0f;
    s.ChildRounding = 3.0f;
    s.FrameRounding = 3.0f;
    s.PopupRounding = 4.0f;
    s.ScrollbarRounding = 6.0f;
    s.GrabRounding = 3.0f;
    s.TabRounding = 3.0f;
    s.WindowTitleAlign = ImVec2(0.0f, 0.5f);

    // One blue, used for the thing that is on. Buttons stay slate so a hover does not turn the chrome into a blue block.
    const ImVec4 accent = Rgb(91, 156, 246);
    const ImVec4 accent_hover = Rgb(126, 180, 252);
    const ImVec4 accent_wash = Rgb(46, 72, 112);
    ImVec4* c = s.Colors;
    c[ImGuiCol_Text] = Rgb(236, 239, 244);
    c[ImGuiCol_TextDisabled] = Rgb(148, 156, 170);
    c[ImGuiCol_WindowBg] = Rgb(20, 22, 28);
    c[ImGuiCol_ChildBg] = Rgb(26, 28, 35);
    c[ImGuiCol_PopupBg] = Rgb(30, 33, 41, 0.98f);
    c[ImGuiCol_Border] = Rgb(48, 53, 64);
    c[ImGuiCol_BorderShadow] = Rgb(0, 0, 0, 0.0f);
    c[ImGuiCol_FrameBg] = Rgb(34, 37, 46);
    c[ImGuiCol_FrameBgHovered] = Rgb(44, 48, 58);
    c[ImGuiCol_FrameBgActive] = Rgb(50, 58, 74);
    c[ImGuiCol_TitleBg] = Rgb(16, 18, 23);
    c[ImGuiCol_TitleBgActive] = Rgb(24, 28, 36);
    c[ImGuiCol_TitleBgCollapsed] = Rgb(16, 18, 23);
    c[ImGuiCol_MenuBarBg] = Rgb(14, 16, 21);
    c[ImGuiCol_ScrollbarBg] = Rgb(20, 22, 28, 0.0f);
    c[ImGuiCol_ScrollbarGrab] = Rgb(64, 70, 84);
    c[ImGuiCol_ScrollbarGrabHovered] = Rgb(84, 92, 108);
    c[ImGuiCol_ScrollbarGrabActive] = Rgb(110, 120, 140);
    c[ImGuiCol_CheckMark] = accent_hover;
    c[ImGuiCol_SliderGrab] = accent;
    c[ImGuiCol_SliderGrabActive] = accent_hover;
    c[ImGuiCol_Button] = Rgb(40, 44, 54);
    c[ImGuiCol_ButtonHovered] = Rgb(52, 58, 70);
    c[ImGuiCol_ButtonActive] = accent_wash;
    c[ImGuiCol_Header] = Rgb(42, 62, 94);
    c[ImGuiCol_HeaderHovered] = Rgb(50, 74, 112);
    c[ImGuiCol_HeaderActive] = accent_wash;
    c[ImGuiCol_Separator] = Rgb(44, 48, 58);
    c[ImGuiCol_SeparatorHovered] = accent;
    c[ImGuiCol_SeparatorActive] = accent_hover;
    c[ImGuiCol_ResizeGrip] = Rgb(66, 150, 250, 0.20f);
    c[ImGuiCol_ResizeGripHovered] = Rgb(66, 150, 250, 0.60f);
    c[ImGuiCol_ResizeGripActive] = Rgb(66, 150, 250, 0.90f);
    c[ImGuiCol_Tab] = Rgb(28, 31, 38);
    c[ImGuiCol_TabHovered] = Rgb(44, 56, 78);
    c[ImGuiCol_TabSelected] = Rgb(36, 52, 78);
    c[ImGuiCol_TabDimmed] = Rgb(24, 26, 32);
    c[ImGuiCol_TabDimmedSelected] = Rgb(32, 42, 60);
    c[ImGuiCol_TextSelectedBg] = Rgb(91, 156, 246, 0.32f);
    c[ImGuiCol_DragDropTarget] = Rgb(255, 200, 60);
    c[ImGuiCol_NavCursor] = accent_hover;
    c[ImGuiCol_TableHeaderBg] = Rgb(36, 39, 46);
    c[ImGuiCol_TableBorderStrong] = Rgb(52, 56, 66);
    c[ImGuiCol_TableBorderLight] = Rgb(42, 45, 53);
    c[ImGuiCol_TableRowBgAlt] = Rgb(255, 255, 255, 0.03f);

    const std::filesystem::path font = font_file.empty() ? FindFont() : font_file;
    std::error_code font_error;
    if (font.empty() || !std::filesystem::is_regular_file(font, font_error)) return false;
    ImGuiIO& io = ImGui::GetIO();
    ImFont* loaded = io.Fonts->AddFontFromFileTTF(font.string().c_str(), font_size);
    if (!loaded) return false;
    io.FontDefault = loaded;
    return true;
}

} // namespace aether::editor
