// OpenRFG (VOM, new code): the path tracing backend (rt_backend.h).
//
// rfgrt, the path tracing mod's code (external/rfgrt, a git subtree of its repository), is built as the mod builds its
// x64 plugin: a DLL with the ray tracing core inside, backends\rfgrt\rfgrt.asi next to OpenRFG.exe, with its settings
// (rfgrt.ini) and DLSS's runtime. It reads the game the way it does in OpenRFG64 (names from OpenRFG.pdb) and attaches
// to it through seams in the game's source (backends/seams.h): before its start, the plugin gets this binding
// (rfgrt_set_binding), and its hooks offer every hook to it first, by the function's name in the plugin's names table;
// only a hook whose function has no seam becomes a MinHook detour (its test harness's). It switches with the game
// running (rfgrt_set_active): loaded at boot either way, it starts with path tracing on or off.

#include "backends/rt/rt_backend.h"

#include <windows.h>

#include <string>

#include "backends/seams.h"
#include "../../../external/rfgrt/src/rfgrt/hooks/binding.h"

namespace
{
    // rfgrt's hooks: the hook on the seam of the function `name` (`params`: the overload's, from the plugin's names
    // table; null for the D3D11 device's methods). `now`: a hook placed once the game has made the object, at the first
    // shader the game loads: rfgphys may still be attaching its own hooks then (its install runs on a worker thread),
    // so only this seam is turned on.
    bool seam_attach(const char* name, const char* params, void* detour, void** original, bool now)
    {
        openrfg_seam* seam = openrfg_seam_find(name, params);
        if (seam == nullptr)
        {
            return false;
        }
        openrfg_seam_attach(seam, detour, original);
        if (now)
        {
            openrfg_seam_enable(seam);
        }
        return true;
    }

    int (*g_set_active)(int) = nullptr;
    void (*g_set_dlss_mode)(int) = nullptr; // (a plugin without DLSS's modes has none)
    void (*g_set_frame_generation)(int) = nullptr; // (nor one without frame generation)
    void (*g_add_emitter)(const float*, const float*, float, float, const void*) = nullptr; // (nor one without emitters)
    void (*g_add_emitter_textured)(const float*, const float*, float, float, const void*, int) = nullptr; // (nor an older one)
    // its fly camera (nor an older plugin)
    int (*g_fly_camera_available)() = nullptr;
    int (*g_fly_camera_flying)() = nullptr;
    void (*g_fly_camera_request)(int) = nullptr;
}

bool debug_menu_is_open(); // debug_menu.cpp: the debug menu has the keyboard and the mouse

// The particle renderer's sink for the particles that give light (rl_particle_renderer.cpp): rfgrt's
// rfgrt_screen_quads once the plugin says it takes them (GI.ScreenLight with a GI that traces).
extern void (*Rl_rt_screens_sink)(const rfgrt_screen_quad* quads, unsigned int count);
// vfx_effect.cpp: whether the path tracer's emitter lights light the effects (rfgrt_emitters_on).
extern int (*Rl_rt_emitters_on)();
// rl_scene_renderer_lighting.cpp: the path tracer takes the visible point and spot lights (rfgrt_scene_lights; asked
// each frame through rfgrt_scene_lights_on): their light passes are not drawn then
extern void (*Rl_rt_lights_sink)(const rfgrt_scene_light* lights, unsigned int count);
extern int (*Rl_rt_lights_on)();
extern int (*Rl_sky_haze_skip)(); // rl_scene_renderer.cpp: the game's sky haze stays off where the path tracer's fog did it

