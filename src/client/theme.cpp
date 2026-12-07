#include "client/theme.h"

#include <cctype>
#include <cstdio>

namespace rw {
namespace {

int hexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return 0;
}

ImVec4 rgb(int r, int g, int b, float a = 1.0f) {
    return ImVec4(r / 255.0f, g / 255.0f, b / 255.0f, a);
}

void baseLayout() {
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowPadding = ImVec2(8, 8);
    s.FramePadding = ImVec2(7, 3);
    s.CellPadding = ImVec2(5, 2);
    s.ItemSpacing = ImVec2(7, 4);
    s.ItemInnerSpacing = ImVec2(4, 3);
    s.IndentSpacing = 16;
    s.ScrollbarSize = 12;
    s.GrabMinSize = 10;

    s.WindowBorderSize = 1;
    s.ChildBorderSize = 1;
    s.PopupBorderSize = 1;
    s.FrameBorderSize = 1;
    s.TabBorderSize = 0;

    s.WindowRounding = 3;
    s.ChildRounding = 2;
    s.FrameRounding = 2;
    s.PopupRounding = 2;
    s.ScrollbarRounding = 2;
    s.GrabRounding = 2;
    s.TabRounding = 3;

    s.WindowTitleAlign = ImVec2(0.0f, 0.5f);
    s.WindowMenuButtonPosition = ImGuiDir_None;
    s.ColorButtonPosition = ImGuiDir_Right;
    s.SeparatorTextBorderSize = 1;
}

} // namespace

ImVec4 hexColor(const std::string& hex, float alpha) {
    if (hex.size() >= 7 && hex[0] == '#') {
        int r = (hexNibble(hex[1]) << 4) | hexNibble(hex[2]);
        int g = (hexNibble(hex[3]) << 4) | hexNibble(hex[4]);
        int b = (hexNibble(hex[5]) << 4) | hexNibble(hex[6]);
        return rgb(r, g, b, alpha);
    }
    return ImVec4(0.9f, 0.9f, 0.9f, alpha);
}

ImU32 hexU32(const std::string& hex, float alpha) {
    return ImGui::ColorConvertFloat4ToU32(hexColor(hex, alpha));
}

void applyRoseTheme() {
    baseLayout();
    ImGuiStyle& s = ImGui::GetStyle();
    ImVec4* c = s.Colors;

    const ImVec4 accent = rgb(224, 90, 122);
    const ImVec4 accentHover = rgb(240, 110, 141);
    const ImVec4 accentActive = rgb(191, 67, 96);

    c[ImGuiCol_Text] = rgb(235, 231, 240);
    c[ImGuiCol_TextDisabled] = rgb(139, 132, 150);
    c[ImGuiCol_WindowBg] = rgb(22, 20, 27);
    c[ImGuiCol_ChildBg] = rgb(25, 23, 31);
    c[ImGuiCol_PopupBg] = rgb(31, 28, 38);
    c[ImGuiCol_Border] = rgb(51, 46, 61);
    c[ImGuiCol_BorderShadow] = rgb(17, 15, 20, 0.0f);
    c[ImGuiCol_FrameBg] = rgb(36, 32, 44);
    c[ImGuiCol_FrameBgHovered] = rgb(47, 42, 58);
    c[ImGuiCol_FrameBgActive] = rgb(58, 51, 71);
    c[ImGuiCol_TitleBg] = rgb(20, 18, 24);
    c[ImGuiCol_TitleBgActive] = rgb(36, 31, 45);
    c[ImGuiCol_TitleBgCollapsed] = rgb(20, 18, 24);
    c[ImGuiCol_MenuBarBg] = rgb(31, 28, 38);
    c[ImGuiCol_ScrollbarBg] = rgb(20, 18, 24);
    c[ImGuiCol_ScrollbarGrab] = rgb(56, 51, 68);
    c[ImGuiCol_ScrollbarGrabHovered] = accent;
    c[ImGuiCol_ScrollbarGrabActive] = accentActive;
    c[ImGuiCol_CheckMark] = accent;
    c[ImGuiCol_SliderGrab] = accent;
    c[ImGuiCol_SliderGrabActive] = accentHover;
    c[ImGuiCol_Button] = rgb(36, 32, 44);
    c[ImGuiCol_ButtonHovered] = accent;
    c[ImGuiCol_ButtonActive] = accentActive;
    c[ImGuiCol_Header] = ImVec4(accent.x, accent.y, accent.z, 0.28f);
    c[ImGuiCol_HeaderHovered] = ImVec4(accent.x, accent.y, accent.z, 0.42f);
    c[ImGuiCol_HeaderActive] = ImVec4(accent.x, accent.y, accent.z, 0.56f);
    c[ImGuiCol_Separator] = rgb(38, 34, 46);
    c[ImGuiCol_SeparatorHovered] = accentHover;
    c[ImGuiCol_SeparatorActive] = accent;
    c[ImGuiCol_ResizeGrip] = ImVec4(accent.x, accent.y, accent.z, 0.25f);
    c[ImGuiCol_ResizeGripHovered] = ImVec4(accent.x, accent.y, accent.z, 0.55f);
    c[ImGuiCol_ResizeGripActive] = ImVec4(accent.x, accent.y, accent.z, 0.85f);
    c[ImGuiCol_Tab] = rgb(25, 23, 31);
    c[ImGuiCol_TabHovered] = ImVec4(accent.x, accent.y, accent.z, 0.55f);
    c[ImGuiCol_TabSelected] = rgb(36, 31, 45);
    c[ImGuiCol_TabSelectedOverline] = accent;
    c[ImGuiCol_TabDimmed] = rgb(20, 18, 24);
    c[ImGuiCol_TabDimmedSelected] = rgb(36, 31, 45);
    c[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(accent.x, accent.y, accent.z, 0.4f);
    c[ImGuiCol_DockingPreview] = ImVec4(accent.x, accent.y, accent.z, 0.45f);
    c[ImGuiCol_DockingEmptyBg] = rgb(17, 15, 20);
    c[ImGuiCol_PlotLines] = accent;
    c[ImGuiCol_PlotLinesHovered] = accentHover;
    c[ImGuiCol_PlotHistogram] = accent;
    c[ImGuiCol_PlotHistogramHovered] = accentHover;
    c[ImGuiCol_TableHeaderBg] = rgb(35, 31, 43);
    c[ImGuiCol_TableBorderStrong] = rgb(51, 46, 61);
    c[ImGuiCol_TableBorderLight] = rgb(38, 34, 46);
    c[ImGuiCol_TableRowBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.022f);
    c[ImGuiCol_TextSelectedBg] = ImVec4(accent.x, accent.y, accent.z, 0.35f);
    c[ImGuiCol_DragDropTarget] = accentHover;
    c[ImGuiCol_NavCursor] = accent;
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0.05f, 0.04f, 0.07f, 0.62f);
}

