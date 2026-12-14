// OpenRFG (new code): the debug menu's lists of the game's functions and globals, generated from the x64 link map by
// tools/gen_debug_menu_table.py into src/generated/debug_menu_table.cpp (linked by OpenRFG only).
#pragma once

// A global-namespace function. sig: the return type's letter, then one per argument: v void, b bool, i int,
// u unsigned int, f float, s const char*.
struct debug_menu_func_entry
{
    const char* name;
    void* fn;
    const char* sig;
    const char* module; // "library/object"
};

// A global-namespace variable. type: 'b' bool, 'i' int, 'u' unsigned int, 'f' float, 't' timestamp (vlib time).
struct debug_menu_var_entry
{
    const char* name;
    void* addr;
    char type;
    const char* module;
};

extern const debug_menu_func_entry Debug_menu_funcs[];
extern const int Num_debug_menu_funcs;
extern const debug_menu_var_entry Debug_menu_vars[];
extern const int Num_debug_menu_vars;