bool openrfg_rt_start(bool on, int dlss_mode, bool frame_generation)
{
    wchar_t exe[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir(exe, n);
    dir = dir.substr(0, dir.find_last_of(L"\\/")) + L"\\backends\\rfgrt";
    HMODULE module = LoadLibraryExW((dir + L"\\rfgrt.asi").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (module == nullptr)
    {
        return false;
    }
    const auto set_binding = reinterpret_cast<void (*)(const rfgrt_binding*)>(reinterpret_cast<void*>(GetProcAddress(module, "rfgrt_set_binding")));
    const auto initialize = reinterpret_cast<void (*)()>(reinterpret_cast<void*>(GetProcAddress(module, "InitializeASI")));
    const auto state = reinterpret_cast<int (*)()>(reinterpret_cast<void*>(GetProcAddress(module, "rfgrt_state")));
    g_set_active = reinterpret_cast<int (*)(int)>(reinterpret_cast<void*>(GetProcAddress(module, "rfgrt_set_active")));
    g_set_dlss_mode = reinterpret_cast<void (*)(int)>(reinterpret_cast<void*>(GetProcAddress(module, "rfgrt_set_dlss_mode")));
    g_set_frame_generation = reinterpret_cast<void (*)(int)>(reinterpret_cast<void*>(GetProcAddress(module, "rfgrt_set_frame_generation")));
    g_add_emitter = reinterpret_cast<void (*)(const float*, const float*, float, float, const void*)>(
        reinterpret_cast<void*>(GetProcAddress(module, "rfgrt_add_emitter")));
    g_add_emitter_textured = reinterpret_cast<void (*)(const float*, const float*, float, float, const void*, int)>(
        reinterpret_cast<void*>(GetProcAddress(module, "rfgrt_add_emitter_textured")));
    if (set_binding == nullptr || initialize == nullptr || state == nullptr || g_set_active == nullptr)
    {
        return false;
    }
    const rfgrt_binding binding = {&seam_attach, &openrfg_seams_enable, &openrfg_seam_call_site};
    set_binding(&binding);
    // the fly camera ([FlyCamera] in backends\rfgrt\rfgrt.ini): the debug menu's FREE CAMERA row flies it, and while the
    // menu is open the menu gets the input and the view holds still
    if (const auto set_hold = reinterpret_cast<void (*)(bool (*)())>(reinterpret_cast<void*>(GetProcAddress(module, "rfgrt_fly_camera_set_hold"))))
    {
        set_hold(&debug_menu_is_open);
        g_fly_camera_available = reinterpret_cast<int (*)()>(reinterpret_cast<void*>(GetProcAddress(module, "rfgrt_fly_camera_available")));
        g_fly_camera_flying = reinterpret_cast<int (*)()>(reinterpret_cast<void*>(GetProcAddress(module, "rfgrt_fly_camera_flying")));
        g_fly_camera_request = reinterpret_cast<void (*)(int)>(reinterpret_cast<void*>(GetProcAddress(module, "rfgrt_fly_camera_request")));
    }
    g_set_active(on ? 1 : 0); // before its start: it switches, and starts on or off
    openrfg_rt_set_dlss_mode(dlss_mode);
    openrfg_rt_set_frame_generation(frame_generation);
    initialize();
    const auto emitters = reinterpret_cast<void (*)(const rfgrt_screen_quad*, unsigned int)>(reinterpret_cast<void*>(GetProcAddress(module, "rfgrt_screen_quads")));
    const auto emitters_on = reinterpret_cast<int (*)()>(reinterpret_cast<void*>(GetProcAddress(module, "rfgrt_screen_quads_on")));
    if (emitters != nullptr && emitters_on != nullptr && emitters_on() != 0)
    {
        Rl_rt_screens_sink = emitters;
    }
    // whether the path tracer's emitter lights light the effects (vfx_effect.cpp: the effects' own lights stay off then)
    Rl_rt_emitters_on = reinterpret_cast<int (*)()>(reinterpret_cast<void*>(GetProcAddress(module, "rfgrt_emitters_on")));
    // the game's lights path traced (Lights.PathTraced): both or neither
    const auto lights_sink = reinterpret_cast<void (*)(const rfgrt_scene_light*, unsigned int)>(
        reinterpret_cast<void*>(GetProcAddress(module, "rfgrt_scene_lights")));
    const auto lights_on = reinterpret_cast<int (*)()>(reinterpret_cast<void*>(GetProcAddress(module, "rfgrt_scene_lights_on")));
    if (lights_sink != nullptr && lights_on != nullptr)
    {
        Rl_rt_lights_sink = lights_sink;
        Rl_rt_lights_on = lights_on;
    }
    if (const auto sky_hazed = reinterpret_cast<int (*)()>(reinterpret_cast<void*>(GetProcAddress(module, "rfgrt_sky_hazed"))))
    {
        Rl_sky_haze_skip = sky_hazed;
    }
    return state() == 2;
}

bool openrfg_rt_fly_camera_available()
{
    return g_fly_camera_available != nullptr && g_fly_camera_flying != nullptr && g_fly_camera_request != nullptr &&
           g_fly_camera_available() != 0;
}

bool openrfg_rt_fly_camera_flying()
{
    return openrfg_rt_fly_camera_available() && g_fly_camera_flying() != 0;
}

void openrfg_rt_fly_camera_request(bool on)
{
    if (openrfg_rt_fly_camera_available())
    {
        g_fly_camera_request(on ? 1 : 0);
    }
}

bool openrfg_rt_set_active(bool on)
{
    return g_set_active != nullptr && g_set_active(on ? 1 : 0) != 0;
}

void openrfg_rt_set_dlss_mode(int mode)
{
    if (g_set_dlss_mode != nullptr)
    {
        g_set_dlss_mode(mode);
    }
}

void openrfg_rt_set_frame_generation(bool on)
{
    if (g_set_frame_generation != nullptr)
    {
        g_set_frame_generation(on ? 1 : 0);
    }
}

void openrfg_rt_add_emitter(const float position[3], const float color[3], float radius, float range, const void* key, int bitmap)
{
    if (g_add_emitter_textured != nullptr)
    {
        g_add_emitter_textured(position, color, radius, range, key, bitmap);
    }
    else if (g_add_emitter != nullptr)
    {
        g_add_emitter(position, color, radius, range, key);
    }
}