void applyClassicTheme() {
    baseLayout();
    ImGuiStyle& s = ImGui::GetStyle();
    ImVec4* c = s.Colors;

    const ImVec4 accent = rgb(66, 150, 250);
    const ImVec4 accentHover = rgb(92, 166, 255);
    const ImVec4 accentActive = rgb(46, 122, 214);

    c[ImGuiCol_Text] = rgb(240, 240, 240);
    c[ImGuiCol_TextDisabled] = rgb(128, 128, 128);
    c[ImGuiCol_WindowBg] = rgb(15, 15, 15);
    c[ImGuiCol_ChildBg] = rgb(20, 20, 20);
    c[ImGuiCol_PopupBg] = rgb(28, 28, 28);
    c[ImGuiCol_Border] = rgb(59, 59, 59);
    c[ImGuiCol_BorderShadow] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_FrameBg] = rgb(36, 45, 56);
    c[ImGuiCol_FrameBgHovered] = rgb(47, 61, 79);
    c[ImGuiCol_FrameBgActive] = rgb(59, 79, 102);
    c[ImGuiCol_TitleBg] = rgb(10, 10, 10);
    c[ImGuiCol_TitleBgActive] = rgb(27, 43, 66);
    c[ImGuiCol_TitleBgCollapsed] = rgb(10, 10, 10);
    c[ImGuiCol_MenuBarBg] = rgb(28, 28, 28);
    c[ImGuiCol_ScrollbarBg] = rgb(10, 10, 10);
    c[ImGuiCol_ScrollbarGrab] = rgb(56, 56, 56);
    c[ImGuiCol_ScrollbarGrabHovered] = accent;
    c[ImGuiCol_ScrollbarGrabActive] = accentActive;
    c[ImGuiCol_CheckMark] = accent;
    c[ImGuiCol_SliderGrab] = accent;
    c[ImGuiCol_SliderGrabActive] = accentHover;
    c[ImGuiCol_Button] = rgb(36, 45, 56);
    c[ImGuiCol_ButtonHovered] = accent;
    c[ImGuiCol_ButtonActive] = accentActive;
    c[ImGuiCol_Header] = ImVec4(accent.x, accent.y, accent.z, 0.31f);
    c[ImGuiCol_HeaderHovered] = ImVec4(accent.x, accent.y, accent.z, 0.48f);
    c[ImGuiCol_HeaderActive] = ImVec4(accent.x, accent.y, accent.z, 0.65f);
    c[ImGuiCol_Separator] = rgb(38, 38, 38);
    c[ImGuiCol_SeparatorHovered] = accentHover;
    c[ImGuiCol_SeparatorActive] = accent;
    c[ImGuiCol_ResizeGrip] = ImVec4(accent.x, accent.y, accent.z, 0.25f);
    c[ImGuiCol_ResizeGripHovered] = ImVec4(accent.x, accent.y, accent.z, 0.55f);
    c[ImGuiCol_ResizeGripActive] = ImVec4(accent.x, accent.y, accent.z, 0.85f);
    c[ImGuiCol_Tab] = rgb(20, 20, 20);
    c[ImGuiCol_TabHovered] = ImVec4(accent.x, accent.y, accent.z, 0.55f);
    c[ImGuiCol_TabSelected] = rgb(27, 43, 66);
    c[ImGuiCol_TabSelectedOverline] = accent;
    c[ImGuiCol_TabDimmed] = rgb(10, 10, 10);
    c[ImGuiCol_TabDimmedSelected] = rgb(27, 43, 66);
    c[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(accent.x, accent.y, accent.z, 0.4f);
    c[ImGuiCol_DockingPreview] = ImVec4(accent.x, accent.y, accent.z, 0.45f);
    c[ImGuiCol_DockingEmptyBg] = rgb(10, 10, 10);
    c[ImGuiCol_PlotLines] = accent;
    c[ImGuiCol_PlotLinesHovered] = accentHover;
    c[ImGuiCol_PlotHistogram] = accent;
    c[ImGuiCol_PlotHistogramHovered] = accentHover;
    c[ImGuiCol_TableHeaderBg] = rgb(33, 36, 41);
    c[ImGuiCol_TableBorderStrong] = rgb(59, 59, 59);
    c[ImGuiCol_TableBorderLight] = rgb(38, 38, 38);
    c[ImGuiCol_TableRowBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.025f);
    c[ImGuiCol_TextSelectedBg] = ImVec4(accent.x, accent.y, accent.z, 0.35f);
    c[ImGuiCol_DragDropTarget] = accentHover;
    c[ImGuiCol_NavCursor] = accent;
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.6f);
}

} // namespace rw
