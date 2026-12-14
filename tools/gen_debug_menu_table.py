#!/usr/bin/env python3
# OpenRFG debug menu: writes src/generated/debug_menu_table.cpp, the FUNCTIONS and GLOBALS pages' lists, from the x64
# link map (build/x64/src/openrfg/OpenRFG.map, written by the /MAP link option).
#
# Why the map and not the headers: a header declares many functions no linked object defines (stand-ins, unported
# code, statics), and referencing one of those breaks the link; pulling an object the link had dropped can bring its
# own unresolved names. The map's public symbols are exactly what is already linked, and their decorated names give
# the exact C++ types, so the prototypes written here always match.
#
# Kept: global-namespace free functions (?name@@YA...) whose return and arguments are all void, bool, int, unsigned
# int, float or const char* (at most 8 arguments), and global-namespace bool/int/unsigned int/float variables
# (?name@@3_NA, 3HA, 3IA, 3MA), from the game's libraries and the executable's own objects. Inline functions ('i' in
# the map) are left out: their bodies exist only where they were used.
#
# Run after a build whose link changed what is linked (new functions or globals to list):
#   python tools/gen_debug_menu_table.py [map path] [--all]
#
# The FUNCTIONS list leaves out what is no use to call by hand (unless --all): functions whose name says they are part
# of the engine's lifecycle or plumbing (init, shutdown, load, register, do_frame, render, callbacks, ...; NOISE_WORDS
# below), and functions whose body in the source is empty (stubs). The debug console's commands (dcf_*) always stay.
#
# When the link fails on debug_menu_table.cpp (a listed function was renamed, removed or changed its arguments): the
# failed link writes no new map, so regenerating would write the same names again. Instead:
#   python tools/gen_debug_menu_table.py --empty     (empty lists: the link succeeds and writes a fresh map)
#   build, then run the script again without --empty, then build again.
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EMPTY = "--empty" in sys.argv[1:]
ALL = "--all" in sys.argv[1:]
_args = [a for a in sys.argv[1:] if a not in ("--empty", "--all")]
MAP = _args[0] if _args else os.path.join(ROOT, "build", "x64", "src", "openrfg", "OpenRFG.map")
OUT = os.path.join(ROOT, "src", "generated", "debug_menu_table.cpp")

# Libraries of the game's own code (the map's "lib:object" column); objects without a library are the executable's.
LIB_PREFIXES = ("rfg", "vlib", "vint", "vlua", "stream2")
# Objects never listed: the table itself and the menu (their own internals).
SKIP_OBJECTS = ("debug_menu_table.cpp.obj", "debug_menu.cpp.obj")
# Names left out on purpose (process entry, the menu's own entry points).
SKIP_NAMES = {"main", "wmain", "WinMain", "wWinMain"}
SKIP_PREFIXES = ("debug_menu_", "dmt_")

# Name words (between underscores, any case) of functions that are engine lifecycle or plumbing.
NOISE_WORDS = {
    "init", "initialize", "initialise", "inited", "shutdown", "startup", "cleanup", "deinit", "load", "unload",
    "loaded", "preload", "precache", "register", "unregister", "deregister", "create", "destroy", "alloc", "allocate",
    "dealloc", "free", "release", "serialize", "deserialize", "parse", "read", "write", "frame", "render", "draw",
    "process", "tick", "callback", "cb", "handshake", "thread", "lock", "unlock", "mutex", "critical", "compare", "cmp",
    "hash", "crc", "pool", "mempool", "hook", "ctor", "dtor", "flush", "stream", "streaming", "packfile", "vdir",
    "cfile", "xml", "table", "tables", "mempools", "heap", "slab", "async", "poll", "queue", "dequeue", "enqueue",
    "resource", "resources", "rdd", "peg", "pegs", "bitmap", "shader", "shaders", "vertex", "texture", "textures",
    "network", "net", "multi", "mp", "lobby", "matchmaking", "xlive", "steam", "gfwl", "platform", "pc", "os",
    "internal", "eps", "rand", "nan", "robust", "ramp", "record", "index", "classname", "hw", "avail", "allocated",
    "bytes", "memory", "mem", "cache", "cached", "srid", "layer", "bink", "defaults", "setup", "sync", "batch",
    "virtual", "bone", "bones", "flag", "flags", "compute", "calc", "calculate", "ids", "id", "handle", "handles",
    "srid", "checksum", "md5", "debug", "print", "printf", "log", "assert", "profile", "profiler", "perf",
    "perfmon", "stats", "trace", "dump", "verify", "validate", "valid", "corrupt", "mover", "movers",
}
NOISE_PREFIXES = ("__", "rl_", "keen", "havok", "hk", "vint_", "vlua", "lua_", "stream2_", "anim_pool", "multi_",
                  "bpo_", "classname_", "fl_", "vec", "mat_", "matrix", "quat", "delta_", "animlib_", "anim_",
                  "audiolib_", "cf_", "dl_", "bool_", "frames_", "find_", "console_get", "display_info", "gamelog",
                  "game_trace", "controls_", "controller_", "credits_", "ui_", "vint", "xml_", "fsm_", "timer_",
                  "cutscene_finalize", "character_", "gr_", "font_", "bm_", "mouse_", "key_", "input_", "save_",
                  "game_save", "ini_", "localization_", "loc_", "unicode", "string_", "str_", "strn", "v_", "math_")


