#include "overlay.h"
#include "crash_log.h"
#include "diag.h"

#include <algorithm>
#include <atomic>

#include "ui.h"
#include "ui_theme.h"

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

// wingdi.h defines ERROR as a macro, which would break REX::ERROR below.
#ifdef ERROR
#    undef ERROR
#endif

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace wp::plugin::overlay {
namespace {

using PresentFn = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);

PresentFn           g_present = nullptr;
WNDPROC             g_wndProc = nullptr;
HWND                g_hwnd = nullptr;
ID3D11Device*       g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
bool                g_ready = false;
bool                g_failed = false;
int                 g_menuKey = VK_F6;
bool                g_keyWasDown = false;
bool                g_mouseWasDown[3] = {};
std::atomic<bool>   g_open = false;
std::atomic<bool>   g_toggleRequest = false;
bool                g_parked = false;       // the game's cursor is held in a corner (see parkGameCursor)
std::int32_t        g_parkedFromX = 0, g_parkedFromY = 0;

bool isInputMessage(UINT msg) {
    return (msg >= WM_KEYFIRST && msg <= WM_KEYLAST) || (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST);
}

LRESULT CALLBACK hookWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    // Alt+F4, the window's close button, "End task": the game is on its way out.
    if (msg == WM_CLOSE) crash_log::noteClosing("the game window was closed");
    if (g_ready && g_open) {
        ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam);
        if (isInputMessage(msg)) return 0;  // typing in the window must not reach the game
    }
    return CallWindowProcW(g_wndProc, hwnd, msg, wParam, lParam);
}

bool init(IDXGISwapChain* sc) {
    if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&g_device)))) return false;
    g_device->GetImmediateContext(&g_context);
    DXGI_SWAP_CHAIN_DESC desc{};
    sc->GetDesc(&desc);
    g_hwnd = desc.OutputWindow;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // nothing written next to the game
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ui::theme::init(static_cast<float>(desc.BufferDesc.Height) / 1080.0f);

    if (!ImGui_ImplWin32_Init(g_hwnd) || !ImGui_ImplDX11_Init(g_device, g_context)) return false;
    g_wndProc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&hookWndProc)));
    LOG_I(Ui, "ready ({}x{})", desc.BufferDesc.Width, desc.BufferDesc.Height);
    return true;
}

void pollInput() {
    // The game reads the keyboard through DirectInput, so watch the key directly.
    const bool focused = GetForegroundWindow() == g_hwnd;
    const bool down = focused && (GetAsyncKeyState(g_menuKey) & 0x8000) != 0;
    bool toggle = g_toggleRequest.exchange(false);
    if (down && !g_keyWasDown) toggle = true;
    g_keyWasDown = down;
    if (toggle) {
        const bool open = !g_open;
        g_open = open;
        ImGui::GetIO().MouseDrawCursor = open;
        ui::onMenuToggled(open);
    }

    // DirectInput can keep mouse buttons from arriving as window messages; poll them too.
    // Also for JOIN GAME on the main menu, which is clicked while the window is shut.
    if ((g_open || ui::wantsMenuCursor()) && focused) {
        static constexpr int keys[3] = {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON};
        auto& io = ImGui::GetIO();
        for (int i = 0; i < 3; ++i) {
            const bool b = (GetAsyncKeyState(keys[i]) & 0x8000) != 0;
            if (b != g_mouseWasDown[i]) io.AddMouseButtonEvent(i, b);
            g_mouseWasDown[i] = b;
        }
    }
}

bool mainMenuShowing() {
    auto* gameUi = RE::UI::GetSingleton();
    static const RE::BSFixedString kMainMenu{"MainMenu"};
    return gameUi && gameUi->GetMenuOpen(kMainMenu);
}

