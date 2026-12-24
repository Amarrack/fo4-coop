-- Builds the F4SE plugin (Windows, MSVC or clang-cl). The game-agnostic core and
-- tests also build with CMake on any OS; see README.md.
includes("lib/commonlibf4")

set_project("WastelandParty")
set_version("0.1.0")
set_license("GPL-3.0")
set_languages("c++23")
set_warnings("allextra")

add_rules("mode.debug", "mode.releasedbg")
add_rules("plugin.vsxmake.autoupdate")

add_requires("enet")
add_requires("imgui v1.91.9", { configs = { dx11 = true, win32 = true } })

target("wp_core")
    set_kind("static")
    add_files("core/src/*.cpp")
    add_includedirs("core/include", { public = true })
    add_packages("enet")
    add_syslinks("ws2_32", "winmm")
    -- The Message variant has grown past what one object file holds without it (C1128).
    add_cxflags("/bigobj", { public = true, tools = { "cl", "clang_cl" } })

target("WastelandParty")
    add_rules("commonlibf4.plugin", {
        name = "WastelandParty",
        author = "WastelandParty contributors",
        description = "2-4 player co-op for Fallout 4"
    })
    add_deps("wp_core")
    add_packages("enet", "imgui")
    add_syslinks("d3d11", "dxgi", "user32", "version", "dbghelp")
    add_files("plugin/src/**.cpp")
    add_headerfiles("plugin/src/**.h")
    add_includedirs("plugin/src")
    -- The build's commit, written into every log header.
    add_defines("WP_GIT_SHA=\"" .. string.sub(os.getenv("GITHUB_SHA") or "local", 1, 7) .. "\"")
    set_pcxxheader("plugin/src/pch.h")