def is_noise(name):
    if name.startswith("dcf_") or name.startswith("unused_dcf_"):
        return False
    if name.lower().startswith(NOISE_PREFIXES):
        return True
    words = set(w.lower() for w in re.split(r"_+", name) if w)
    return bool(words & NOISE_WORDS)


def empty_function_names():
    """Names of functions defined at file level with an empty body (only comments inside) anywhere in the game's source."""
    pat = re.compile(r"^[A-Za-z_][\w:<>,\*& ]*?\b([A-Za-z_]\w*)\s*\([^;{}()]*\)\s*(?:const\s*)?\{\s*(?://[^\n]*\s*)*\}", re.M)
    names = set()
    for top in ("src/volition", "src/library", "src/stubs"):
        for dirpath, _dirs, files in os.walk(os.path.join(ROOT, top)):
            for fn in files:
                if not fn.endswith(".cpp"):
                    continue
                try:
                    text = open(os.path.join(dirpath, fn), "r", encoding="utf-8", errors="replace").read()
                except OSError:
                    continue
                for m in pat.finditer(text):
                    names.add(m.group(1))
    return names


LINE = re.compile(r"^\s*[0-9a-fA-F]{4}:[0-9a-fA-F]{8}\s+(\S+)\s+[0-9a-fA-F]{16}\s+((?:[fi]\s+)*)(\S+)\s*$")

# Decorated simple types -> (C++ spelling, menu signature letter).
SIMPLE = {
    "X": ("void", "v"),
    "_N": ("bool", "b"),
    "H": ("int", "i"),
    "I": ("unsigned int", "u"),
    "M": ("float", "f"),
}
CONST_CHAR_PTR = ("const char*", "s")


def parse_type(s, i, backrefs):
    """One decorated type at s[i:]: (cpp, letter, next index) or None when it is not one the menu handles."""
    if s[i].isdigit():
        n = int(s[i])
        if n >= len(backrefs):
            return None
        cpp, letter = backrefs[n]
        return cpp, letter, i + 1
    if s.startswith("_N", i):
        return SIMPLE["_N"][0], SIMPLE["_N"][1], i + 2
    if s[i] in "XHIM":
        cpp, letter = SIMPLE[s[i]]
        return cpp, letter, i + 1
    if s.startswith("PEBD", i):  # const char* (x64)
        backrefs.append(CONST_CHAR_PTR)
        return CONST_CHAR_PTR[0], CONST_CHAR_PTR[1], i + 4
    return None


def parse_function(dec):
    m = re.match(r"^\?([A-Za-z_][A-Za-z0-9_]*)@@YA(.*)$", dec)
    if not m:
        return None
    name, rest = m.group(1), m.group(2)
    backrefs = []
    r = parse_type(rest, 0, backrefs) if rest else None
    if r is None:
        return None
    ret_cpp, ret_letter, i = r
    args = []
    if rest[i:] == "XZ":
        return name, ret_cpp, ret_letter, args
    while i < len(rest):
        if rest[i:] == "@Z":
            return name, ret_cpp, ret_letter, args
        if rest[i:] == "ZZ" or rest[i] == "Z":
            return None  # varargs or malformed
        a = parse_type(rest, i, backrefs)
        if a is None or a[1] == "v":
            return None
        args.append((a[0], a[1]))
        i = a[2]
        if len(args) > 8:
            return None
    return None


def parse_variable(dec):
    m = re.match(r"^\?([A-Za-z_][A-Za-z0-9_]*)@@3Vtimestamp@@A$", dec)
    if m:
        return m.group(1), "timestamp", "t"  # a cooldown/timer: the menu shows and sets the time left
    m = re.match(r"^\?([A-Za-z_][A-Za-z0-9_]*)@@3(_N|H|I|M)A$", dec)
    if not m:
        return None
    cpp, letter = SIMPLE[m.group(2)]
    return m.group(1), cpp, letter


def module_of(obj):
    lib, _, o = obj.partition(":")
    if not o:
        o, lib = lib, "openrfg"
    return lib, o.replace(".cpp.obj", "").replace(".obj", "")


def wanted_object(obj):
    if obj.endswith(SKIP_OBJECTS):
        return False
    lib, _, o = obj.partition(":")
    if not o:
        return obj.endswith(".cpp.obj")
    return lib.startswith(LIB_PREFIXES)


