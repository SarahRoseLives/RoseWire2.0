#pragma once
#include <imgui.h>

#include <string>

namespace rw {

ImVec4 hexColor(const std::string& hex, float alpha = 1.0f);
ImU32 hexU32(const std::string& hex, float alpha = 1.0f);
void applyRoseTheme();
void applyClassicTheme();

} // namespace rw
