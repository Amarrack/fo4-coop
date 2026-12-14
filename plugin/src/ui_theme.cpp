#include "ui_theme.h"
#include "diag.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <windows.h>
#undef ERROR

#include <imgui_internal.h>

namespace wp::plugin::ui::theme {
namespace {

float g_r = 18.f / 255.f, g_g = 1.f, g_b = 21.f / 255.f;  // the game's default HUD green
float g_loadScale = 1.f;
ImFont* g_title = nullptr;
std::chrono::steady_clock::time_point g_nextCheck{};

int iniInt(const char* name, int fallback) {
    if (auto* s = RE::GetINISetting(name)) return s->GetInt();
    return fallback;
}

void readHudColor() {
    const int r = iniInt("iHUDColorR:Interface", 18);
    const int g = iniInt("iHUDColorG:Interface", 255);
    const int b = iniInt("iHUDColorB:Interface", 21);
    g_r = std::clamp(r, 0, 255) / 255.f;
    g_g = std::clamp(g, 0, 255) / 255.f;
    g_b = std::clamp(b, 0, 255) / 255.f;
}

ImVec4 shade(float k, float a) { return ImVec4(g_r * k, g_g * k, g_b * k, a); }

void applyColors() {
    auto& c = ImGui::GetStyle().Colors;
    const ImVec4 clear(0, 0, 0, 0);
    c[ImGuiCol_Text] = shade(1.0f, 1.f);
    c[ImGuiCol_TextDisabled] = shade(0.55f, 1.f);
    c[ImGuiCol_WindowBg] = ImVec4(g_r * 0.04f, g_g * 0.05f + 0.01f, g_b * 0.04f, 0.90f);
    c[ImGuiCol_ChildBg] = clear;
    c[ImGuiCol_PopupBg] = ImVec4(0.01f, 0.03f, 0.01f, 0.96f);
    c[ImGuiCol_Border] = shade(0.8f, 0.55f);
    c[ImGuiCol_BorderShadow] = clear;
    c[ImGuiCol_FrameBg] = shade(0.18f, 0.55f);
    c[ImGuiCol_FrameBgHovered] = shade(0.30f, 0.65f);
    c[ImGuiCol_FrameBgActive] = shade(0.40f, 0.75f);
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = c[ImGuiCol_TitleBgCollapsed] = clear;
    c[ImGuiCol_ScrollbarBg] = clear;
    c[ImGuiCol_ScrollbarGrab] = shade(0.5f, 0.6f);
    c[ImGuiCol_ScrollbarGrabHovered] = shade(0.8f, 0.8f);
    c[ImGuiCol_ScrollbarGrabActive] = shade(1.f, 1.f);
    c[ImGuiCol_CheckMark] = shade(1.f, 1.f);
    c[ImGuiCol_SliderGrab] = shade(0.8f, 1.f);
    c[ImGuiCol_SliderGrabActive] = shade(1.f, 1.f);
    c[ImGuiCol_Button] = clear;
    c[ImGuiCol_ButtonHovered] = shade(1.f, 1.f);
    c[ImGuiCol_ButtonActive] = shade(0.8f, 1.f);
    c[ImGuiCol_Header] = shade(1.f, 0.85f);
    c[ImGuiCol_HeaderHovered] = shade(1.f, 1.f);
    c[ImGuiCol_HeaderActive] = shade(0.8f, 1.f);
    c[ImGuiCol_Separator] = shade(0.8f, 0.6f);
    c[ImGuiCol_SeparatorHovered] = c[ImGuiCol_SeparatorActive] = shade(1.f, 1.f);
    c[ImGuiCol_ResizeGrip] = shade(0.6f, 0.25f);
    c[ImGuiCol_ResizeGripHovered] = shade(1.f, 0.6f);
    c[ImGuiCol_ResizeGripActive] = shade(1.f, 0.9f);
    c[ImGuiCol_PlotHistogram] = shade(1.f, 1.f);
    c[ImGuiCol_TextSelectedBg] = shade(1.f, 0.35f);
    c[ImGuiCol_NavCursor] = shade(1.f, 1.f);
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.5f);
}

std::string fontPath(const char* file) {
    char dir[MAX_PATH] = {};
    if (!GetWindowsDirectoryA(dir, MAX_PATH)) return {};
    std::string p = std::string(dir) + "\\Fonts\\" + file;
    return GetFileAttributesA(p.c_str()) != INVALID_FILE_ATTRIBUTES ? p : std::string{};
}

}  // namespace