def main():
    funcs = {}
    variables = {}
    if EMPTY:
        write([], [])
        return
    with open(MAP, "r", encoding="latin-1") as f:
        in_publics = False
        for line in f:
            if "Publics by Value" in line:
                in_publics = True
                continue
            if line.startswith(" entry point at") or line.startswith(" Static symbols"):
                break
            if not in_publics:
                continue
            m = LINE.match(line)
            if not m:
                continue
            dec, flags, obj = m.group(1), m.group(2), m.group(3)
            if "i" in flags.split() or not wanted_object(obj):
                continue
            if "f" in flags.split():
                p = parse_function(dec)
                if p is None:
                    continue
                name = p[0]
                if name in SKIP_NAMES or name.startswith(SKIP_PREFIXES):
                    continue
                funcs.setdefault(dec, (p, module_of(obj)))
            else:
                v = parse_variable(dec)
                if v is None or v[0].startswith(SKIP_PREFIXES):
                    continue
                variables.setdefault(dec, (v, module_of(obj)))

    # A name both a function and a variable cannot be declared in one TU; neither can a function overload set whose
    # members differ only by return type (impossible in C++ anyway). Names of variables win.
    if not ALL:
        empty = empty_function_names()
        before = len(funcs)
        funcs = {k: v for k, v in funcs.items() if not is_noise(v[0][0]) and v[0][0] not in empty}
        print("left out %d engine/stub functions (--all keeps them)" % (before - len(funcs)))
    var_names = {v[0][0] for v in variables.values()}
    func_list = sorted((e for e in funcs.values() if e[0][0] not in var_names), key=lambda e: (e[0][0].lower(), e[0][1]))
    overloads = {}
    for (p, _mod) in func_list:
        overloads[p[0]] = overloads.get(p[0], 0) + 1
    var_list = sorted(variables.values(), key=lambda e: e[0][0].lower())
    write(func_list, var_list)


def write(func_list, var_list):
    overloads = {}
    for (p, _mod) in func_list:
        overloads[p[0]] = overloads.get(p[0], 0) + 1
    out = []
    w = out.append
    w("// Generated by tools/gen_debug_menu_table.py from the x64 link map: do not edit by hand.")
    w("// The debug menu's FUNCTIONS and GLOBALS lists (debug_menu.cpp). Every name here is already linked (the map's")
    w("// public symbols), so the declarations below never pull in another object. x64 only: the 32-bit reference build")
    w("// links other symbols and gets empty lists.")
    w('#include "volition/rfg/code/debug/debug_menu_table.h"')
    w("")
    w("#if defined(_WIN64) && %d" % (1 if func_list or var_list else 0))
    w("")
    w("class timestamp;")
    for (p, _mod) in func_list:
        name, ret_cpp, _rl, args = p
        w("%s %s(%s);" % (ret_cpp, name, ", ".join(a[0] for a in args)))
    for (v, _mod) in var_list:
        w("extern %s %s;" % (v[1], v[0]))
    w("")
    w("const debug_menu_func_entry Debug_menu_funcs[] = {")
    for (p, mod) in func_list:
        name, ret_cpp, ret_letter, args = p
        sig = ret_letter + "".join(a[1] for a in args)
        proto = "%s (*)(%s)" % (ret_cpp, ", ".join(a[0] for a in args))
        ref = ("(void*)static_cast<%s>(&%s)" % (proto, name)) if overloads[name] > 1 else ("(void*)&%s" % name)
        w('    {"%s", %s, "%s", "%s/%s"},' % (name, ref, sig, mod[0], mod[1]))
    w("};")
    w("const int Num_debug_menu_funcs = (int)(sizeof(Debug_menu_funcs) / sizeof(Debug_menu_funcs[0]));")
    w("")
    w("const debug_menu_var_entry Debug_menu_vars[] = {")
    for (v, mod) in var_list:
        w('    {"%s", (void*)&%s, \'%s\', "%s/%s"},' % (v[0], v[0], v[2], mod[0], mod[1]))
    w("};")
    w("const int Num_debug_menu_vars = (int)(sizeof(Debug_menu_vars) / sizeof(Debug_menu_vars[0]));")
    w("")
    w("#else")
    w("")
    w("const debug_menu_func_entry Debug_menu_funcs[1] = {{nullptr, nullptr, nullptr, nullptr}};")
    w("const int Num_debug_menu_funcs = 0;")
    w("const debug_menu_var_entry Debug_menu_vars[1] = {{nullptr, nullptr, 0, nullptr}};")
    w("const int Num_debug_menu_vars = 0;")
    w("")
    w("#endif")
    w("")
    with open(OUT, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(out))
    print("debug_menu_table.cpp: %d functions, %d globals" % (len(func_list), len(var_list)))


if __name__ == "__main__":
    main()
