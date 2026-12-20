// OpenRFG (new code): the debug menu. Not in rfg.exe.
//
// F1 or right shift (pressed and released alone) opens and closes it, in gameplay. It is drawn with the 2D calls (gr_rect,
// gr_string_scale) after everything else of gamestate_gp_render, not with the game's own menus, and it reads the
// keyboard and mouse itself (GetAsyncKeyState and the cursor, only while the game's window has the focus). While it is
// open the game sees every key up (key_poll's Key_input_swallowed) and no mouse (mouse_generic_poll's
// Mouse_input_swallowed: the cursor is freed, the menu draws its own and takes the wheel), and the player's movement
// and camera input are off.
//
// Pages (Tab / Shift+Tab):
//   MAIN       god mode, run speed, free camera, the gravity tether, tutorial skip, ambient range, HUD switches.
//              These were the F3-F10 keys (F3/F4 tether, F5 fog, F7 tutorial skip, F8 god, F9 speed, F10 free camera)
//              and the game options' ambient range row.
//   RENDER     the renderer's debug switches, OpenRFG's (fog, SSAO view, spot shadow views, test light) and the
//              original's that are linked (FXAA, cloud shadows, visibility debug draws, glass and cloth debug).
//   CONSOLE    the original debug console's commands (the dcf_* functions; retail registers none). Enter asks for
//              the argument line and runs the command as the console would (console_call_function); F2 shows its
//              usage. Their output goes to LOG.
//   FUNCTIONS  every linked global function whose arguments and result are void/bool/int/unsigned/float/const char*
//              (src/generated/debug_menu_table.cpp, from the link map). Enter asks for the arguments (space
//              separated; "player" and "vehicle" stand for the player's and its vehicle's handles; quotes for text).
//   GLOBALS    every linked global bool/int/unsigned/float: Enter or left/right switches a bool, left/right steps a
//              number (shift: 10x), Enter types a new value.
//   LOG        what the calls returned and printed.
// Typing in CONSOLE, FUNCTIONS and GLOBALS filters the list (backspace deletes, Ctrl+Backspace clears).
// Calls run on the game thread (debug_menu_do_frame) inside an SEH guard: a call that faults is reported, not fatal,
// though what it broke stays broken.
#include "volition/rfg/code/debug/debug_menu_table.h"

#include "backends/backends.h" // openrfg_backends_effective_renderer: the RENDER page's rows

#include "volition/rfg/code/camera/rfg_camera.h"
#include "volition/rfg/code/control/control_gameplay.h"
#include "volition/rfg/code/gameplay/mission_info.h"
#include "volition/rfg/code/gameplay/missions.h"
#include "volition/rfg/code/gamewide/game_options.h"
#include "volition/rfg/code/gamewide/game_trace.h"
#include "volition/rfg/code/gamewide/gameseq.h"
#include "volition/rfg/code/objects/humans/human.h"
#include "volition/rfg/code/objects/humans/player.h"
#include "volition/rfg/code/objects/object_safehouse.h"
#include "volition/rfg/code/rfg.h"
#include "volition/rfg/code/weapons/grav_tether.h"
#include "volition/rfg/code/weapons/weapons.h"
#include "volition/rfg/code/objects/inventory_item.h"
#include "volition/rfg/code/level/world.h"
#include "volition/rfg/code/ai/percept.h"
#include "volition/rfg/code/gamewide/stats.h"
#include "volition/rfg/code/vehicle/vehicle_class.h"
#include "volition/render_lib/code/gr/gr.h"
#include "volition/render_lib/code/gr/gr_font.h"
#include "volition/render_lib/code/rl_render_lib.h"
#include "volition/vlib/code/input/mouse.h"
#include "volition/vlib/code/os/frametime.h"
#include "volition/vlib/code/os/timer.h"
#include "volition/vlib/code/os/vconsole.h"
#include "volition/vlib/code/time/timestamp.h"
#include "volition/vlib/code/util/color.h"

#include <ctype.h>
#include <excpt.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <type_traits>
#include <windows.h> // GetAsyncKeyState, the foreground window (already in via the game headers)


void openrfg_log(const char*);

extern bool Key_input_swallowed;               // vlib key.cpp
extern int Key_input_swallowed_ms;             // vlib key.cpp
extern float Player_max_movement_speed_override; // player.cpp
extern int Ambient_range_pct;                  // game_options.cpp
extern int Ambient_spawn_mult;                 // game_options.cpp, 1-10
extern bool Hud_show_fps;                      // hud.cpp
extern bool Debug_show_hud;                    // hud.cpp
extern bool Dynamic_lights_test_light_toggle_request; // game_render.cpp
bool game_render_test_light_on();             // game_render.cpp
void camera_stop_slew_mode();                 // rfg_camera.cpp
void ai_system_set_alert_level_green();       // ai_system.cpp
void object_set_visibility_plus_children(object* objp, bool render); // object.cpp

// ---------------------------------------------------------------------------------------------------------------
// State

enum dm_tab
{
    DM_TAB_MAIN,
    DM_TAB_RENDER,
    DM_TAB_CONSOLE,
    DM_TAB_FUNCS,
    DM_TAB_GLOBALS,
    DM_TAB_LOG,
    DM_NUM_TABS,
};
static const char* const Dm_tab_names[DM_NUM_TABS] = {"MAIN", "RENDER", "CONSOLE", "FUNCTIONS", "GLOBALS", "LOG"};

static bool Dm_open;
static int Dm_tab;
static int Dm_sel[DM_NUM_TABS];
static int Dm_scroll[DM_NUM_TABS];
static char Dm_filter[DM_NUM_TABS][64];
static int Dm_frames_without_render; // game frames since the menu was last drawn
static bool Dm_swallow_until_release; // after closing: the keys that closed it stay away from the game until released
static bool Dm_saved_player_input = true;
static bool Dm_saved_camera_input = true;
static bool Dm_pages_built; // the MAIN/RENDER rows (dm_build_pages)
static bool Dm_options_dirty; // the ambient range changed: the options are saved when the menu closes
static bool Dm_save_options_request; // ... by debug_menu_do_frame (the game thread)

// The text prompt (arguments of a call, a typed value).
enum dm_edit_kind
{
    DM_EDIT_NONE,
    DM_EDIT_CALL,    // Dm_edit_index: Debug_menu_funcs
    DM_EDIT_VALUE,   // Dm_edit_index: Debug_menu_vars
};
static dm_edit_kind Dm_edit;
static int Dm_edit_index;
static char Dm_edit_buf[256];

// Features (the old F-keys).
static bool Dm_god;
static bool Dm_god_applied;
static int Dm_speed_idx;
static const float Dm_speeds[5] = {0.0f, 10.0f, 20.0f, 40.0f, 80.0f};
static const char* const Dm_speed_names[5] = {"NORMAL", "10 M/S", "20 M/S", "40 M/S", "80 M/S"};
static bool Dm_freecam;
static bool Dm_freecam_request;   // the wanted state, applied by debug_menu_do_frame
static bool Dm_skip_tutorial_request;
enum dm_player_action
{
    DM_PLAYER_NONE,
    DM_PLAYER_HEAL,
    DM_PLAYER_REFILL_AMMO,
    DM_PLAYER_SALVAGE,
    DM_PLAYER_ALERT_GREEN,
};
static volatile int Dm_player_action_request; // dm_player_action, run by debug_menu_do_frame
static volatile int Dm_cheat_request[NUM_CHEAT_INDEXES] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1}; // 0/1: stats_set_cheat, run by debug_menu_do_frame
static volatile int Dm_ai_ignore_request = -1; // 0/1: AI IGNORES PLAYER switched, run by debug_menu_do_frame
static vector Dm_home_pos;
static matrix Dm_home_orient;
static bool Dm_had_home;
static bool Dm_home_was_invulnerable;
static bool Dm_freecam_ai_was_ignoring; // the AI's ignore-the-player switch before the free camera turned it on
static const int Dm_ambient_pcts[9] = {100, 125, 150, 200, 250, 300, 400, 500, 600};

// One queued call, run by debug_menu_do_frame.
static volatile bool Dm_call_pending;
static int Dm_call_index;
static bool Dm_call_help;
static char Dm_call_args[256];

// The LOG page: the last lines.
static const int DM_LOG_LINES = 256;
static char Dm_log[DM_LOG_LINES][160];
static int Dm_log_head; // next line written
static int Dm_log_count;