// The main menu draws its own cursor, moved by the mouse on its own and not where Windows'
// pointer is. Two things follow, both only on the main menu:
//  - With our window shut, JOIN GAME is hovered and clicked with the game's cursor: its
//    place is given to ImGui after the Win32 backend gave Windows' (the last one counts).
//  - With our window open, ImGui draws a pointer of its own and the game's cursor would
//    wander unseen over NEW, LOAD and QUIT and press them with every click in our window.
//    It is held in the top right corner meanwhile, where the main menu has nothing, and put
//    back where it was when the window shuts.
void shareGameCursor() {
    auto* cursor = RE::MenuCursor::GetSingleton();
    auto& io = ImGui::GetIO();
    if (!cursor || !mainMenuShowing()) {
        g_parked = false;
        return;
    }
    if (g_open) {
        if (!g_parked) {
            g_parked = true;
            g_parkedFromX = cursor->cursorPosX;
            g_parkedFromY = cursor->cursorPosY;
        }
        cursor->cursorPosX = static_cast<std::int32_t>(io.DisplaySize.x) - 4;
        cursor->cursorPosY = 4;
        return;
    }
    if (g_parked) {
        g_parked = false;
        cursor->cursorPosX = g_parkedFromX;
        cursor->cursorPosY = g_parkedFromY;
    }
    if (ui::wantsMenuCursor())
        io.AddMousePosEvent(static_cast<float>(cursor->cursorPosX), static_cast<float>(cursor->cursorPosY));
}

HRESULT WINAPI hookPresent(IDXGISwapChain* sc, UINT syncInterval, UINT flags) {
    if (!g_ready && !g_failed) {
        g_ready = init(sc);
        g_failed = !g_ready;
        if (g_failed) LOG_E(Ui, "could not start ImGui; the Co-op window is unavailable");
    }
    if (g_ready) {
        pollInput();
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        shareGameCursor();
        ImGui::NewFrame();
        const float scale = std::max(1.0f, ImGui::GetIO().DisplaySize.y / 1080.0f);
        ui::draw(g_open, scale);
        ImGui::Render();

        ID3D11Texture2D* back = nullptr;
        if (SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back)))) {
            ID3D11RenderTargetView* rtv = nullptr;
            if (SUCCEEDED(g_device->CreateRenderTargetView(back, nullptr, &rtv))) {
                g_context->OMSetRenderTargets(1, &rtv, nullptr);
                ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
                rtv->Release();
            }
            back->Release();
        }
    }
    return g_present(sc, syncInterval, flags);
}

}  // namespace

void install(int menuKey) {
    static bool installed = false;
    if (installed) return;
    g_menuKey = menuKey > 0 ? menuKey : VK_F6;
    auto* rd = RE::BSGraphics::GetRendererData();
    auto* sc = rd ? reinterpret_cast<IDXGISwapChain*>(rd->renderWindow[0].swapChain) : nullptr;
    if (!sc) {
        LOG_E(Ui, "no swap chain yet; the Co-op window is unavailable");
        return;
    }
    // Present is slot 8 of IDXGISwapChain's vtable (IUnknown 0-2, IDXGIObject 3-6, GetDevice 7).
    auto** vtbl = *reinterpret_cast<void***>(sc);
    DWORD old = 0;
    if (!VirtualProtect(&vtbl[8], sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
        LOG_E(Ui, "could not hook Present");
        return;
    }
    g_present = reinterpret_cast<PresentFn>(vtbl[8]);
    vtbl[8] = reinterpret_cast<void*>(&hookPresent);
    VirtualProtect(&vtbl[8], sizeof(void*), old, &old);
    installed = true;
    LOG_I(Ui, "hooked Present; press the menu key ({:X}) in game", g_menuKey);
}

bool isOpen() { return g_open; }

bool keyHeld(int virtualKey) {
    // Before the overlay knows the game's window: any window of this process in front counts.
    const HWND front = GetForegroundWindow();
    if (g_hwnd) {
        if (front != g_hwnd) return false;
    } else {
        DWORD pid = 0;
        if (!front || !GetWindowThreadProcessId(front, &pid) || pid != GetCurrentProcessId()) return false;
    }
    return virtualKey > 0 && (GetAsyncKeyState(virtualKey) & 0x8000) != 0;
}

void setOpen(bool open) {
    if (open != g_open.load()) g_toggleRequest = true;
}

}  // namespace wp::plugin::overlay