void init(float pixelScale) {
    g_loadScale = std::max(1.f, pixelScale);
    auto& style = ImGui::GetStyle();
    style = ImGuiStyle();
    style.WindowRounding = 0.f;
    style.ChildRounding = 0.f;
    style.FrameRounding = 0.f;
    style.PopupRounding = 0.f;
    style.ScrollbarRounding = 0.f;
    style.GrabRounding = 0.f;
    style.WindowBorderSize = 1.f;
    style.FrameBorderSize = 1.f;
    style.ChildBorderSize = 1.f;
    style.WindowPadding = ImVec2(18.f, 14.f);
    style.FramePadding = ImVec2(8.f, 4.f);
    style.ItemSpacing = ImVec2(10.f, 7.f);
    style.ScrollbarSize = 10.f;
    style.SeparatorTextBorderSize = 1.f;
    style.SeparatorTextAlign = ImVec2(0.f, 0.5f);
    style.SeparatorTextPadding = ImVec2(0.f, 4.f);
    style.ScaleAllSizes(g_loadScale);

    auto& io = ImGui::GetIO();
    const float body = std::round(20.f * g_loadScale), title = std::round(30.f * g_loadScale);
    std::string path = fontPath("bahnschrift.ttf");
    if (path.empty()) path = fontPath("consola.ttf");
    if (!path.empty()) {
        io.Fonts->AddFontFromFileTTF(path.c_str(), body);
        g_title = io.Fonts->AddFontFromFileTTF(path.c_str(), title);
        LOG_I(Ui, "font {}", path);
    } else {
        ImFontConfig cfg;
        cfg.SizePixels = body;
        io.Fonts->AddFontDefault(&cfg);
    }
    readHudColor();
    applyColors();
}

void update() {
    const auto now = std::chrono::steady_clock::now();
    if (now < g_nextCheck) return;
    g_nextCheck = now + std::chrono::seconds(2);
    const float r = g_r, g = g_g, b = g_b;
    readHudColor();
    if (r != g_r || g != g_g || b != g_b) applyColors();
}

ImU32 hud(float alpha) { return ImGui::ColorConvertFloat4ToU32(shade(1.f, alpha)); }
ImU32 hudDim(float alpha) { return ImGui::ColorConvertFloat4ToU32(shade(0.35f, alpha)); }
ImVec4 hudVec(float alpha) { return shade(1.f, alpha); }
ImFont* titleFont() { return g_title ? g_title : ImGui::GetFont(); }
float fontScale(float uiScale) { return uiScale / g_loadScale; }

void scanlines() {
    auto* dl = ImGui::GetWindowDrawList();
    const ImVec2 a = ImGui::GetWindowPos();
    const ImVec2 size = ImGui::GetWindowSize();
    const float step = std::max(3.f, std::round(3.f * g_loadScale));
    const ImU32 dark = IM_COL32(0, 0, 0, 38);
    for (float y = a.y + 1.f; y < a.y + size.y; y += step) dl->AddLine(ImVec2(a.x, y), ImVec2(a.x + size.x, y), dark);
}

void titleBar(const char* title, const char* hint) {
    ImGui::PushFont(titleFont());
    ImGui::TextUnformatted(title);
    ImGui::PopFont();
    if (hint && *hint) {
        const float w = ImGui::CalcTextSize(hint).x;
        ImGui::SameLine();
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.f, ImGui::GetContentRegionAvail().x - w));
        ImGui::TextDisabled("%s", hint);
    }
    auto* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float x1 = p.x + ImGui::GetContentRegionAvail().x;
    dl->AddLine(ImVec2(p.x, p.y), ImVec2(x1, p.y), hud(0.9f), 2.f);
    ImGui::Dummy(ImVec2(0, 6.f));
}

void section(const char* label) {
    ImGui::Spacing();
    ImGui::SeparatorText(label);
}

namespace {
bool barButton(const char* label, float width, bool lit) {
    const ImVec2 text = ImGui::CalcTextSize(label, nullptr, true);
    const ImVec2 pad = ImGui::GetStyle().FramePadding;
    const ImVec2 size(width > 0.f ? width : text.x + pad.x * 4.f, text.y + pad.y * 2.f);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton(label, size);
    const bool hot = ImGui::IsItemHovered() || lit;
    auto* dl = ImGui::GetWindowDrawList();
    const ImVec2 end(at.x + size.x, at.y + size.y);
    if (hot) dl->AddRectFilled(at, end, ImGui::IsItemActive() ? hudDim(1.f) : hud(1.f));
    else dl->AddRect(at, end, hud(0.45f));
    const ImU32 ink = hot ? IM_COL32(4, 12, 4, 255) : hud(1.f);
    // Strip the "##id" part, as ImGui does.
    const char* shown_end = ImGui::FindRenderedTextEnd(label);
    dl->AddText(ImVec2(at.x + (size.x - text.x) * 0.5f, at.y + pad.y), ink, label, shown_end);
    return pressed;
}
}  // namespace

bool button(const char* label, float width) { return barButton(label, width, false); }
bool option(const char* label, bool selected) { return barButton(label, 0.f, selected); }

void bar(float fraction, float width, float height, bool warnLow) {
    const float f = std::clamp(fraction, 0.f, 1.f);
    if (width <= 0.f) width = ImGui::GetContentRegionAvail().x;
    if (height <= 0.f) height = ImGui::GetTextLineHeight() * 0.6f;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(width, height));
    auto* dl = ImGui::GetWindowDrawList();
    const ImU32 fill = warnLow && f <= 0.25f ? IM_COL32(230, 70, 50, 255) : hud(1.f);
    const int segments = 20;
    const float gap = std::max(1.f, std::round(2.f * g_loadScale));
    const float seg = (width - gap * (segments - 1)) / segments;
    for (int i = 0; i < segments; ++i) {
        const float x0 = at.x + i * (seg + gap);
        const bool on = (i + 0.5f) / segments <= f || (i == 0 && f > 0.f);
        dl->AddRectFilled(ImVec2(x0, at.y), ImVec2(x0 + seg, at.y + height), on ? fill : hudDim(0.6f));
    }
}

}  // namespace wp::plugin::ui::theme