static void dm_log(const char* fmt, ...)
{
    char text[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    // One entry per line.
    const char* p = text;
    while (*p != '\0')
    {
        const char* nl = strchr(p, '\n');
        const size_t n = nl != nullptr ? (size_t)(nl - p) : strlen(p);
        if (n > 0 || nl == nullptr)
        {
            char* dst = Dm_log[Dm_log_head];
            const size_t c = n < sizeof(Dm_log[0]) - 1 ? n : sizeof(Dm_log[0]) - 1;
            memcpy(dst, p, c);
            dst[c] = '\0';
            Dm_log_head = (Dm_log_head + 1) % DM_LOG_LINES;
            if (Dm_log_count < DM_LOG_LINES)
            {
                Dm_log_count++;
            }
        }
        if (nl == nullptr)
        {
            break;
        }
        p = nl + 1;
    }
}

static void dm_console_hook(const char* text)
{
    dm_log("%s", text);
}

static const char* dm_log_line(int i) // 0 = oldest
{
    const int start = (Dm_log_head - Dm_log_count + DM_LOG_LINES) % DM_LOG_LINES;
    return Dm_log[(start + i) % DM_LOG_LINES];
}

// ---------------------------------------------------------------------------------------------------------------
// The generated lists

static int dm_find_var(const char* name)
{
    for (int i = 0; i < Num_debug_menu_vars; i++)
    {
        if (strcmp(Debug_menu_vars[i].name, name) == 0)
        {
            return i;
        }
    }
    return -1;
}

static bool dm_is_console_func(const debug_menu_func_entry& e)
{
    return strcmp(e.sig, "v") == 0 && (strncmp(e.name, "dcf_", 4) == 0 || strncmp(e.name, "unused_dcf_", 11) == 0);
}

static const char* dm_console_name(const char* name)
{
    if (strncmp(name, "unused_dcf_", 11) == 0)
    {
        return name + 11;
    }
    if (strncmp(name, "dcf_", 4) == 0)
    {
        return name + 4;
    }
    return name;
}

static bool dm_matches(const char* name, const char* filter)
{
    if (filter[0] == '\0')
    {
        return true;
    }
    // Case-insensitive substring; spaces in the filter separate words that must all appear.
    char word[64];
    const char* f = filter;
    while (*f != '\0')
    {
        while (*f == ' ')
        {
            f++;
        }
        int n = 0;
        while (*f != '\0' && *f != ' ' && n < 63)
        {
            word[n++] = (char)tolower((unsigned char)*f++);
        }
        word[n] = '\0';
        if (n == 0)
        {
            continue;
        }
        bool found = false;
        for (const char* h = name; *h != '\0' && !found; h++)
        {
            int k = 0;
            while (word[k] != '\0' && h[k] != '\0' && tolower((unsigned char)h[k]) == word[k])
            {
                k++;
            }
            found = word[k] == '\0';
        }
        if (!found)
        {
            return false;
        }
    }
    return true;
}

// The filtered lists, rebuilt when the filter changes.
static int* Dm_list[DM_NUM_TABS];
static int Dm_list_count[DM_NUM_TABS];
static char Dm_list_filter[DM_NUM_TABS][64];
static bool Dm_list_built[DM_NUM_TABS];

static void dm_rebuild_list(int tab)
{
    if (Dm_list_built[tab] && strcmp(Dm_list_filter[tab], Dm_filter[tab]) == 0)
    {
        return;
    }
    const int total = tab == DM_TAB_GLOBALS ? Num_debug_menu_vars : Num_debug_menu_funcs;
    if (Dm_list[tab] == nullptr)
    {
        Dm_list[tab] = new int[total > 0 ? total : 1];
    }
    int n = 0;
    for (int i = 0; i < total; i++)
    {
        if (tab == DM_TAB_GLOBALS)
        {
            if (dm_matches(Debug_menu_vars[i].name, Dm_filter[tab]))
            {
                Dm_list[tab][n++] = i;
            }
        }
        else
        {
            const debug_menu_func_entry& e = Debug_menu_funcs[i];
            const bool console = dm_is_console_func(e);
            if ((tab == DM_TAB_CONSOLE) != console)
            {
                continue;
            }
            if (dm_matches(console ? dm_console_name(e.name) : e.name, Dm_filter[tab]))
            {
                Dm_list[tab][n++] = i;
            }
        }
    }
    Dm_list_count[tab] = n;
    strcpy(Dm_list_filter[tab], Dm_filter[tab]);
    Dm_list_built[tab] = true;
    if (Dm_sel[tab] >= n)
    {
        Dm_sel[tab] = n > 0 ? n - 1 : 0;
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Calling a function by signature (x64: argument i is in integer register i or xmm i by its own type, the rest on the
// stack in 8-byte slots; extra arguments are harmless, the caller owns the stack)

typedef unsigned long long dm_u64;

template <class T> static T dm_pick(dm_u64 v, float f);
template <> dm_u64 dm_pick<dm_u64>(dm_u64 v, float) { return v; }
template <> float dm_pick<float>(dm_u64, float f) { return f; }

template <class R, int M>
static R dm_invoke(void* fn, const dm_u64* a, const float* f)
{
    typedef typename std::conditional<(M & 1) != 0, float, dm_u64>::type T0;
    typedef typename std::conditional<(M & 2) != 0, float, dm_u64>::type T1;
    typedef typename std::conditional<(M & 4) != 0, float, dm_u64>::type T2;
    typedef typename std::conditional<(M & 8) != 0, float, dm_u64>::type T3;
    typedef R (*F)(T0, T1, T2, T3, dm_u64, dm_u64, dm_u64, dm_u64);
    return ((F)fn)(dm_pick<T0>(a[0], f[0]), dm_pick<T1>(a[1], f[1]), dm_pick<T2>(a[2], f[2]), dm_pick<T3>(a[3], f[3]), a[4], a[5], a[6], a[7]);
}

template <int M>
static void dm_call_mask(void* fn, bool float_ret, const dm_u64* a, const float* f, dm_u64* ri, float* rf)
{
    if (float_ret)
    {
        *rf = dm_invoke<float, M>(fn, a, f);
    }
    else
    {
        *ri = dm_invoke<dm_u64, M>(fn, a, f);
    }
}

typedef void (*dm_call_fn)(void*, bool, const dm_u64*, const float*, dm_u64*, float*);
static const dm_call_fn Dm_calls[16] = {
    dm_call_mask<0>, dm_call_mask<1>, dm_call_mask<2>, dm_call_mask<3>, dm_call_mask<4>, dm_call_mask<5>, dm_call_mask<6>, dm_call_mask<7>,
    dm_call_mask<8>, dm_call_mask<9>, dm_call_mask<10>, dm_call_mask<11>, dm_call_mask<12>, dm_call_mask<13>, dm_call_mask<14>, dm_call_mask<15>,
};

// 0 when the call returned, else the exception code.
static unsigned long dm_guarded_call(void* fn, int mask, bool float_ret, const dm_u64* a, const float* f, dm_u64* ri, float* rf)
{
    unsigned long code = 0;
    __try
    {
        Dm_calls[mask & 15](fn, float_ret, a, f, ri, rf);
    }
    __except (code = GetExceptionCode(), 1)
    {
        return code != 0 ? code : 1;
    }
    return 0;
}

static unsigned long dm_guarded_console_call(void (*fn)(), const char* args, bool help, int* result)
{
    unsigned long code = 0;
    __try
    {
        *result = console_call_function(fn, args, help);
    }
    __except (code = GetExceptionCode(), 1)
    {
        return code != 0 ? code : 1;
    }
    return 0;
}

static void dm_guarded_format_string(char* out, size_t n, const char* s)
{
    __try
    {
        snprintf(out, n, "\"%s\"", s);
    }
    __except (1)
    {
        snprintf(out, n, "(unreadable string %p)", (const void*)s);
    }
}

static unsigned int dm_player_handle()
{
    player* pp = player_get_local_player();
    return pp != nullptr ? pp->get_handle() : 0xFFFFFFFFu;
}

static unsigned int dm_vehicle_handle()
{
    player* pp = player_get_local_player();
    vehicle* vp = pp != nullptr ? human_in_vehicle(pp) : nullptr;
    return vp != nullptr ? vp->get_handle() : 0xFFFFFFFFu;
}

// Splits the argument line into tokens (quotes keep spaces). Returns the count.
static int dm_tokenize(char* line, char** tokens, int max_tokens)
{
    int n = 0;
    char* p = line;
    while (*p != '\0' && n < max_tokens)
    {
        while (*p == ' ')
        {
            p++;
        }
        if (*p == '\0')
        {
            break;
        }
        if (*p == '"')
        {
            p++;
            tokens[n++] = p;
            while (*p != '\0' && *p != '"')
            {
                p++;
            }
        }
        else
        {
            tokens[n++] = p;
            while (*p != '\0' && *p != ' ')
            {
                p++;
            }
        }
        if (*p != '\0')
        {
            *p++ = '\0';
        }
    }
    return n;
}

static bool dm_parse_int(const char* t, dm_u64* out)
{
    if (_stricmp(t, "player") == 0)
    {
        *out = dm_player_handle();
        return true;
    }
    if (_stricmp(t, "vehicle") == 0 || _stricmp(t, "veh") == 0)
    {
        *out = dm_vehicle_handle();
        return true;
    }
    if (_stricmp(t, "true") == 0 || _stricmp(t, "on") == 0)
    {
        *out = 1;
        return true;
    }
    if (_stricmp(t, "false") == 0 || _stricmp(t, "off") == 0)
    {
        *out = 0;
        return true;
    }
    char* end = nullptr;
    const long long v = strtoll(t, &end, 0);
    if (end == t || *end != '\0')
    {
        return false;
    }
    *out = (dm_u64)v;
    return true;
}

// FUNCTIONS: a function taking one bool gets an ON/OFF switch. Its state is a matching getter's (set -> get/is, read
// each game frame while the menu is open) or, with none, the last value the menu called it with (unknown until then).
static const int DM_MAX_FUNCS = 8192;
static volatile signed char Dm_func_bool[DM_MAX_FUNCS]; // -1 unknown, 0 off, 1 on
static int Dm_func_getter[DM_MAX_FUNCS];                 // index of the getter, -1 none
static bool Dm_func_bool_ready;

// One bool argument, and not a one-shot verb (camera_start_*(bool), mission_terminate(bool), ...).
static bool dm_is_bool_switch(const debug_menu_func_entry& e)
{
    if (e.sig == nullptr || strcmp(e.sig, "vb") != 0)
    {
        return false;
    }
    static const char* const verbs[] = {"start", "stop", "enter", "fade", "update", "terminate", "cycle", "next", "prev",
        "over", "signal", "catch", "restart", "frontend", "clamp", "show"};
    char word[64];
    const char* c = e.name;
    while (*c != '\0')
    {
        int n = 0;
        while (*c != '\0' && *c != '_')
        {
            if (n < (int)sizeof(word) - 1)
            {
                word[n++] = *c;
            }
            c++;
        }
        word[n] = '\0';
        for (const char* v : verbs)
        {
            if (strcmp(word, v) == 0)
            {
                return false;
            }
        }
        while (*c == '_')
        {
            c++;
        }
    }
    return true;
}

static int dm_find_func(const char* name, const char* sig)
{
    for (int i = 0; i < Num_debug_menu_funcs; i++)
    {
        if (strcmp(Debug_menu_funcs[i].name, name) == 0 && strcmp(Debug_menu_funcs[i].sig, sig) == 0)
        {
            return i;
        }
    }
    return -1;
}

// A getter for set-like names: x_set_y -> x_get_y / x_is_y / x_y, set_y -> get_y / is_y, x_enable -> x_enabled.
static int dm_find_getter(const char* name)
{
    // Getters named some other way.
    static const char* const pairs[][2] = {
        {"ai_ignore_player", "ai_is_ignoring_player"},
        {"control_enable_player_camera_input", "control_player_camera_input_enabled"},
        {"control_enable_player_input", "control_player_input_enabled"},
        {"game_pause", "game_is_paused"},
        {"hud_enable_button_input", "hud_is_button_input_enabled"},
        {"hud_hide", "hud_is_hidden"},
        {"ovl_inventory_disable", "ovl_inventory_is_disabled"},
    };
    for (const auto& p : pairs)
    {
        if (strcmp(name, p[0]) == 0)
        {
            return dm_find_func(p[1], "b");
        }
    }
    char cand[160];
    const char* forms[][2] = {{"_set_", "_get_"}, {"_set_", "_is_"}, {"_set_", "_"}, {"set_", "get_"}, {"set_", "is_"}};
    for (const auto& f : forms)
    {
        const char* at = strstr(name, f[0]);
        if (at == nullptr || (f[0][0] != '_' && at != name))
        {
            continue;
        }
        snprintf(cand, sizeof(cand), "%.*s%s%s", (int)(at - name), name, f[1], at + strlen(f[0]));
        const int g = dm_find_func(cand, "b");
        if (g >= 0)
        {
            return g;
        }
    }
    snprintf(cand, sizeof(cand), "%sd", name); // dust_enable -> dust_enabled
    int g = dm_find_func(cand, "b");
    if (g < 0)
    {
        snprintf(cand, sizeof(cand), "%s_enabled", name);
        g = dm_find_func(cand, "b");
    }
    return g;
}

static void dm_func_bool_init()
{
    if (Dm_func_bool_ready)
    {
        return;
    }
    for (int i = 0; i < Num_debug_menu_funcs && i < DM_MAX_FUNCS; i++)
    {
        Dm_func_bool[i] = -1;
        Dm_func_getter[i] = dm_is_bool_switch(Debug_menu_funcs[i]) ? dm_find_getter(Debug_menu_funcs[i].name) : -1;
    }
    Dm_func_bool_ready = true;
}

static bool dm_func_has_switch(int fi)
{
    return Dm_func_bool_ready && fi >= 0 && fi < DM_MAX_FUNCS && dm_is_bool_switch(Debug_menu_funcs[fi]);
}

static void dm_run_call(int index, const char* arg_line, bool help)
{
    const debug_menu_func_entry& e = Debug_menu_funcs[index];
    if (dm_is_console_func(e))
    {
        Console_output_hook = dm_console_hook;
        int result = 0;
        dm_log("> %s %s%s", dm_console_name(e.name), arg_line, help ? " (usage)" : "");
        const unsigned long code = dm_guarded_console_call((void (*)())e.fn, arg_line, help, &result);
        if (code != 0)
        {
            dm_log("  %s FAULTED (exception 0x%08lX)", e.name, code);
        }
        else if (result < 0)
        {
            dm_log("  bad argument");
        }
        GAME_TRACE("debug", "debug menu: console %s(%s)%s", e.name, arg_line, code != 0 ? " faulted" : "");
        return;
    }
    char line[256];
    strncpy(line, arg_line, sizeof(line) - 1);
    line[sizeof(line) - 1] = '\0';
    char* tokens[8];
    const int ntok = dm_tokenize(line, tokens, 8);
    const int nargs = (int)strlen(e.sig) - 1;
    if (ntok != nargs)
    {
        dm_log("%s: wants %d argument(s), got %d", e.name, nargs, ntok);
        return;
    }
    dm_u64 a[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    float f[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    int mask = 0;
    for (int i = 0; i < nargs; i++)
    {
        const char t = e.sig[1 + i];
        if (t == 'f')
        {
            char* end = nullptr;
            const float v = strtof(tokens[i], &end);
            if (end == tokens[i] || *end != '\0')
            {
                dm_log("%s: argument %d '%s' is not a number", e.name, i + 1, tokens[i]);
                return;
            }
            if (i < 4)
            {
                f[i] = v;
                mask |= 1 << i;
            }
            else
            {
                unsigned int bits;
                memcpy(&bits, &v, 4);
                a[i] = bits;
            }
        }
        else if (t == 's')
        {
            a[i] = (dm_u64)(size_t)tokens[i];
        }
        else if (!dm_parse_int(tokens[i], &a[i]))
        {
            dm_log("%s: argument %d '%s' is not a number", e.name, i + 1, tokens[i]);
            return;
        }
    }
    dm_u64 ri = 0;
    float rf = 0.0f;
    const char ret = e.sig[0];
    const unsigned long code = dm_guarded_call(e.fn, mask, ret == 'f', a, f, &ri, &rf);
    if (code != 0)
    {
        dm_log("> %s(%s) FAULTED (exception 0x%08lX)", e.name, arg_line, code);
        GAME_TRACE("debug", "debug menu: %s(%s) faulted", e.name, arg_line);
        return;
    }
    if (index < DM_MAX_FUNCS && strcmp(e.sig, "vb") == 0)
    {
        Dm_func_bool[index] = (signed char)((a[0] & 0xFF) != 0 ? 1 : 0);
    }
    char value[200];
    switch (ret)
    {
    case 'b': snprintf(value, sizeof(value), "%s", (ri & 0xFF) != 0 ? "true" : "false"); break;
    case 'i': snprintf(value, sizeof(value), "%d", (int)(unsigned int)ri); break;
    case 'u': snprintf(value, sizeof(value), "%u (0x%X)", (unsigned int)ri, (unsigned int)ri); break;
    case 'f': snprintf(value, sizeof(value), "%g", rf); break;
    case 's':
        if (ri == 0)
        {
            snprintf(value, sizeof(value), "null");
        }
        else
        {
            dm_guarded_format_string(value, sizeof(value), (const char*)(size_t)ri);
        }
        break;
    default: value[0] = '\0'; break;
    }
    if (value[0] != '\0')
    {
        dm_log("> %s(%s) = %s", e.name, arg_line, value);
    }
    else
    {
        dm_log("> %s(%s) done", e.name, arg_line);
    }
    GAME_TRACE("debug", "debug menu: %s(%s) %s", e.name, arg_line, value);
}

static void dm_queue_call(int index, const char* args, bool help)
{
    if (Dm_call_pending)
    {
        dm_log("(a call is still waiting for the next game frame)");
        return;
    }
    Dm_call_index = index;
    Dm_call_help = help;
    strncpy(Dm_call_args, args, sizeof(Dm_call_args) - 1);
    Dm_call_args[sizeof(Dm_call_args) - 1] = '\0';
    Dm_call_pending = true;
}

// Flips a FUNCTIONS switch (unknown turns it on).
static void dm_func_toggle(int fi, int on)
{
    if (on < 0)
    {
        on = Dm_func_bool[fi] == 1 ? 0 : 1;
    }
    dm_queue_call(fi, on != 0 ? "1" : "0", false);
}

// ---------------------------------------------------------------------------------------------------------------
// Input ownership: the menu, the free camera and the game all switch the player's input.

static void dm_set_player_input(bool enable)
{
    if (Dm_open)
    {
        Dm_saved_player_input = enable; // applied when the menu closes
    }
    else
    {
        control_enable_player_input(enable);
    }
}

static void dm_open_menu()
{
    Dm_open = true;
    Dm_pages_built = false; // the renderer may have changed (its rows)
    Dm_saved_player_input = control_player_input_enabled();
    Dm_saved_camera_input = control_player_camera_input_enabled();
    control_enable_player_input(false);
    control_enable_player_camera_input(false);
    Console_output_hook = dm_console_hook;
    GAME_TRACE("debug", "debug menu open");
}

static void dm_close_menu()
{
    if (!Dm_open)
    {
        return;
    }
    Dm_open = false;
    Dm_edit = DM_EDIT_NONE;
    Dm_swallow_until_release = true;
    // What the menu wrote on open was "off": a value that is on now was switched by the game (a mission, a cutscene's
    // end) while the menu was open, and stays. Off is left to the saved value.
    if (!control_player_input_enabled())
    {
        control_enable_player_input(Dm_saved_player_input);
    }
    if (!control_player_camera_input_enabled())
    {
        control_enable_player_camera_input(Dm_saved_camera_input);
    }
    if (Dm_options_dirty)
    {
        Dm_options_dirty = false;
        Dm_save_options_request = true;
    }
    GAME_TRACE("debug", "debug menu closed");
}

bool debug_menu_is_open()
{
    return Dm_open;
}

// ---------------------------------------------------------------------------------------------------------------
// Game-thread work (mission_system_do_frame)

static void dm_apply_freecam(bool on)
{
    if (on == Dm_freecam)
    {
        return;
    }
    Dm_freecam = on;
    player* sp = player_get_local_player();
    if (on)
    {
        Rfg_camera.ideal_pos = Rfg_camera.real_pos;
        Rfg_camera.ideal_orient = Rfg_camera.real_orient;
        camera_start_slew_mode();
        if (sp != nullptr)
        {
            Dm_home_pos = sp->pos;
            Dm_home_orient = sp->orient;
            Dm_had_home = true;
            Dm_home_was_invulnerable = sp->hflags.invulnerable;
            player_set_player_invulnerable(sp, true);
            Dm_freecam_ai_was_ignoring = ai_is_ignoring_player();
            ai_ignore_player(true); // every npc forgets the player and ignores it
        }
        dm_set_player_input(false);
    }
    else
    {
        camera_stop_slew_mode();
        if (sp != nullptr && Dm_had_home)
        {
            human_teleport_unsafe(sp, Dm_home_pos, Dm_home_orient);
            if (!Dm_home_was_invulnerable && !Dm_god)
            {
                player_set_player_invulnerable(sp, false);
            }
        }
        Dm_had_home = false;
        dm_set_player_input(true);
        if (sp != nullptr)
        {
            // The body and its child objects (clothing pieces, backpack, carried weapons) shown again, as the game
            // does when a human leaves its in-vehicle hiding (human::update_render).
            object_set_visibility_plus_children(sp, true);
            if (!Dm_freecam_ai_was_ignoring)
            {
                ai_ignore_player(false);
            }
        }
    }
    GAME_TRACE("debug", "free camera %s", on ? "ON" : "OFF");
}

static void dm_skip_tutorial()
{
    if (!mission_is_active() || mission_get_mode() != MISSION_MODE_TUTORIAL)
    {
        dm_log("Skip tutorial: no tutorial is running");
        return;
    }
    player* pp = player_get_local_player();
    if (pp == nullptr)
    {
        return;
    }
    object_safehouse* sh = safehouse_find_nearest_safehouse(pp->pos, true, true);
    if (sh != nullptr)
    {
        vector pos;
        matrix orient;
        if (safehouse_get_start_pos_orient(pos, orient, sh))
        {
            human_teleport(pp, pos, orient, 2.0f, true);
        }
    }
    GAME_TRACE("mission", "debug menu: skipping the tutorial, safehouse=%d", sh != nullptr ? 1 : 0);
    dm_log("Tutorial skipped%s", sh != nullptr ? ", warped to the nearest safehouse" : " (no safehouse found)");
    dm_set_player_input(true);
}

static void dm_run_player_action(int action)
{
    player* pp = player_get_local_player();
    if (pp == nullptr)
    {
        return;
    }
    switch (action)
    {
    case DM_PLAYER_HEAL:
        pp->refill_health(1.0f);
        dm_log("Healed");
        break;
    case DM_PLAYER_REFILL_AMMO:
    {
        int n = 0;
        for (inventory_item* iip = pp->inventory; iip != nullptr;)
        {
            weapon* wp = iip->weapon_handle != 0xFFFFFFFF ? World.object_from_handle<weapon>(iip->weapon_handle) : nullptr;
            if (wp != nullptr)
            {
                wp->fill_ammo();
                n++;
            }
            iip = iip->next;
            if (iip == pp->inventory)
            {
                break;
            }
        }
        dm_log("Refilled %d weapons", n);
        break;
    }
    case DM_PLAYER_SALVAGE:
        pp->meta_data.add_salvage(1000, false);
        dm_log("Salvage: %d", pp->meta_data.get_salvage());
        break;
    case DM_PLAYER_ALERT_GREEN:
        ai_system_set_alert_level_green();
        dm_log("Alert level green");
        break;
    default:
        break;
    }
    GAME_TRACE("debug", "debug menu: player action %d", action);
}

void debug_menu_do_frame()
{
    // A menu left open without being drawn (the level went away): give the input back. Counted in game frames, so a
    // long streaming stall does not close it.
    if (Dm_open && ++Dm_frames_without_render > 30)
    {
        dm_close_menu();
    }
    if (Dm_save_options_request)
    {
        Dm_save_options_request = false;
        game_options_save(); // the ini's ambient_range_pct (game_save_write_settings -> the ini thread)
    }
    if (Dm_freecam_request != Dm_freecam)
    {
        dm_apply_freecam(Dm_freecam_request);
    }
    if (Dm_skip_tutorial_request)
    {
        Dm_skip_tutorial_request = false;
        dm_skip_tutorial();
    }
    if (Dm_ai_ignore_request >= 0)
    {
        if (Dm_freecam)
        {
            Dm_freecam_ai_was_ignoring = Dm_ai_ignore_request != 0; // kept when the free camera ends
        }
        else
        {
            ai_ignore_player(Dm_ai_ignore_request != 0);
        }
        Dm_ai_ignore_request = -1;
    }
    for (int i = 0; i < NUM_CHEAT_INDEXES; i++)
    {
        if (Dm_cheat_request[i] >= 0)
        {
            stats_set_cheat((cheat_indexes)i, Dm_cheat_request[i] != 0);
            GAME_TRACE("debug", "debug menu: cheat %d %s", i, Dm_cheat_request[i] != 0 ? "ON" : "OFF");
            Dm_cheat_request[i] = -1;
        }
    }
    if (Dm_player_action_request != DM_PLAYER_NONE)
    {
        dm_run_player_action(Dm_player_action_request);
        Dm_player_action_request = DM_PLAYER_NONE;
    }
    if (Dm_call_pending)
    {
        dm_run_call(Dm_call_index, Dm_call_args, Dm_call_help);
        Dm_call_pending = false;
    }
    if (Dm_open && Dm_func_bool_ready)
    {
        // The FUNCTIONS switches' getters (one that faults is not read again).
        for (int i = 0; i < Num_debug_menu_funcs && i < DM_MAX_FUNCS; i++)
        {
            const int g = Dm_func_getter[i];
            if (g < 0)
            {
                continue;
            }
            const dm_u64 a[8] = {0, 0, 0, 0, 0, 0, 0, 0};
            const float f[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            dm_u64 ri = 0;
            float rf = 0.0f;
            if (dm_guarded_call(Debug_menu_funcs[g].fn, 0, false, a, f, &ri, &rf) != 0)
            {
                Dm_func_getter[i] = -1;
                continue;
            }
            Dm_func_bool[i] = (signed char)((ri & 0xFF) != 0 ? 1 : 0);
        }
    }
    player* pp = player_get_local_player();
    if (pp != nullptr)
    {
        if (Dm_god && !pp->hflags.invulnerable)
        {
            player_set_player_invulnerable(pp, true);
            Dm_god_applied = true;
        }
        else if (!Dm_god && Dm_god_applied)
        {
            if (!Dm_freecam)
            {
                player_set_player_invulnerable(pp, false);
            }
            Dm_god_applied = false;
        }
    }
    Player_max_movement_speed_override = Dm_speeds[Dm_speed_idx];
    // While the free camera is on, the player's body follows it, so the world streams, spawns NPCs and vehicles
    // around the camera.
    if (Dm_freecam && pp != nullptr)
    {
        human_teleport_unsafe(pp, Rfg_camera.ideal_pos, pp->orient);
        // The body and every child object (clothing pieces, backpack, carried weapons: set_is_visible alone hides
        // only the body), each frame since equipping and the game show items again.
        object_set_visibility_plus_children(pp, false);
        ai_ignore_player(true); // a mission that switched it off meanwhile
    }
}

// ---------------------------------------------------------------------------------------------------------------
// The MAIN and RENDER pages: rows

enum dm_row_kind
{
    DM_ROW_TOGGLE,
    DM_ROW_CHOICE,
    DM_ROW_ACTION,
    DM_ROW_HEADER,
    DM_ROW_NOTE,   // a line of grey text (hint), not selectable
};

// When a row shows: the original renderer's debug views are drawn over by the path tracer. The two FREE CAMERA rows:
// the fly camera when one is on (the path tracer's, [FlyCamera] Enabled in backends\rfgrt\rfgrt.ini; else the PhysX
// mod's, in backends\rfgphys.ini, off: backends.h openrfg_backends_fly_camera_available), else the game's slew camera.
enum dm_row_show
{
    DM_SHOW_ALWAYS,
    DM_SHOW_ORIGINAL_RENDERER,
    DM_SHOW_PATH_TRACED,
    DM_SHOW_NO_FLY_CAMERA,
    DM_SHOW_FLY_CAMERA,
};

struct dm_row
{
    dm_row_kind kind;
    const char* label;
    const char* hint;
    bool (*get)();                 // toggle
    void (*set)(bool on);          // toggle
    int (*get_choice)();           // choice
    void (*set_choice)(int i);     // choice
    int num_choices;               // choice
    const char* (*choice_name)(int i);
    void (*run)();                 // action
    const char* var_name;          // toggle of a generated global (by name; left out when not linked)
    dm_row_show show;
};

static bool dm_get_god() { return Dm_god; }
static void dm_set_god(bool on) { Dm_god = on; GAME_TRACE("debug", "god mode %s", on ? "ON" : "OFF"); }
static int dm_get_speed() { return Dm_speed_idx; }
static void dm_set_speed(int i) { Dm_speed_idx = i; GAME_TRACE("debug", "run speed override %.0f (0 = normal)", Dm_speeds[i]); }
static const char* dm_speed_name(int i) { return Dm_speed_names[i]; }
static bool dm_get_freecam() { return Dm_freecam_request; }
static void dm_set_freecam(bool on) { Dm_freecam_request = on; }
static bool dm_get_flycam() { return openrfg_backends_fly_camera_flying(); }
static void dm_set_flycam(bool on)
{
    openrfg_backends_fly_camera_request(on); // it starts once the menu is closed (it holds still while the menu is open)
    GAME_TRACE("debug", "fly camera %s", on ? "ON" : "OFF");
}
static bool dm_get_tether() { return grav_tether_is_enabled(); }
static void dm_set_tether(bool) { grav_tether_request_toggle(); }
static int dm_get_tether_mode() { return grav_tether_chunk_mode() ? 1 : 0; }
static void dm_set_tether_mode(int) { grav_tether_request_mode(); }
static const char* dm_tether_mode_name(int i) { return i == 0 ? "PIECE" : "CHUNK"; }
static void dm_run_skip_tutorial() { Dm_skip_tutorial_request = true; }
static int dm_get_ambient()
{
    for (int i = 0; i < 9; i++)
    {
        if (Dm_ambient_pcts[i] == Ambient_range_pct)
        {
            return i;
        }
    }
    return 0;
}
static void dm_set_ambient(int i)
{
    Ambient_range_pct = Dm_ambient_pcts[i];
    Dm_options_dirty = true;
}
static const char* dm_ambient_name(int i)
{
    static char text[16];
    snprintf(text, sizeof(text), "%d%%", Dm_ambient_pcts[i]);
    return text;
}
static bool dm_get_unlimited_ammo() { return weapons_get_unlimited_ammo(); }
static void dm_set_unlimited_ammo(bool on) { weapons_set_unlimited_ammo(on); }
static bool dm_get_no_reload() { return weapons_get_unlimited_magazine_ammo(); }
static void dm_set_no_reload(bool on) { weapons_set_unlimited_magazine_ammo(on); }
static bool dm_get_ai_ignore() { return Dm_ai_ignore_request >= 0 ? Dm_ai_ignore_request != 0 : (Dm_freecam ? Dm_freecam_ai_was_ignoring : ai_is_ignoring_player()); }
static void dm_set_ai_ignore(bool on) { Dm_ai_ignore_request = on ? 1 : 0; }
static void dm_run_heal() { Dm_player_action_request = DM_PLAYER_HEAL; }
static void dm_run_refill() { Dm_player_action_request = DM_PLAYER_REFILL_AMMO; }
static void dm_run_salvage() { Dm_player_action_request = DM_PLAYER_SALVAGE; }
static void dm_run_alert_green() { Dm_player_action_request = DM_PLAYER_ALERT_GREEN; }
// The game's cheats (as its cheats menu switches them: cheats on in a game block saving unless ALLOW SAVING WITH
// CHEATS is on).
#define DM_CHEAT(n, idx) \
    static bool dm_get_cheat_##n() { return Dm_cheat_request[idx] >= 0 ? Dm_cheat_request[idx] != 0 : stats_cheat_enabled(idx); } \
    static void dm_set_cheat_##n(bool on) { Dm_cheat_request[idx] = on ? 1 : 0; }
DM_CHEAT(hammer, CHEATS_SUPER_HAMMER)
DM_CHEAT(debris, CHEATS_SUPER_DEBRIS)
DM_CHEAT(tough, CHEATS_SUPER_TOUGHNESS)
DM_CHEAT(sprint, CHEATS_SUPER_SPRINTING)
DM_CHEAT(jetpack, CHEATS_SUPER_JETPACK)
DM_CHEAT(ammo, CHEATS_UNLIMITED_AMMO)
DM_CHEAT(turrets, CHEATS_COOL_TURRETS)
DM_CHEAT(upgrades, CHEATS_FREE_UPGRADES)
DM_CHEAT(morale, CHEATS_MAX_MORALE)
DM_CHEAT(tech, CHEATS_MAX_TECHNOLOGY)
DM_CHEAT(yellow, CHEATS_ALWAYS_YELLOW_ALERT)
DM_CHEAT(hotg, CHEATS_HAMMER_OF_THE_GODS)
DM_CHEAT(satellite, CHEATS_SATELLITE_MODE)
#undef DM_CHEAT
static int dm_get_mult()
{
    return Ambient_spawn_mult >= 1 && Ambient_spawn_mult <= 10 ? Ambient_spawn_mult - 1 : 0;
}
static void dm_set_mult(int i)
{
    Ambient_spawn_mult = i + 1;
    Dm_options_dirty = true;
}
static const char* dm_mult_name(int i)
{
    static char text[8];
    snprintf(text, sizeof(text), "%dx", i + 1);
    return text;
}
static bool dm_get_hud() { return Debug_show_hud; }
static void dm_set_hud(bool on) { Debug_show_hud = on; }
static bool dm_get_fps() { return Hud_show_fps; }
static void dm_set_fps(bool on) { Hud_show_fps = on; }
static bool dm_get_test_light() { return game_render_test_light_on() != Dynamic_lights_test_light_toggle_request; }
static void dm_set_test_light(bool) { Dynamic_lights_test_light_toggle_request = !Dynamic_lights_test_light_toggle_request; }

static const dm_row Dm_main_rows[] = {
    {DM_ROW_HEADER, "PLAYER"},
    {DM_ROW_TOGGLE, "GOD MODE", "The player takes no damage.", dm_get_god, dm_set_god},
    {DM_ROW_CHOICE, "RUN SPEED", "Overrides the player's top running speed.", nullptr, nullptr, dm_get_speed, dm_set_speed, 5, dm_speed_name},
    {DM_ROW_TOGGLE, "FREE CAMERA", "Mouse looks, WASD moves, E/Q up/down, Shift 5x. The body follows; off warps it home.", dm_get_freecam, dm_set_freecam, nullptr, nullptr, 0, nullptr, nullptr, nullptr, DM_SHOW_NO_FLY_CAMERA},
    {DM_ROW_TOGGLE, "FREE CAMERA", "F10 too. WASD, Space/Ctrl up/down, Q/E roll, wheel zooms, Shift/Alt. The player stays.", dm_get_flycam, dm_set_flycam, nullptr, nullptr, 0, nullptr, nullptr, nullptr, DM_SHOW_FLY_CAMERA},
    {DM_ROW_TOGGLE, "GRAVITY TETHER", "Turns the EDF pistol into the tether. Fire grabs, reload throws, zoom freezes.", dm_get_tether, dm_set_tether},
    {DM_ROW_CHOICE, "TETHER MODE", "Piece pulls single pieces out of buildings; chunk tears whole chunks off.", nullptr, nullptr, dm_get_tether_mode, dm_set_tether_mode, 2, dm_tether_mode_name},
    {DM_ROW_TOGGLE, "UNLIMITED AMMO", "Reserve ammo never runs out (the debug switch: not a cheat, saving stays allowed).", dm_get_unlimited_ammo, dm_set_unlimited_ammo},
    {DM_ROW_TOGGLE, "NO RELOAD", "The magazine never empties.", dm_get_no_reload, dm_set_no_reload},
    {DM_ROW_TOGGLE, "AI IGNORES PLAYER", "Every NPC forgets the player and ignores it (free camera turns it on while it lasts).", dm_get_ai_ignore, dm_set_ai_ignore},
    {DM_ROW_ACTION, "HEAL", "Full health.", nullptr, nullptr, nullptr, nullptr, 0, nullptr, dm_run_heal},
    {DM_ROW_ACTION, "REFILL AMMO", "Every carried weapon full.", nullptr, nullptr, nullptr, nullptr, 0, nullptr, dm_run_refill},
    {DM_ROW_ACTION, "ADD 1000 SALVAGE", "", nullptr, nullptr, nullptr, nullptr, 0, nullptr, dm_run_salvage},
    {DM_ROW_ACTION, "ALERT TO GREEN", "The EDF alert level back to green.", nullptr, nullptr, nullptr, nullptr, 0, nullptr, dm_run_alert_green},
    {DM_ROW_TOGGLE, "INSTANT WEAPON SWITCH", "Weapons are drawn with no equip animation.", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, "Player_instant_weapon_change", DM_SHOW_ALWAYS},
    {DM_ROW_TOGGLE, "INSTANT HOLSTER", "Weapons are put away with no animation.", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, "Player_instant_unequip", DM_SHOW_ALWAYS},
    {DM_ROW_TOGGLE, "RELOAD LEVEL ON DEATH", "The original debug setting: a death reloads the level.", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, "Reload_level_on_death", DM_SHOW_ALWAYS},
    {DM_ROW_TOGGLE, "DISABLE COVER", "The player never takes cover.", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, "Player_disable_cover", DM_SHOW_ALWAYS},
    {DM_ROW_HEADER, "WORLD"},
    {DM_ROW_ACTION, "SKIP TUTORIAL", "During the tutorial: ends it and warps to the nearest safehouse.", nullptr, nullptr, nullptr, nullptr, 0, nullptr, dm_run_skip_tutorial},
    {DM_ROW_CHOICE, "AMBIENT RANGE", "Spawn/despawn distance of ambient pedestrians and traffic (saved with the options).", nullptr, nullptr, dm_get_ambient, dm_set_ambient, 9, dm_ambient_name},
    {DM_ROW_CHOICE, "AMBIENT SPAWN MULTIPLIER", "How many ambient pedestrians and road vehicles (saved with the options).", nullptr, nullptr, dm_get_mult, dm_set_mult, 10, dm_mult_name},
    {DM_ROW_TOGGLE, "NO REINFORCEMENTS", "EDF reinforcements never spawn.", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, "Disable_reinforcement_spawn", DM_SHOW_ALWAYS},
    {DM_ROW_TOGGLE, "NO EDF PATROLS", "Ambient EDF actions (patrols, checkpoints) stop starting.", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, "Disable_ambient_edf", DM_SHOW_ALWAYS},
    {DM_ROW_TOGGLE, "NO NPC VS NPC DAMAGE", "NPCs do not hurt each other (missions also set this).", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, "No_npc_npc_damage", DM_SHOW_ALWAYS},
    {DM_ROW_TOGGLE, "UNLOCK ALL MISSIONS", "Every mission counts as unlocked.", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, "Unlock_all_missions", DM_SHOW_ALWAYS},
    {DM_ROW_TOGGLE, "PAUSE TIME OF DAY", "The clock stops where it is.", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, "TOD_pause", DM_SHOW_ALWAYS},
    {DM_ROW_TOGGLE, "VEHICLE DEFORMATION", "Vehicles dent and bend (vehicles loaded while off stay rigid).", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, "Vehicle_deformation_enabled", DM_SHOW_ALWAYS},
    {DM_ROW_TOGGLE, "BREAKABLE GLASS", "Windows shatter.", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, "Glass_enabled", DM_SHOW_ALWAYS},
    {DM_ROW_TOGGLE, "CLOTH SIMULATION OFF", "Flags and cloth stop moving.", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, "Cloth_sim_disabled", DM_SHOW_ALWAYS},
    {DM_ROW_TOGGLE, "PAUSE STREAMING", "Stops world streaming where it is.", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, "Stream_pause", DM_SHOW_ALWAYS},
    {DM_ROW_HEADER, "GAME CHEATS"},
    {DM_ROW_NOTE, "", "The game's own cheats. Turning one on marks this game as cheated: stats and achievements stop (as with the game's cheats menu).", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, nullptr, DM_SHOW_ALWAYS},
    {DM_ROW_TOGGLE, "SUPER HAMMER", "Hammer hits destroy far more.", dm_get_cheat_hammer, dm_set_cheat_hammer},
    {DM_ROW_TOGGLE, "SUPER DEBRIS", "Flying debris hits much harder.", dm_get_cheat_debris, dm_set_cheat_debris},
    {DM_ROW_TOGGLE, "SUPER TOUGHNESS", "Much more health.", dm_get_cheat_tough, dm_set_cheat_tough},
    {DM_ROW_TOGGLE, "SUPER SPRINTING", "Much faster sprint.", dm_get_cheat_sprint, dm_set_cheat_sprint},
    {DM_ROW_TOGGLE, "SUPER JETPACK", "The jetpack never runs out.", dm_get_cheat_jetpack, dm_set_cheat_jetpack},
    {DM_ROW_TOGGLE, "UNLIMITED AMMO (CHEAT)", "The cheat version of unlimited ammo.", dm_get_cheat_ammo, dm_set_cheat_ammo},
    {DM_ROW_TOGGLE, "COOL TURRETS", "Turrets never overheat.", dm_get_cheat_turrets, dm_set_cheat_turrets},
    {DM_ROW_TOGGLE, "FREE UPGRADES", "Upgrades cost no salvage.", dm_get_cheat_upgrades, dm_set_cheat_upgrades},
    {DM_ROW_TOGGLE, "MAX MORALE", "", dm_get_cheat_morale, dm_set_cheat_morale},
    {DM_ROW_TOGGLE, "MAX TECHNOLOGY", "Every weapon and upgrade available.", dm_get_cheat_tech, dm_set_cheat_tech},
    {DM_ROW_TOGGLE, "ALWAYS YELLOW ALERT", "The EDF alert never goes past yellow.", dm_get_cheat_yellow, dm_set_cheat_yellow},
    {DM_ROW_TOGGLE, "HAMMER OF THE GODS", "A shockwave on every hammer hit.", dm_get_cheat_hotg, dm_set_cheat_hotg},
    {DM_ROW_TOGGLE, "SATELLITE MODE", "The satellite artillery view.", dm_get_cheat_satellite, dm_set_cheat_satellite},
    {DM_ROW_HEADER, "INTERFACE"},
    {DM_ROW_TOGGLE, "SHOW HUD", "The original debug switch for the whole HUD.", dm_get_hud, dm_set_hud},
    {DM_ROW_TOGGLE, "FPS COUNTER", "The frame rate, top left.", dm_get_fps, dm_set_fps},
    {DM_ROW_TOGGLE, "MINIMAP", "", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, "Show_minimap", DM_SHOW_ALWAYS},
    {DM_ROW_TOGGLE, "ALLOW SAVING WITH CHEATS", "", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, "Cheats_allow_saving", DM_SHOW_ALWAYS},
};

static const dm_row Dm_render_rows[] = {
    {DM_ROW_HEADER, "ANY RENDERER"},
    {DM_ROW_TOGGLE, "TEST LIGHT", "A bright orange point light 4 m ahead of the camera (Ctrl+Shift+L).", dm_get_test_light, dm_set_test_light},
    {DM_ROW_TOGGLE, "CLOUD SHADOWS", "The moving cloud shadows on the ground (the path tracer reads this too).", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, "g_cloudShadowEnabled", DM_SHOW_ALWAYS},
    {DM_ROW_HEADER, "ORIGINAL RENDERER ONLY"},
    {DM_ROW_NOTE, "", "Path tracing is on and draws over these. Set RENDERER to Original in the options (main menu) to use them.", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, nullptr, DM_SHOW_PATH_TRACED},
    {DM_ROW_TOGGLE, "FOG OFF", "Turns the scene fog and sky haze off (was F5).", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, "g_fogDisabled", DM_SHOW_ORIGINAL_RENDERER},
    {DM_ROW_TOGGLE, "SSAO DEBUG VIEW", "The AO buffer full screen; white = no occlusion (Ctrl+Shift+O).", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, "g_ssaoVisEnabled", DM_SHOW_ORIGINAL_RENDERER},
    {DM_ROW_TOGGLE, "SPOT SHADOW DEBUG VIEW", "The nearest spot light's shadow map full screen (Ctrl+Shift+K).", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, "g_spotShadowVisEnabled", DM_SHOW_ORIGINAL_RENDERER},
    {DM_ROW_TOGGLE, "SPOT SHADOW: LIGHT PASS", "Draw the map's casters with the light's sphere pass (Ctrl+Shift+J).", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, "g_spotShadowUseLightPass", DM_SHOW_ORIGINAL_RENDERER},
    {DM_ROW_TOGGLE, "FXAA", "The anti-aliasing pass (off while DLSS is on).", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, "g_fxaaEnabled", DM_SHOW_ORIGINAL_RENDERER},
    {DM_ROW_TOGGLE, "CLONE MESH RENDERING", "Undergrowth and other instanced meshes.", nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr, "g_cloneMeshRenderingEnabled", DM_SHOW_ORIGINAL_RENDERER},
};

// A page's rows, with the generated-global rows whose global is not linked left out.
static const dm_row* Dm_page_rows[2][64];
static int Dm_page_var[2][64];
static int Dm_page_count[2];

static void dm_build_pages()
{
    if (Dm_pages_built)
    {
        return;
    }
    Dm_pages_built = true;
    const bool path_traced = openrfg_backends_effective_renderer() == OPENRFG_RENDERER_PATH_TRACED;
    const bool fly_camera = openrfg_backends_fly_camera_available();
    const dm_row* sources[2] = {Dm_main_rows, Dm_render_rows};
    const int counts[2] = {(int)(sizeof(Dm_main_rows) / sizeof(Dm_main_rows[0])), (int)(sizeof(Dm_render_rows) / sizeof(Dm_render_rows[0]))};
    for (int p = 0; p < 2; p++)
    {
        int n = 0;
        for (int i = 0; i < counts[p] && n < 64; i++)
        {
            const dm_row& r = sources[p][i];
            if ((r.show == DM_SHOW_ORIGINAL_RENDERER && path_traced) || (r.show == DM_SHOW_PATH_TRACED && !path_traced) ||
                (r.show == DM_SHOW_NO_FLY_CAMERA && fly_camera) || (r.show == DM_SHOW_FLY_CAMERA && !fly_camera))
            {
                continue;
            }
            int var = -1;
            if (r.var_name != nullptr)
            {
                var = dm_find_var(r.var_name);
                if (var < 0 || Debug_menu_vars[var].type != 'b')
                {
                    continue;
                }
            }
            Dm_page_rows[p][n] = &r;
            Dm_page_var[p][n] = var;
            n++;
        }
        Dm_page_count[p] = n;
        const int tab = p == 0 ? DM_TAB_MAIN : DM_TAB_RENDER;
        Dm_sel[tab] = Dm_sel[tab] < n ? Dm_sel[tab] : 0;
    }
}

static bool dm_row_get(int page, int i)
{
    const dm_row& r = *Dm_page_rows[page][i];
    if (Dm_page_var[page][i] >= 0)
    {
        return *(bool*)Debug_menu_vars[Dm_page_var[page][i]].addr;
    }
    return r.get != nullptr && r.get();
}

static void dm_row_activate(int page, int i, int dir) // dir: 0 Enter, -1/+1 left/right
{
    const dm_row& r = *Dm_page_rows[page][i];
    switch (r.kind)
    {
    case DM_ROW_TOGGLE:
    {
        const bool on = !dm_row_get(page, i);
        if (Dm_page_var[page][i] >= 0)
        {
            *(bool*)Debug_menu_vars[Dm_page_var[page][i]].addr = on;
        }
        else if (r.set != nullptr)
        {
            r.set(on);
        }
        GAME_TRACE("debug", "debug menu: %s %s", r.label, on ? "ON" : "OFF");
        break;
    }
    case DM_ROW_CHOICE:
    {
        const int cur = r.get_choice();
        const int next = (cur + (dir < 0 ? r.num_choices - 1 : 1)) % r.num_choices;
        r.set_choice(next);
        break;
    }
    case DM_ROW_ACTION:
        if (dir == 0)
        {
            r.run();
        }
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Keyboard (GetAsyncKeyState, with auto-repeat)

static bool Dm_key_was_down[256];
static int Dm_key_repeat_at[256];
static bool Dm_key_hit[256];   // pressed this frame, or auto-repeated
static bool Dm_key_edge[256];  // pressed this frame

static bool dm_has_focus()
{
    DWORD pid = 0;
    const HWND fg = GetForegroundWindow();
    if (fg != nullptr)
    {
        GetWindowThreadProcessId(fg, &pid);
    }
    return pid == GetCurrentProcessId();
}

static bool dm_down(int vk)
{
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

static void dm_poll_keys(bool focused)
{
    const int now = timer_get(TIMER_MILLISECONDS);
    for (int vk = 1; vk < 256; vk++)
    {
        const bool down = focused && dm_down(vk);
        bool hit = false;
        if (down && !Dm_key_was_down[vk])
        {
            hit = true;
            Dm_key_repeat_at[vk] = now + 380;
        }
        else if (down && now >= Dm_key_repeat_at[vk])
        {
            hit = true;
            Dm_key_repeat_at[vk] = now + 45;
        }
        Dm_key_edge[vk] = down && !Dm_key_was_down[vk];
        Dm_key_hit[vk] = hit;
        Dm_key_was_down[vk] = down;
    }
}

// The character a key press types (0: none).
static char dm_key_char(int vk, bool shift)
{
    if (vk >= 'A' && vk <= 'Z')
    {
        return shift ? (char)vk : (char)(vk - 'A' + 'a');
    }
    if (vk >= '0' && vk <= '9')
    {
        return shift ? 0 : (char)vk;
    }
    if (vk >= 0x60 && vk <= 0x69) // numpad digits
    {
        return (char)('0' + vk - 0x60);
    }
    switch (vk)
    {
    case 0x20: return ' ';
    case 0xBD: return shift ? '_' : '-'; // VK_OEM_MINUS
    case 0x6D: return '-';               // VK_SUBTRACT
    case 0xBE: return '.';               // VK_OEM_PERIOD
    case 0x6E: return '.';               // VK_DECIMAL
    case 0xBC: return ',';               // VK_OEM_COMMA
    case 0xDE: return shift ? '"' : '\''; // VK_OEM_7
    case 0xBF: return shift ? '?' : '/'; // VK_OEM_2
    case 0xBB: return shift ? '+' : '='; // VK_OEM_PLUS
    case 0x6B: return '+';               // VK_ADD
    default: return 0;
    }
}

static bool dm_type_into(char* buf, size_t size)
{
    bool changed = false;
    const bool shift = dm_down(0x10);
    const bool ctrl = dm_down(0x11);
    if (Dm_key_hit[0x08]) // backspace
    {
        const size_t n = strlen(buf);
        if (ctrl)
        {
            buf[0] = '\0';
        }
        else if (n > 0)
        {
            buf[n - 1] = '\0';
        }
        changed = true;
    }
    if (ctrl)
    {
        return changed;
    }
    for (int vk = 0x20; vk < 0xE0; vk++)
    {
        if (!Dm_key_hit[vk])
        {
            continue;
        }
        const char c = dm_key_char(vk, shift);
        const size_t n = strlen(buf);
        if (c != 0 && n + 1 < size)
        {
            buf[n] = c;
            buf[n + 1] = '\0';
            changed = true;
        }
    }
    return changed;
}

// ---------------------------------------------------------------------------------------------------------------
// The open/close key: F1, or right shift pressed and released with no other key in between (right shift is also a
// shift for typing).

static bool Dm_rshift_alone;

static bool dm_poll_toggle(bool focused)
{
    if (!focused)
    {
        Dm_rshift_alone = false;
        return false;
    }
    bool toggle = Dm_key_edge[0x70]; // F1
    const bool rshift = dm_down(0xA1);
    static bool rshift_was = false;
    if (rshift && !rshift_was)
    {
        Dm_rshift_alone = true;
    }
    if (rshift)
    {
        for (int vk = 0x08; vk < 256; vk++)
        {
            if (vk == 0x10 || vk == 0xA0 || vk == 0xA1)
            {
                continue;
            }
            if (Dm_key_was_down[vk])
            {
                Dm_rshift_alone = false;
                break;
            }
        }
    }
    if (!rshift && rshift_was && Dm_rshift_alone)
    {
        toggle = true;
    }
    if (!rshift)
    {
        Dm_rshift_alone = false;
    }
    rshift_was = rshift;
    return toggle;
}

// ---------------------------------------------------------------------------------------------------------------
// The mouse: the cursor in screen pixels, and the clickable places the last drawn frame registered (the draw code
// adds them as it draws; input reads the previous frame's, the last added on top).

enum dm_hit_kind
{
    DM_HIT_BLOCK,        // the panel or the dialog: takes the click, does nothing
    DM_HIT_MODAL,        // around the dialog: cancels it
    DM_HIT_TAB,          // index: the tab
    DM_HIT_ROW,          // tab, index: a row of the page or list
    DM_HIT_DEC,          // tab, index: the row's "<"
    DM_HIT_INC,          // tab, index: the row's ">"
    DM_HIT_EDITVAL,      // tab, index: a GLOBALS number, to type a new one
    DM_HIT_CALL,         // tab, index: the row's RUN / CALL button
    DM_HIT_USAGE,        // tab, index: the console row's "?" button
    DM_HIT_FUNC_SWITCH,  // tab, index: a FUNCTIONS row's ON/OFF switch (one bool argument)
    DM_HIT_SCROLL,       // tab: the scroll bar (visible, total)
    DM_HIT_CLOSE,
    DM_HIT_FILTER_CLEAR,
    DM_HIT_LOG_CLEAR,
    DM_HIT_EDIT_OK,
    DM_HIT_EDIT_CANCEL,
};

struct dm_hit
{
    int x, y, w, h;
    dm_hit_kind kind;
    int tab;
    int index;
    int visible;
    int total;
};

static const int DM_MAX_HITS = 512;
static dm_hit Dm_hits[DM_MAX_HITS];
static int Dm_num_hits;
static int Dm_mx = -10000;
static int Dm_my = -10000;
static bool Dm_mouse_valid;
static bool Dm_mouse_moved;
static bool Dm_hover_pending;   // the wheel scrolled: select the row under the cursor once it is drawn there
static int Dm_drag_tab = -1;    // the tab whose scroll bar is dragged
static int Dm_last_click_ms;
static int Dm_last_click_tab = -1;
static int Dm_last_click_index = -1;
static int Dm_wheel_rest;
static bool Dm_free_scroll[DM_NUM_TABS]; // the wheel or the bar moved the list: it no longer follows the selection

static void dm_add_hit(int x, int y, int w, int h, dm_hit_kind kind, int tab = -1, int index = -1, int visible = 0, int total = 0)
{
    if (Dm_num_hits >= DM_MAX_HITS || w <= 0 || h <= 0)
    {
        return;
    }
    dm_hit& e = Dm_hits[Dm_num_hits++];
    e.x = x;
    e.y = y;
    e.w = w;
    e.h = h;
    e.kind = kind;
    e.tab = tab;
    e.index = index;
    e.visible = visible;
    e.total = total;
}

static bool dm_mouse_in(int x, int y, int w, int h)
{
    return Dm_mouse_valid && Dm_mx >= x && Dm_mx < x + w && Dm_my >= y && Dm_my < y + h;
}

static const dm_hit* dm_hit_at()
{
    for (int i = Dm_num_hits - 1; i >= 0; i--)
    {
        const dm_hit& e = Dm_hits[i];
        if (dm_mouse_in(e.x, e.y, e.w, e.h))
        {
            return &e;
        }
    }
    return nullptr;
}

// The cursor in the game window's client area, scaled to the render size (sw x sh).
static void dm_update_mouse(bool focused, int sw, int sh)
{
    POINT p;
    RECT rc;
    const HWND fg = GetForegroundWindow();
    if (!focused || fg == nullptr || !GetCursorPos(&p) || !ScreenToClient(fg, &p) || !GetClientRect(fg, &rc) || rc.right <= 0 || rc.bottom <= 0)
    {
        Dm_mouse_valid = false;
        Dm_mouse_moved = false;
        return;
    }
    const int x = (int)((long long)p.x * sw / rc.right);
    const int y = (int)((long long)p.y * sh / rc.bottom);
    Dm_mouse_moved = Dm_mouse_valid && (x != Dm_mx || y != Dm_my);
    Dm_mx = x;
    Dm_my = y;
    Dm_mouse_valid = true;
}

static int dm_thumb_h(int h, int visible, int total)
{
    const int th = total > 0 ? h * visible / total : h;
    return th < 20 ? 20 : th;
}

static int dm_scroll_from_mouse(const dm_hit& bar)
{
    const int th = dm_thumb_h(bar.h, bar.visible, bar.total);
    const int range = bar.h - th;
    if (range <= 0 || bar.total <= bar.visible)
    {
        return 0;
    }
    int first = (Dm_my - bar.y - th / 2) * (bar.total - bar.visible) / range;
    first = first < 0 ? 0 : first;
    return first > bar.total - bar.visible ? bar.total - bar.visible : first;
}

static void dm_scroll_by(int tab, int delta)
{
    Dm_free_scroll[tab] = true;
    Dm_scroll[tab] += delta;
    if (Dm_scroll[tab] < 0)
    {
        Dm_scroll[tab] = 0;
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Input on the open menu

static int dm_tab_count(int tab)
{
    switch (tab)
    {
    case DM_TAB_MAIN: return Dm_page_count[0];
    case DM_TAB_RENDER: return Dm_page_count[1];
    case DM_TAB_LOG: return Dm_log_count;
    default: dm_rebuild_list(tab); return Dm_list_count[tab];
    }
}

static bool dm_selectable(int tab, int i)
{
    if (tab == DM_TAB_MAIN || tab == DM_TAB_RENDER)
    {
        const dm_row_kind k = Dm_page_rows[tab == DM_TAB_MAIN ? 0 : 1][i]->kind;
        return k != DM_ROW_HEADER && k != DM_ROW_NOTE;
    }
    return true;
}

static void dm_move(int tab, int delta)
{
    Dm_free_scroll[tab] = false;
    const int n = dm_tab_count(tab);
    if (n <= 0)
    {
        Dm_sel[tab] = 0;
        return;
    }
    int s = Dm_sel[tab] + delta;
    if (s < 0)
    {
        s = 0;
    }
    if (s >= n)
    {
        s = n - 1;
    }
    // Skip headers in the direction of travel (then the other way at an end).
    const int step = delta < 0 ? -1 : 1;
    int t = s;
    while (t >= 0 && t < n && !dm_selectable(tab, t))
    {
        t += step;
    }
    if (t < 0 || t >= n)
    {
        t = s;
        while (t >= 0 && t < n && !dm_selectable(tab, t))
        {
            t -= step;
        }
    }
    if (t >= 0 && t < n)
    {
        Dm_sel[tab] = t;
    }
}

static void dm_format_var(const debug_menu_var_entry& v, char* out, size_t n)
{
    switch (v.type)
    {
    case 'b': snprintf(out, n, "%s", *(bool*)v.addr ? "true" : "false"); break;
    case 'i': snprintf(out, n, "%d", *(int*)v.addr); break;
    case 'u': snprintf(out, n, "%u", *(unsigned int*)v.addr); break;
    case 'f': snprintf(out, n, "%g", *(float*)v.addr); break;
    case 't':
    {
        const timestamp* t = (const timestamp*)v.addr;
        if (!t->valid())
        {
            snprintf(out, n, "off");
        }
        else if (t->elapsed())
        {
            snprintf(out, n, "ready");
        }
        else
        {
            snprintf(out, n, "%.1f s", (double)t->time_until() / 1000.0);
        }
        break;
    }
    default: out[0] = '\0'; break;
    }
}

// A timestamp's time left in ms (0 when ready or off).
static int dm_time_left(const debug_menu_var_entry& v)
{
    const timestamp* t = (const timestamp*)v.addr;
    return t->valid() && !t->elapsed() ? t->time_until() : 0;
}

static void dm_step_var(const debug_menu_var_entry& v, int dir, bool big)
{
    switch (v.type)
    {
    case 'b': *(bool*)v.addr = !*(bool*)v.addr; break;
    case 'i': *(int*)v.addr += dir * (big ? 10 : 1); break;
    case 'u': *(unsigned int*)v.addr += (unsigned int)(dir * (big ? 10 : 1)); break;
    case 'f': *(float*)v.addr += (float)dir * (big ? 1.0f : 0.1f); break;
    case 't':
    {
        const int left = dm_time_left(v) + dir * (big ? 10000 : 1000);
        ((timestamp*)v.addr)->set(left > 0 ? left : 0);
        break;
    }
    default: break;
    }
    char value[64];
    dm_format_var(v, value, sizeof(value));
    GAME_TRACE("debug", "debug menu: %s = %s", v.name, value);
}

static void dm_set_var_text(const debug_menu_var_entry& v, const char* text)
{
    char* end = nullptr;
    switch (v.type)
    {
    case 'b':
    {
        dm_u64 x = 0;
        if (!dm_parse_int(text, &x))
        {
            dm_log("%s: '%s' is not true/false/1/0", v.name, text);
            return;
        }
        *(bool*)v.addr = x != 0;
        break;
    }
    case 'i':
    case 'u':
    {
        dm_u64 x = 0;
        if (!dm_parse_int(text, &x))
        {
            dm_log("%s: '%s' is not a number", v.name, text);
            return;
        }
        if (v.type == 'i')
        {
            *(int*)v.addr = (int)x;
        }
        else
        {
            *(unsigned int*)v.addr = (unsigned int)x;
        }
        break;
    }
    case 'f':
    {
        const float x = strtof(text, &end);
        if (end == text || *end != '\0')
        {
            dm_log("%s: '%s' is not a number", v.name, text);
            return;
        }
        *(float*)v.addr = x;
        break;
    }
    case 't':
    {
        const float x = strtof(text, &end); // seconds left; 0 = ready now
        if (end == text || (*end != '\0' && *end != ' ' && *end != 's'))
        {
            dm_log("%s: '%s' is not a number of seconds", v.name, text);
            return;
        }
        ((timestamp*)v.addr)->set(x > 0.0f ? (int)(x * 1000.0f) : 0);
        break;
    }
    default:
        return;
    }
    char value[64];
    dm_format_var(v, value, sizeof(value));
    dm_log("%s = %s", v.name, value);
    GAME_TRACE("debug", "debug menu: %s = %s", v.name, value);
}

static void dm_edit_commit()
{
    if (Dm_edit == DM_EDIT_CALL)
    {
        dm_queue_call(Dm_edit_index, Dm_edit_buf, false);
    }
    else if (Dm_edit == DM_EDIT_VALUE)
    {
        dm_set_var_text(Debug_menu_vars[Dm_edit_index], Dm_edit_buf);
    }
    Dm_edit = DM_EDIT_NONE;
}

static void dm_input_edit()
{
    if (Dm_key_hit[0x1B]) // escape
    {
        Dm_edit = DM_EDIT_NONE;
        return;
    }
    if (Dm_key_hit[0x0D]) // enter
    {
        dm_edit_commit();
        return;
    }
    dm_type_into(Dm_edit_buf, sizeof(Dm_edit_buf));
}

static void dm_start_call(int func_index)
{
    const debug_menu_func_entry& e = Debug_menu_funcs[func_index];
    if (strlen(e.sig) == 1 && !dm_is_console_func(e))
    {
        dm_queue_call(func_index, "", false); // nothing to ask
        return;
    }
    Dm_edit = DM_EDIT_CALL;
    Dm_edit_index = func_index;
    Dm_edit_buf[0] = '\0';
}

static void dm_edit_var(int vi)
{
    Dm_edit = DM_EDIT_VALUE;
    Dm_edit_index = vi;
    if (Debug_menu_vars[vi].type == 't')
    {
        snprintf(Dm_edit_buf, sizeof(Dm_edit_buf), "%g", (double)dm_time_left(Debug_menu_vars[vi]) / 1000.0); // seconds
    }
    else
    {
        dm_format_var(Debug_menu_vars[vi], Dm_edit_buf, sizeof(Dm_edit_buf));
    }
}

// Clicks, the wheel and the scroll bar. Rows are picked by moving the mouse over them; a click changes a MAIN/RENDER
// row (right click steps a choice back), a GLOBALS bool or step; calls need a double click or the row's button.
static void dm_input_mouse()
{
    const int wheel = (int)InterlockedExchange((volatile LONG*)&Mouse_menu_wheel, 0);
    int notches = 0;
    if (wheel != 0)
    {
        // Wheel units: 120 a notch (finer wheels and pads add up); an unexpected small unit counts a notch per event.
        Dm_wheel_rest += wheel;
        notches = Dm_wheel_rest / 120;
        Dm_wheel_rest -= notches * 120;
        if (notches == 0 && (wheel > 0 ? wheel : -wheel) < 20)
        {
            notches = wheel > 0 ? 1 : -1;
            Dm_wheel_rest = 0;
        }
    }
    const bool lpress = Dm_key_edge[0x01];
    const bool rpress = Dm_key_edge[0x02];
    const bool lheld = Dm_key_was_down[0x01];
    const bool shift = dm_down(0x10);
    const dm_hit* h = dm_hit_at();
    if (Dm_edit != DM_EDIT_NONE)
    {
        Dm_drag_tab = -1;
        if (lpress && h != nullptr)
        {
            if (h->kind == DM_HIT_EDIT_OK)
            {
                dm_edit_commit();
            }
            else if (h->kind == DM_HIT_EDIT_CANCEL || h->kind == DM_HIT_MODAL)
            {
                Dm_edit = DM_EDIT_NONE;
            }
        }
        return;
    }
    const int tab = Dm_tab;
    if (Dm_drag_tab >= 0)
    {
        if (!lheld || Dm_drag_tab != tab)
        {
            Dm_drag_tab = -1;
        }
        else
        {
            for (int i = 0; i < Dm_num_hits; i++)
            {
                if (Dm_hits[i].kind == DM_HIT_SCROLL && Dm_hits[i].tab == tab)
                {
                    Dm_scroll[tab] = dm_scroll_from_mouse(Dm_hits[i]);
                    Dm_free_scroll[tab] = true;
                    break;
                }
            }
        }
        return;
    }
    const bool row_like = h != nullptr && h->tab == tab && h->index >= 0 &&
        (h->kind == DM_HIT_ROW || h->kind == DM_HIT_DEC || h->kind == DM_HIT_INC || h->kind == DM_HIT_EDITVAL || h->kind == DM_HIT_CALL || h->kind == DM_HIT_USAGE ||
         h->kind == DM_HIT_FUNC_SWITCH);
    if ((Dm_mouse_moved || Dm_hover_pending) && row_like && tab != DM_TAB_LOG && h->index < dm_tab_count(tab) && dm_selectable(tab, h->index))
    {
        Dm_sel[tab] = h->index;
    }
    Dm_hover_pending = false;
    if (notches != 0 && h != nullptr)
    {
        dm_scroll_by(tab, -notches * 3);
        Dm_hover_pending = true;
    }
    if (h == nullptr || (!lpress && !rpress))
    {
        return;
    }
    const int now = timer_get(TIMER_MILLISECONDS);
    bool dbl = false;
    if (lpress && h->kind == DM_HIT_ROW)
    {
        dbl = Dm_last_click_tab == tab && Dm_last_click_index == h->index && now - Dm_last_click_ms < 400;
        Dm_last_click_ms = now;
        Dm_last_click_tab = tab;
        Dm_last_click_index = dbl ? -1 : h->index; // a third click starts over
    }
    const bool page_tab = tab == DM_TAB_MAIN || tab == DM_TAB_RENDER;
    const int page = tab == DM_TAB_MAIN ? 0 : 1;
    const bool in_list = row_like && !page_tab && tab != DM_TAB_LOG && h->index < Dm_list_count[tab];
    switch (h->kind)
    {
    case DM_HIT_TAB:
        if (lpress)
        {
            Dm_tab = h->index;
        }
        break;
    case DM_HIT_CLOSE:
        if (lpress)
        {
            dm_close_menu();
        }
        break;
    case DM_HIT_FILTER_CLEAR:
        if (lpress)
        {
            Dm_filter[tab][0] = '\0';
            dm_rebuild_list(tab);
            Dm_sel[tab] = 0;
            Dm_scroll[tab] = 0;
        }
        break;
    case DM_HIT_LOG_CLEAR:
        if (lpress)
        {
            Dm_log_count = 0;
            Dm_sel[DM_TAB_LOG] = 0;
            Dm_scroll[DM_TAB_LOG] = 0;
            Dm_free_scroll[DM_TAB_LOG] = false;
        }
        break;
    case DM_HIT_SCROLL:
        if (lpress && h->tab == tab)
        {
            Dm_drag_tab = tab;
            Dm_scroll[tab] = dm_scroll_from_mouse(*h);
            Dm_free_scroll[tab] = true;
        }
        break;
    case DM_HIT_DEC:
    case DM_HIT_INC:
    {
        const int dir = h->kind == DM_HIT_DEC ? -1 : 1;
        if (!lpress || h->tab != tab)
        {
            break;
        }
        if (page_tab && h->index < Dm_page_count[page])
        {
            dm_row_activate(page, h->index, dir);
        }
        else if (tab == DM_TAB_GLOBALS && in_list)
        {
            dm_step_var(Debug_menu_vars[Dm_list[tab][h->index]], dir, shift);
        }
        break;
    }
    case DM_HIT_EDITVAL:
        if (lpress && in_list && tab == DM_TAB_GLOBALS)
        {
            dm_edit_var(Dm_list[tab][h->index]);
        }
        break;
    case DM_HIT_CALL:
        if (lpress && page_tab && h->tab == tab && h->index < Dm_page_count[page])
        {
            dm_row_activate(page, h->index, 0);
        }
        else if (lpress && in_list)
        {
            dm_start_call(Dm_list[tab][h->index]);
        }
        break;
    case DM_HIT_USAGE:
        if (lpress && in_list)
        {
            dm_queue_call(Dm_list[tab][h->index], "", true);
        }
        break;
    case DM_HIT_FUNC_SWITCH:
        if (lpress && in_list)
        {
            dm_func_toggle(Dm_list[tab][h->index], -1);
        }
        break;
    case DM_HIT_ROW:
        if (h->tab != tab)
        {
            break;
        }
        if (page_tab)
        {
            if (h->index < Dm_page_count[page] && dm_selectable(tab, h->index) && Dm_page_rows[page][h->index]->kind != DM_ROW_ACTION)
            {
                dm_row_activate(page, h->index, lpress ? 0 : -1); // right click: a choice steps back
            }
        }
        else if (in_list && tab == DM_TAB_GLOBALS)
        {
            const int vi = Dm_list[tab][h->index];
            if (lpress && Debug_menu_vars[vi].type == 'b')
            {
                dm_step_var(Debug_menu_vars[vi], 1, false);
            }
            else if (dbl)
            {
                dm_edit_var(vi);
            }
        }
        else if (in_list)
        {
            const int fi = Dm_list[tab][h->index];
            if (dbl)
            {
                dm_start_call(fi);
            }
            else if (rpress && dm_is_console_func(Debug_menu_funcs[fi]))
            {
                dm_queue_call(fi, "", true);
            }
        }
        break;
    default:
        break;
    }
}

static void dm_input_open()
{
    dm_input_mouse();
    if (!Dm_open)
    {
        return; // the close button
    }
    if (Dm_edit != DM_EDIT_NONE)
    {
        dm_input_edit();
        return;
    }
    const bool shift = dm_down(0x10);
    int& tab = Dm_tab;
    if (Dm_key_hit[0x09]) // tab
    {
        tab = (tab + (shift ? DM_NUM_TABS - 1 : 1)) % DM_NUM_TABS;
        return;
    }
    if (Dm_key_hit[0x1B]) // escape
    {
        dm_close_menu();
        return;
    }
    const int n = dm_tab_count(tab);
    if (Dm_key_hit[0x26]) dm_move(tab, -1);        // up
    if (Dm_key_hit[0x28]) dm_move(tab, 1);         // down
    if (Dm_key_hit[0x21]) dm_move(tab, -15);       // page up
    if (Dm_key_hit[0x22]) dm_move(tab, 15);        // page down
    if (Dm_key_hit[0x24]) dm_move(tab, -1000000);  // home
    if (Dm_key_hit[0x23]) dm_move(tab, 1000000);   // end
    const bool left = Dm_key_hit[0x25] != 0;
    const bool right = Dm_key_hit[0x27] != 0;
    const bool enter = Dm_key_hit[0x0D] != 0;
    const int sel = Dm_sel[tab];
    switch (tab)
    {
    case DM_TAB_MAIN:
    case DM_TAB_RENDER:
    {
        const int page = tab == DM_TAB_MAIN ? 0 : 1;
        if (sel < n && dm_selectable(tab, sel) && (enter || left || right))
        {
            dm_row_activate(page, sel, enter ? 0 : (left ? -1 : 1));
        }
        break;
    }
    case DM_TAB_CONSOLE:
    case DM_TAB_FUNCS:
        if (dm_type_into(Dm_filter[tab], sizeof(Dm_filter[tab])))
        {
            dm_rebuild_list(tab);
            Dm_sel[tab] = 0;
            Dm_scroll[tab] = 0;
        }
        if (sel < Dm_list_count[tab])
        {
            const int fi = Dm_list[tab][sel];
            if (tab == DM_TAB_FUNCS && dm_func_has_switch(fi) && (enter || left || right))
            {
                dm_func_toggle(fi, enter ? -1 : (right ? 1 : 0));
            }
            else if (enter)
            {
                dm_start_call(fi);
            }
            else if (Dm_key_hit[0x71] && dm_is_console_func(Debug_menu_funcs[fi])) // F2: usage
            {
                dm_queue_call(fi, "", true);
            }
        }
        break;
    case DM_TAB_GLOBALS:
        if (dm_type_into(Dm_filter[tab], sizeof(Dm_filter[tab])))
        {
            dm_rebuild_list(tab);
            Dm_sel[tab] = 0;
            Dm_scroll[tab] = 0;
        }
        if (sel < Dm_list_count[tab])
        {
            const int vi = Dm_list[tab][sel];
            const debug_menu_var_entry& v = Debug_menu_vars[vi];
            if (left || right)
            {
                dm_step_var(v, left ? -1 : 1, shift);
            }
            else if (enter)
            {
                if (v.type == 'b')
                {
                    dm_step_var(v, 1, false);
                }
                else
                {
                    dm_edit_var(vi);
                }
            }
        }
        break;
    case DM_TAB_LOG:
        if (Dm_key_hit[0x2E]) // delete: clear
        {
            Dm_log_count = 0;
            Dm_sel[tab] = 0;
        }
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Drawing. Everything is gr_rect (rounded shapes are drawn a pixel row at a time: gr_circle is only an outline, rl_draw::circle's line list)
// and gr_string_scale (the default font is large; the menu draws it at Dm_scale).

static bool Dm_fonts_measured;
static const float Dm_scale = 0.5f;       // body text
static const float Dm_title_scale = 0.45f; // the title (the header font)
static int Dm_line_h = 12;                 // body text height at Dm_scale
static int Dm_title_line_h = 16;
static float Dm_knob[2][64];               // MAIN/RENDER switch knobs, 0 off .. 1 on (animated)
static int Dm_last_draw_ms;
static float Dm_dt;                        // seconds since the last drawn frame (capped)

enum dm_text_style
{
    DM_BODY,
    DM_TITLE,
};

static void dm_color(int r, int g, int b, int a)
{
    gr_set_color(r, g, b, a);
}

static void dm_accent(int a)
{
    dm_color(255, 140, 40, a);
}

static void dm_rect(int x, int y, int w, int h)
{
    if (w > 0 && h > 0)
    {
        gr_rect(x, y, w, h, GM_FILTER);
    }
}

// A filled rectangle with round corners of radius r, one pixel row at a time at the corners.
static void dm_rrect(int x, int y, int w, int h, int r)
{
    if (w <= 0 || h <= 0)
    {
        return;
    }
    if (r > h / 2)
    {
        r = h / 2;
    }
    if (r > w / 2)
    {
        r = w / 2;
    }
    if (r <= 1)
    {
        dm_rect(x, y, w, h);
        return;
    }
    for (int i = 0; i < r; i++)
    {
        const float dy = (float)r - (float)i - 0.5f;
        const int inset = r - (int)(sqrtf((float)(r * r) - dy * dy) + 0.5f);
        dm_rect(x + inset, y + i, w - 2 * inset, 1);
        dm_rect(x + inset, y + h - 1 - i, w - 2 * inset, 1);
    }
    dm_rect(x, y + r, w, h - 2 * r);
}

static void dm_disc(int cx, int cy, int r)
{
    dm_rrect(cx - r, cy - r, r * 2, r * 2, r);
}

// A vertical fade from alpha a0 at the top to a1 at the bottom.
static void dm_vfade(int x, int y, int w, int h, int r, int g, int b, int a0, int a1)
{
    const int bands = h < 24 ? h : 24;
    for (int i = 0; i < bands; i++)
    {
        const int y0 = y + h * i / bands;
        const int y1 = y + h * (i + 1) / bands;
        dm_color(r, g, b, a0 + (a1 - a0) * i / (bands > 1 ? bands - 1 : 1));
        dm_rect(x, y0, w, y1 - y0);
    }
}

static float dm_text_scale(int style)
{
    return style == DM_TITLE ? Dm_title_scale : Dm_scale;
}

// Read each frame: the interface's fonts are made again when it reloads them (font_masq_remove_all).
static int dm_text_font(int style)
{
    return style == DM_TITLE ? Header_font : General_font;
}

static void dm_text(int x, int y, const char* s, int style = DM_BODY)
{
    gr_string_scale(x, y, s, dm_text_scale(style), dm_text_font(style), GM_FILTER);
}

static int dm_text_w(const char* s, int style = DM_BODY)
{
    int w = 0, h = 0;
    gr_get_string_size(w, h, s, -1, dm_text_font(style));
    return (int)((float)w * dm_text_scale(style) + 0.5f);
}

// Text cut to max_w pixels with "..." at the end.
static void dm_text_clip(int x, int y, const char* s, int max_w, int style = DM_BODY)
{
    if (max_w <= 0)
    {
        return;
    }
    if (dm_text_w(s, style) <= max_w)
    {
        dm_text(x, y, s, style);
        return;
    }
    char buf[256];
    int n = (int)strlen(s);
    if (n > 250)
    {
        n = 250;
    }
    // Halve toward the fit, then step: long names in long lists.
    int lo = 0, hi = n;
    while (lo < hi)
    {
        const int mid = (lo + hi + 1) / 2;
        memcpy(buf, s, mid);
        strcpy(buf + mid, "...");
        if (dm_text_w(buf, style) <= max_w)
        {
            lo = mid;
        }
        else
        {
            hi = mid - 1;
        }
    }
    memcpy(buf, s, lo);
    strcpy(buf + lo, "...");
    dm_text(x, y, buf, style);
}

// A pill switch; t is the knob's place, 0 off .. 1 on.
static int dm_switch_w(int h)
{
    return h * 2 - h / 4;
}

static void dm_switch(int x, int y, int h, float t, bool hot)
{
    const int w = dm_switch_w(h);
    const int off_r = 58, off_g = 62, off_b = 74;
    const int r = off_r + (int)((255 - off_r) * t);
    const int g = off_g + (int)((140 - off_g) * t);
    const int b = off_b + (int)((40 - off_b) * t);
    dm_color(r, g, b, hot || t > 0.5f ? 255 : 225);
    dm_rrect(x, y, w, h, h / 2);
    const int kr = h / 2 - 2 > 2 ? h / 2 - 2 : 2;
    const int kx = x + h / 2 + (int)((float)(w - h) * t);
    dm_color(0, 0, 0, 60);
    dm_disc(kx, y + h / 2 + 1, kr);
    dm_color(248, 248, 252, 255);
    dm_disc(kx, y + h / 2, kr);
}

// A small rounded button with centred text; returns its width.
static int dm_button(int x, int y, int h, const char* text, bool hot, bool primary)
{
    const int w = dm_text_w(text) + Dm_line_h;
    if (primary)
    {
        dm_accent(hot ? 255 : 210);
    }
    else
    {
        dm_color(255, 255, 255, hot ? 46 : 20);
    }
    dm_rrect(x, y, w, h, h / 3);
    if (primary)
    {
        dm_color(20, 18, 16, 255);
    }
    else
    {
        dm_color(225, 228, 236, 255);
    }
    dm_text(x + Dm_line_h / 2, y + (h - Dm_line_h) / 2, text);
    return w;
}

static void dm_scrollbar(int tab, int x, int y, int h, int first, int visible, int total)
{
    if (total <= visible || total <= 0)
    {
        return;
    }
    const int w = 6;
    const bool hot = dm_mouse_in(x - 4, y, w + 8, h) || Dm_drag_tab == tab;
    dm_color(255, 255, 255, 14);
    dm_rrect(x, y, w, h, w / 2);
    const int th = dm_thumb_h(h, visible, total);
    const int ty = y + (h - th) * first / (total - visible);
    dm_accent(hot ? 255 : 170);
    dm_rrect(x, ty, w, th, w / 2);
    dm_add_hit(x - 4, y, w + 8, h, DM_HIT_SCROLL, tab, -1, visible, total);
}

// Keeps the selection visible, unless the wheel or the scroll bar moved the list.
static int dm_scroll_for(int tab, int visible, int total)
{
    int& first = Dm_scroll[tab];
    if (!Dm_free_scroll[tab])
    {
        const int sel = Dm_sel[tab];
        if (sel < first)
        {
            first = sel;
        }
        if (sel >= first + visible)
        {
            first = sel - visible + 1;
        }
    }
    if (first > total - visible)
    {
        first = total - visible;
    }
    if (first < 0)
    {
        first = 0;
    }
    return first;
}

static void dm_draw_row_back(int x, int y, int w, int h, bool selected, bool hot, bool odd)
{
    if (selected)
    {
        dm_accent(hot ? 58 : 44);
        dm_rrect(x, y, w, h, 4);
        dm_accent(255);
        dm_rrect(x, y + 3, 3, h - 6, 1);
    }
    else if (hot)
    {
        dm_color(255, 255, 255, 16);
        dm_rrect(x, y, w, h, 4);
    }
    else if (odd)
    {
        dm_color(255, 255, 255, 5);
        dm_rect(x, y, w, h);
    }
}

static void dm_label_color(bool selected)
{
    if (selected)
    {
        dm_color(255, 255, 255, 255);
    }
    else
    {
        dm_color(206, 209, 218, 255);
    }
}

// "<  value  >" with the arrows as small buttons (hits DEC/INC); value_w is the value column's width.
static void dm_draw_stepper(int tab, int index, int right, int y, int h, const char* value, int value_w, bool row_hot)
{
    const int bs = Dm_line_h + 2;
    const int by = y + (h - bs) / 2;
    const int inc_x = right - bs;
    const int val_x = inc_x - 6 - value_w;
    const int dec_x = val_x - 6 - bs;
    const bool dec_hot = dm_mouse_in(dec_x, by, bs, bs);
    const bool inc_hot = dm_mouse_in(inc_x, by, bs, bs);
    dm_color(255, 255, 255, dec_hot ? 60 : row_hot ? 26 : 12);
    dm_rrect(dec_x, by, bs, bs, 3);
    dm_color(255, 255, 255, inc_hot ? 60 : row_hot ? 26 : 12);
    dm_rrect(inc_x, by, bs, bs, 3);
    dm_accent(255);
    dm_text(dec_x + (bs - dm_text_w("<")) / 2, by + (bs - Dm_line_h) / 2, "<");
    dm_text(inc_x + (bs - dm_text_w(">")) / 2, by + (bs - Dm_line_h) / 2, ">");
    dm_color(255, 200, 140, 255);
    const int tw = dm_text_w(value);
    dm_text_clip(val_x + (value_w - tw > 0 ? (value_w - tw) / 2 : 0), y + (h - Dm_line_h) / 2, value, value_w);
    dm_add_hit(dec_x, by, bs, bs, DM_HIT_DEC, tab, index);
    dm_add_hit(inc_x, by, bs, bs, DM_HIT_INC, tab, index);
}

static void dm_draw_page_rows(int page, int x, int y, int w, int h, const char** hint_out)
{
    const int tab = page == 0 ? DM_TAB_MAIN : DM_TAB_RENDER;
    const int row_h = Dm_line_h + 12;
    const int total = Dm_page_count[page];
    const int visible = h / row_h;
    const int first = dm_scroll_for(tab, visible, total);
    const int row_w = w - 16;
    for (int i = first; i < total && i < first + visible; i++)
    {
        const dm_row& r = *Dm_page_rows[page][i];
        const int ry = y + (i - first) * row_h;
        const bool selected = i == Dm_sel[tab];
        if (r.kind == DM_ROW_NOTE)
        {
            dm_color(150, 154, 166, 255);
            dm_text_clip(x + 18, ry + (row_h - Dm_line_h) / 2, r.hint, row_w - 30);
            continue;
        }
        if (r.kind == DM_ROW_HEADER)
        {
            dm_accent(255);
            const int ty = ry + row_h - Dm_line_h - 3;
            dm_text(x + 10, ty, r.label);
            const int lw = dm_text_w(r.label);
            dm_accent(60);
            dm_rect(x + 10 + lw + 10, ty + Dm_line_h / 2, row_w - lw - 30, 1);
            continue;
        }
        const bool hot = dm_mouse_in(x, ry, row_w, row_h) && Dm_edit == DM_EDIT_NONE;
        dm_draw_row_back(x, ry + 1, row_w, row_h - 2, selected, hot, false);
        dm_add_hit(x, ry, row_w, row_h, DM_HIT_ROW, tab, i);
        if (selected)
        {
            *hint_out = r.hint;
        }
        dm_label_color(selected);
        const int ty = ry + (row_h - Dm_line_h) / 2;
        dm_text(x + 18, ty, r.label);
        const int right = x + row_w - 12;
        if (r.kind == DM_ROW_TOGGLE)
        {
            float& k = Dm_knob[page][i];
            const float target = dm_row_get(page, i) ? 1.0f : 0.0f;
            const float step = Dm_dt * 9.0f;
            k = k < target ? (k + step > target ? target : k + step) : (k - step < target ? target : k - step);
            const int sh = Dm_line_h + 2;
            dm_switch(right - dm_switch_w(sh), ry + (row_h - sh) / 2, sh, k, hot || selected);
        }
        else if (r.kind == DM_ROW_CHOICE)
        {
            int value_w = 0;
            for (int c = 0; c < r.num_choices; c++)
            {
                const int cw = dm_text_w(r.choice_name(c));
                value_w = cw > value_w ? cw : value_w;
            }
            dm_draw_stepper(tab, i, right, ry, row_h, r.choice_name(r.get_choice()), value_w + Dm_line_h / 2, hot || selected);
        }
        else if (r.kind == DM_ROW_ACTION)
        {
            const int bh = Dm_line_h + 6;
            const int bw = dm_text_w("RUN") + Dm_line_h;
            const int bx = right - bw;
            const int by = ry + (row_h - bh) / 2;
            dm_button(bx, by, bh, "RUN", dm_mouse_in(bx, by, bw, bh), true);
            dm_add_hit(bx, by, bw, bh, DM_HIT_CALL, tab, i); // actions run from the button only, not a click on the row
        }
    }
    dm_scrollbar(tab, x + w - 8, y, visible * row_h, first, visible, total);
}

static void dm_sig_text(const debug_menu_func_entry& e, char* out, size_t n)
{
    char args[96];
    args[0] = '\0';
    for (const char* p = e.sig + 1; *p != '\0'; p++)
    {
        const char* tn = *p == 'b' ? "bool" : *p == 'i' ? "int" : *p == 'u' ? "uint" : *p == 'f' ? "float" : "text";
        strncat(args, tn, sizeof(args) - strlen(args) - 1);
        if (p[1] != '\0')
        {
            strncat(args, ", ", sizeof(args) - strlen(args) - 1);
        }
    }
    const char r = e.sig[0];
    snprintf(out, n, "%s(%s)%s%s", e.name, args, r == 'v' ? "" : "  ->  ", r == 'v' ? "" : r == 'b' ? "bool" : r == 'i' ? "int" : r == 'u' ? "uint" : r == 'f' ? "float" : "text");
}

static void dm_draw_list(int tab, int x, int y, int w, int h)
{
    dm_rebuild_list(tab);
    dm_func_bool_init();
    const int row_h = Dm_line_h + 6;
    const int total = Dm_list_count[tab];
    const int visible = h / row_h;
    const int first = dm_scroll_for(tab, visible, total);
    const int row_w = w - 16;
    const int module_w = row_w / 4;
    for (int i = first; i < total && i < first + visible; i++)
    {
        const int ry = y + (i - first) * row_h;
        const bool selected = i == Dm_sel[tab];
        const bool hot = dm_mouse_in(x, ry, row_w, row_h) && Dm_edit == DM_EDIT_NONE;
        dm_draw_row_back(x, ry, row_w, row_h, selected, hot, (i & 1) != 0);
        dm_add_hit(x, ry, row_w, row_h, DM_HIT_ROW, tab, i);
        const int ty = ry + (row_h - Dm_line_h) / 2;
        const int right = x + row_w - 10;
        if (tab == DM_TAB_GLOBALS)
        {
            const debug_menu_var_entry& v = Debug_menu_vars[Dm_list[tab][i]];
            int used = 0;
            if (v.type == 'b')
            {
                const int sh = Dm_line_h;
                used = dm_switch_w(sh);
                dm_switch(right - used, ry + (row_h - sh) / 2, sh, *(bool*)v.addr ? 1.0f : 0.0f, hot || selected);
            }
            else
            {
                char value[64];
                dm_format_var(v, value, sizeof(value));
                const int vw = Dm_line_h * 7;
                used = vw + (Dm_line_h + 2) * 2 + 12;
                dm_draw_stepper(tab, i, right, ry, row_h, value, vw, hot || selected);
                // The value itself: click to type one.
                const int val_x = right - (Dm_line_h + 2) - 6 - vw;
                dm_add_hit(val_x, ry, vw, row_h, DM_HIT_EDITVAL, tab, i);
            }
            dm_color(110, 115, 128, 255);
            const int mw = module_w < row_w - used - 200 ? module_w : 0;
            if (mw > 0)
            {
                dm_text_clip(right - used - 16 - mw, ty, v.module, mw);
            }
            dm_label_color(selected);
            dm_text_clip(x + 18, ty, v.name, row_w - 18 - used - mw - 40);
        }
        else
        {
            const debug_menu_func_entry& e = Debug_menu_funcs[Dm_list[tab][i]];
            char name_buf[256];
            const char* name = name_buf;
            if (tab == DM_TAB_CONSOLE)
            {
                name = dm_console_name(e.name);
            }
            else
            {
                dm_sig_text(e, name_buf, sizeof(name_buf));
            }
            int used = 0;
            const int fi = Dm_list[tab][i];
            if (tab == DM_TAB_FUNCS && dm_func_has_switch(fi))
            {
                // ON/OFF: half way while the state is not known (no getter, not called yet).
                const int sh = Dm_line_h;
                const int sw = dm_switch_w(sh);
                const int sx = right - sw;
                const signed char st = Dm_func_bool[fi];
                dm_switch(sx, ry + (row_h - sh) / 2, sh, st < 0 ? 0.5f : (float)st, hot || selected);
                dm_add_hit(sx - 4, ry, sw + 8, row_h, DM_HIT_FUNC_SWITCH, tab, i);
                used = sw + 12;
            }
            if (hot || selected)
            {
                // Buttons on the row under the cursor (and the selected one): call, and the console's usage.
                const int bh = row_h - 4;
                const char* call = tab == DM_TAB_CONSOLE ? "RUN" : "CALL";
                const int cw = dm_text_w(call) + Dm_line_h;
                const int cx = right - used - cw;
                dm_button(cx, ry + 2, bh, call, dm_mouse_in(cx, ry + 2, cw, bh), true);
                dm_add_hit(cx, ry + 2, cw, bh, DM_HIT_CALL, tab, i);
                used += cw + 8;
                if (tab == DM_TAB_CONSOLE)
                {
                    const int uw = dm_text_w("?") + Dm_line_h;
                    const int ux = cx - 6 - uw;
                    dm_button(ux, ry + 2, bh, "?", dm_mouse_in(ux, ry + 2, uw, bh), false);
                    dm_add_hit(ux, ry + 2, uw, bh, DM_HIT_USAGE, tab, i);
                    used += uw + 6;
                }
            }
            const int mw = module_w;
            dm_color(105, 110, 124, 255);
            const int mtw = dm_text_w(e.module);
            dm_text_clip(right - used - (mtw < mw ? mtw : mw), ty, e.module, mw);
            dm_label_color(selected);
            dm_text_clip(x + 18, ty, name, row_w - 18 - used - mw - 40);
        }
    }
    if (total == 0)
    {
        dm_color(150, 150, 160, 255);
        dm_text(x + 18, y + 8, Num_debug_menu_funcs == 0 ? "(no lists in this build: the 32-bit build has none)" : "(nothing matches the filter)");
    }
    dm_scrollbar(tab, x + w - 8, y, visible * row_h, first, visible, total);
}

static void dm_draw_log(int x, int y, int w, int h)
{
    const int row_h = Dm_line_h + 4;
    const int visible = h / row_h;
    const int total = Dm_log_count;
    // Follows the newest line unless scrolled up (the keys, the wheel or the bar); back at the bottom it follows again.
    if (Dm_free_scroll[DM_TAB_LOG] && Dm_scroll[DM_TAB_LOG] >= total - visible)
    {
        Dm_free_scroll[DM_TAB_LOG] = false;
        Dm_sel[DM_TAB_LOG] = total > 0 ? total - 1 : 0;
    }
    if (!Dm_free_scroll[DM_TAB_LOG] && (Dm_sel[DM_TAB_LOG] >= total - 1 || total <= visible))
    {
        Dm_sel[DM_TAB_LOG] = total > 0 ? total - 1 : 0;
    }
    const int first = dm_scroll_for(DM_TAB_LOG, visible, total);
    for (int i = first; i < total && i < first + visible; i++)
    {
        const char* line = dm_log_line(i);
        const int ry = y + (i - first) * row_h;
        if (line[0] == '>')
        {
            dm_color(255, 190, 120, 255);
        }
        else if (strstr(line, "FAULTED") != nullptr)
        {
            dm_color(255, 90, 80, 255);
        }
        else
        {
            dm_color(210, 212, 220, 255);
        }
        dm_text_clip(x + 14, ry + 2, line, w - 40);
    }
    if (total == 0)
    {
        dm_color(150, 150, 160, 255);
        dm_text(x + 14, y + 8, "(empty: calls and console output show here)");
    }
    dm_scrollbar(DM_TAB_LOG, x + w - 8, y, visible * row_h, first, visible, total);
}

static void dm_draw_edit(int sw, int sh)
{
    const int w = sw * 5 / 10;
    const int L = Dm_line_h;
    const int h = Dm_title_line_h + L * 8;
    const int x = (sw - w) / 2;
    const int y = (sh - h) / 2;
    dm_color(0, 0, 0, 130);
    dm_rect(0, 0, sw, sh);
    dm_add_hit(0, 0, sw, sh, DM_HIT_MODAL);
    dm_color(0, 0, 0, 90);
    dm_rrect(x + 4, y + 6, w, h, 10);
    dm_color(255, 255, 255, 26);
    dm_rrect(x - 1, y - 1, w + 2, h + 2, 11);
    dm_color(20, 22, 30, 250);
    dm_rrect(x, y, w, h, 10);
    dm_add_hit(x, y, w, h, DM_HIT_BLOCK);
    dm_accent(255);
    dm_rrect(x + 10, y, w - 20, 3, 1);
    char title[300];
    char usage[200];
    usage[0] = '\0';
    const char* ok = "RUN";
    if (Dm_edit == DM_EDIT_CALL)
    {
        const debug_menu_func_entry& e = Debug_menu_funcs[Dm_edit_index];
        if (dm_is_console_func(e))
        {
            snprintf(title, sizeof(title), "%s", dm_console_name(e.name));
            snprintf(usage, sizeof(usage), "Arguments as typed in the console. The ? button on the list shows its usage in LOG.");
        }
        else
        {
            dm_sig_text(e, title, sizeof(title));
            snprintf(usage, sizeof(usage), "Space separated; \"quotes\" for text; player / vehicle stand for their handles.");
        }
    }
    else
    {
        snprintf(title, sizeof(title), "%s", Debug_menu_vars[Dm_edit_index].name);
        snprintf(usage, sizeof(usage), "New value.");
        ok = "SET";
    }
    const int pad = L + 4;
    dm_color(255, 255, 255, 255);
    dm_text_clip(x + pad, y + pad, title, w - pad * 2, DM_TITLE);
    dm_color(140, 145, 158, 255);
    dm_text_clip(x + pad, y + pad + Dm_title_line_h + L / 2, usage, w - pad * 2);
    const int bx = x + pad;
    const int by = y + pad + Dm_title_line_h + L * 2;
    const int bw = w - pad * 2;
    const int bh = L + 14;
    dm_accent(255);
    dm_rrect(bx - 1, by - 1, bw + 2, bh + 2, 6);
    dm_color(9, 10, 14, 255);
    dm_rrect(bx, by, bw, bh, 5);
    char shown[300];
    const bool caret = (timer_get(TIMER_MILLISECONDS) / 500) % 2 == 0;
    snprintf(shown, sizeof(shown), "%s%s", Dm_edit_buf, caret ? "_" : "");
    dm_color(255, 255, 255, 255);
    dm_text_clip(bx + 10, by + (bh - L) / 2, shown, bw - 20);
    // Buttons, right aligned; the keys on the left.
    const int btn_h = L + 10;
    const int btn_y = y + h - pad - btn_h;
    const int okw = dm_text_w(ok) + L;
    const int ok_x = x + w - pad - okw;
    dm_button(ok_x, btn_y, btn_h, ok, dm_mouse_in(ok_x, btn_y, okw, btn_h), true);
    dm_add_hit(ok_x, btn_y, okw, btn_h, DM_HIT_EDIT_OK);
    const int cw = dm_text_w("CANCEL") + L;
    const int c_x = ok_x - 8 - cw;
    dm_button(c_x, btn_y, btn_h, "CANCEL", dm_mouse_in(c_x, btn_y, cw, btn_h), false);
    dm_add_hit(c_x, btn_y, cw, btn_h, DM_HIT_EDIT_CANCEL);
    dm_color(110, 115, 128, 255);
    dm_text_clip(x + pad, btn_y + (btn_h - L) / 2, "ENTER  ok     ESC  cancel     CTRL+BACKSPACE  clear", c_x - x - pad - 10);
}

// The cursor: an arrow with a dark rim (the game's cursor is hidden while the menu owns the mouse).
static void dm_draw_cursor()
{
    if (!Dm_mouse_valid)
    {
        return;
    }
    const int n = Dm_line_h + 6 > 14 ? Dm_line_h + 6 : 14;
    const int x = Dm_mx;
    const int y = Dm_my;
    for (int pass = 0; pass < 2; pass++)
    {
        const int grow = pass == 0 ? 1 : 0;
        if (pass == 0)
        {
            dm_color(10, 10, 12, 230);
        }
        else
        {
            dm_color(255, 255, 255, 255);
        }
        // The head: rows widen to ~0.45n at 0.72n, then the lower edge closes back to the left.
        for (int i = 0; i < n; i++)
        {
            const float fi = (float)i;
            const float fw = fi < 0.72f * (float)n ? fi * 0.62f : ((float)n - fi) * 1.6f;
            const int rw = (int)fw + 1;
            dm_rect(x - grow, y + i - grow, rw + grow * 2, 1 + grow * 2);
        }
        // The tail.
        const int tw = n / 6 > 2 ? n / 6 : 2;
        for (int i = (int)(0.55f * (float)n); i < (int)(1.15f * (float)n); i++)
        {
            const int tx = x + (int)(0.18f * (float)n) + (int)((float)(i - (int)(0.55f * (float)n)) * 0.42f);
            dm_rect(tx - grow, y + i - grow, tw + grow * 2, 1 + grow * 2);
        }
    }
}

static void dm_draw_chip(int& right, int y, int h, const char* text, bool accent)
{
    const int w = dm_text_w(text) + Dm_line_h;
    right -= w;
    if (accent)
    {
        dm_accent(220);
    }
    else
    {
        dm_color(255, 255, 255, 22);
    }
    dm_rrect(right, y, w, h, h / 2);
    if (accent)
    {
        dm_color(20, 18, 16, 255);
    }
    else
    {
        dm_color(200, 204, 214, 255);
    }
    dm_text(right + Dm_line_h / 2, y + (h - Dm_line_h) / 2, text);
    right -= 6;
}

static void dm_draw(int sw, int sh)
{
    if (!Dm_fonts_measured)
    {
        Dm_fonts_measured = true;
        int w = 0, h = 0;
        gr_get_string_size(w, h, "Ag", -1, dm_text_font(DM_BODY));
        Dm_line_h = h > 0 ? (int)((float)h * Dm_scale + 0.5f) : 12;
        gr_get_string_size(w, h, "Ag", -1, dm_text_font(DM_TITLE));
        Dm_title_line_h = h > 0 ? (int)((float)h * Dm_title_scale + 0.5f) : 16;
    }
    {
        const int now = timer_get(TIMER_MILLISECONDS);
        const int d = now - Dm_last_draw_ms;
        Dm_dt = d <= 0 ? 0.0f : d > 100 ? 0.1f : (float)d / 1000.0f;
        Dm_last_draw_ms = now;
    }
    Dm_num_hits = 0;
    const int L = Dm_line_h;
    const int margin_x = sw / 32;
    const int margin_y = sh / 14;
    int pw = L * 40;
    if (pw < 620)
    {
        pw = 620;
    }
    if (pw > sw - margin_x * 2)
    {
        pw = sw - margin_x * 2;
    }
    const int px = margin_x;
    const int py = margin_y;
    const int ph = sh - margin_y * 2;
    const int pad = L;

    // Panel: shadow, rim, body with a faint top glow.
    dm_color(0, 0, 0, 70);
    dm_rrect(px + 5, py + 8, pw, ph, 12);
    dm_color(255, 255, 255, 24);
    dm_rrect(px - 1, py - 1, pw + 2, ph + 2, 13);
    dm_color(13, 15, 21, 236);
    dm_rrect(px, py, pw, ph, 12);
    dm_add_hit(px, py, pw, ph, DM_HIT_BLOCK);
    dm_vfade(px + 6, py + 3, pw - 12, Dm_title_line_h + pad * 2, 255, 140, 40, 34, 0);
    dm_accent(255);
    dm_rrect(px + 12, py, pw - 24, 3, 1);

    // Title bar: name, status chips, close button.
    const int title_bar_h = Dm_title_line_h + pad * 2;
    dm_color(255, 255, 255, 255);
    dm_text(px + pad + 4, py + pad, "OPENRFG", DM_TITLE);
    dm_accent(255);
    dm_text(px + pad + 4 + dm_text_w("OPENRFG ", DM_TITLE), py + pad, "DEBUG", DM_TITLE);
    {
        const int bs = L + 10;
        const int cx = px + pw - pad - bs;
        const int cy = py + (title_bar_h - bs) / 2;
        const bool hot = dm_mouse_in(cx, cy, bs, bs) && Dm_edit == DM_EDIT_NONE;
        dm_color(hot ? 220 : 255, hot ? 60 : 255, hot ? 50 : 255, hot ? 255 : 18);
        dm_rrect(cx, cy, bs, bs, 5);
        dm_color(255, 255, 255, 255);
        dm_text(cx + (bs - dm_text_w("X")) / 2, cy + (bs - L) / 2, "X");
        dm_add_hit(cx, cy, bs, bs, DM_HIT_CLOSE);
        int right = cx - 10;
        const int chip_h = L + 6;
        const int chip_y = py + (title_bar_h - chip_h) / 2;
        char fps[32];
        snprintf(fps, sizeof(fps), "%d FPS", (int)(Frames_per_second + 0.5f));
        dm_draw_chip(right, chip_y, chip_h, fps, false);
        if (Dm_speed_idx != 0)
        {
            dm_draw_chip(right, chip_y, chip_h, Dm_speed_names[Dm_speed_idx], true);
        }
        if (Dm_freecam)
        {
            dm_draw_chip(right, chip_y, chip_h, "FREECAM", true);
        }
        if (Dm_god)
        {
            dm_draw_chip(right, chip_y, chip_h, "GOD", true);
        }
    }

    // Tabs: pills, the open one filled.
    const int tabs_y = py + title_bar_h;
    const int tab_h = L + 12;
    int tx = px + pad;
    for (int t = 0; t < DM_NUM_TABS; t++)
    {
        const int tw = dm_text_w(Dm_tab_names[t]) + L * 2;
        const bool hot = dm_mouse_in(tx, tabs_y, tw, tab_h) && Dm_edit == DM_EDIT_NONE;
        if (t == Dm_tab)
        {
            dm_accent(255);
            dm_rrect(tx, tabs_y, tw, tab_h, tab_h / 2);
            dm_color(18, 16, 14, 255);
        }
        else
        {
            dm_color(255, 255, 255, hot ? 34 : 10);
            dm_rrect(tx, tabs_y, tw, tab_h, tab_h / 2);
            dm_color(hot ? 240 : 170, hot ? 240 : 174, hot ? 245 : 186, 255);
        }
        dm_text(tx + L, tabs_y + (tab_h - L) / 2, Dm_tab_names[t]);
        dm_add_hit(tx, tabs_y, tw, tab_h, DM_HIT_TAB, -1, t);
        tx += tw + 6;
    }
    dm_color(255, 255, 255, 16);
    dm_rect(px + pad, tabs_y + tab_h + pad / 2, pw - pad * 2, 1);

    // Filter box for the lists.
    int content_y = tabs_y + tab_h + pad;
    const bool has_filter = Dm_tab == DM_TAB_CONSOLE || Dm_tab == DM_TAB_FUNCS || Dm_tab == DM_TAB_GLOBALS;
    if (has_filter)
    {
        dm_rebuild_list(Dm_tab);
        const int fh = L + 12;
        const int fx = px + pad;
        const int fw = pw - pad * 2;
        dm_color(255, 255, 255, Dm_filter[Dm_tab][0] != '\0' ? 60 : 22);
        dm_rrect(fx - 1, content_y - 1, fw + 2, fh + 2, fh / 2 + 1);
        dm_color(8, 9, 13, 255);
        dm_rrect(fx, content_y, fw, fh, fh / 2);
        // A magnifier: ring and handle.
        {
            const int r = L / 3 > 3 ? L / 3 : 3;
            const int mcx = fx + L / 2 + r + 2;
            const int mcy = content_y + fh / 2 - 1;
            dm_color(130, 135, 148, 255);
            dm_disc(mcx, mcy, r);
            dm_color(8, 9, 13, 255);
            dm_disc(mcx, mcy, r - 2 > 1 ? r - 2 : 1);
            dm_color(130, 135, 148, 255);
            for (int i = 0; i < r; i++)
            {
                dm_rect(mcx + r - 1 + i, mcy + r - 1 + i, 2, 2);
            }
        }
        const int text_x = fx + L * 2 + 4;
        char text[160];
        if (Dm_filter[Dm_tab][0] != '\0')
        {
            const bool caret = (timer_get(TIMER_MILLISECONDS) / 500) % 2 == 0;
            snprintf(text, sizeof(text), "%s%s", Dm_filter[Dm_tab], caret ? "_" : "");
            dm_color(255, 255, 255, 255);
        }
        else
        {
            snprintf(text, sizeof(text), "type to filter");
            dm_color(100, 105, 118, 255);
        }
        dm_text(text_x, content_y + (fh - L) / 2, text);
        int right = fx + fw - L / 2;
        if (Dm_filter[Dm_tab][0] != '\0')
        {
            const int bs = fh - 6;
            const int bx = right - bs;
            const bool hot = dm_mouse_in(bx, content_y + 3, bs, bs);
            dm_color(255, 255, 255, hot ? 60 : 20);
            dm_rrect(bx, content_y + 3, bs, bs, bs / 2);
            dm_color(230, 232, 240, 255);
            dm_text(bx + (bs - dm_text_w("X")) / 2, content_y + 3 + (bs - L) / 2, "X");
            dm_add_hit(bx, content_y + 3, bs, bs, DM_HIT_FILTER_CLEAR);
            right = bx - 10;
        }
        char count[64];
        const int total = Dm_tab == DM_TAB_GLOBALS ? Num_debug_menu_vars : Num_debug_menu_funcs;
        snprintf(count, sizeof(count), "%d / %d", Dm_list_count[Dm_tab], total);
        dm_color(110, 115, 128, 255);
        dm_text(right - dm_text_w(count), content_y + (fh - L) / 2, count);
        content_y += fh + pad / 2;
    }

    // Footer: the hint and the keys.
    const int footer_h = L * 2 + pad + 8;
    const int content_h = py + ph - footer_h - content_y - pad / 2;
    const char* hint = nullptr;
    const int cx = px + pad / 2;
    const int cw = pw - pad;
    switch (Dm_tab)
    {
    case DM_TAB_MAIN: dm_draw_page_rows(0, cx, content_y, cw, content_h, &hint); break;
    case DM_TAB_RENDER: dm_draw_page_rows(1, cx, content_y, cw, content_h, &hint); break;
    case DM_TAB_LOG: dm_draw_log(cx, content_y, cw, content_h); break;
    default: dm_draw_list(Dm_tab, cx, content_y, cw, content_h); break;
    }
    const int fy = py + ph - footer_h;
    dm_color(255, 255, 255, 16);
    dm_rect(px + pad, fy, pw - pad * 2, 1);
    int keys_right = px + pw - pad;
    if (Dm_tab == DM_TAB_LOG)
    {
        const int bh = L + 8;
        const int bw = dm_text_w("CLEAR") + L;
        const int bx = keys_right - bw;
        const int by = fy + (footer_h - bh) / 2;
        dm_button(bx, by, bh, "CLEAR", dm_mouse_in(bx, by, bw, bh) && Dm_edit == DM_EDIT_NONE, false);
        dm_add_hit(bx, by, bw, bh, DM_HIT_LOG_CLEAR);
        keys_right = bx - 10;
    }
    if (hint != nullptr && hint[0] != '\0')
    {
        dm_color(214, 216, 224, 255);
        dm_text_clip(px + pad + 4, fy + pad / 2 + 2, hint, keys_right - px - pad - 4);
    }
    const char* keys = "";
    switch (Dm_tab)
    {
    case DM_TAB_MAIN:
    case DM_TAB_RENDER: keys = "click / ENTER change    RIGHT CLICK / LEFT back    WHEEL scroll    TAB page    ESC / F1 close"; break;
    case DM_TAB_CONSOLE: keys = "type to filter    double click / ENTER run    ? / F2 usage    WHEEL scroll    ESC close"; break;
    case DM_TAB_FUNCS: keys = "type to filter    double click / ENTER call    WHEEL / PGUP / PGDN scroll    ESC close"; break;
    case DM_TAB_GLOBALS: keys = "type to filter    < > or LEFT/RIGHT step (SHIFT x10)    click value / ENTER edit    ESC close"; break;
    case DM_TAB_LOG: keys = "WHEEL / UP / DOWN scroll    DELETE clear    TAB page    ESC close"; break;
    default: break;
    }
    dm_color(100, 105, 118, 255);
    dm_text_clip(px + pad + 4, fy + footer_h - L - pad / 2 - 2, keys, keys_right - px - pad - 4);

    if (Dm_edit != DM_EDIT_NONE)
    {
        dm_draw_edit(sw, sh);
    }
    dm_draw_cursor();
}

// ---------------------------------------------------------------------------------------------------------------
// Per frame, from gamestate_gp_render (after the HUD and the interface).

void debug_menu_render()
{
    dm_build_pages();
    const bool focused = dm_has_focus();
    dm_poll_keys(focused);
    const rl_screen_info* screen = rl_render_lib::get_instance()->get_screen_info();
    const int sw = screen->get_screen_width();
    const int sh = screen->get_screen_height();
    dm_update_mouse(focused, sw, sh);
    Dm_frames_without_render = 0;
    const bool gameplay = gameseq_get_state() == GS_GAMEPLAY;
    if (dm_poll_toggle(focused) && Dm_edit == DM_EDIT_NONE)
    {
        if (Dm_open)
        {
            dm_close_menu();
        }
        else if (gameplay)
        {
            dm_open_menu();
        }
    }
    if (Dm_open && !gameplay)
    {
        dm_close_menu(); // a menu or cutscene took over
    }
    if (Dm_open)
    {
        dm_input_open();
    }
    // The keys stay away from the game while the menu is open, and after it closed until they are let go (the Escape
    // or Enter that closed it would otherwise reach the game as a fresh press).
    if (Dm_swallow_until_release)
    {
        bool any = false;
        for (int vk = 0x01; vk < 256 && !any; vk++) // the mouse buttons too (the close button's click)
        {
            any = Dm_key_was_down[vk];
        }
        if (!any)
        {
            Dm_swallow_until_release = false;
        }
    }
    Key_input_swallowed = Dm_open || Dm_swallow_until_release;
    Key_input_swallowed_ms = timer_get(TIMER_MILLISECONDS);
    Mouse_input_swallowed = Key_input_swallowed;
    Mouse_input_swallowed_ms = Key_input_swallowed_ms;
    if (!Dm_open)
    {
        Dm_num_hits = 0;
        Dm_drag_tab = -1;
        InterlockedExchange((volatile LONG*)&Mouse_menu_wheel, 0);
        return;
    }
    dm_draw(sw, sh);
}
