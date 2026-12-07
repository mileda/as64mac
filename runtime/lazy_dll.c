// Recompiled DLLs that nothing imports (vcomp140, TODO 62; the Miles providers mss64.dll loads from game/mss): on Windows
// they are mapped only when LoadLibrary names them. Here each is mapped at startup (lazy_dll_init: its fixed base is
// free then; a later mmap could find something of the host's there) and rt_load_dll (kernel32_proc.c LoadLibrary*)
// binds, registers and attaches one on first use; lazy_dll_detach gives the loaded ones DLL_PROCESS_DETACH at exit, in
// reverse load order. FreeLibrary keeps every module loaded (kernel32_proc.c). Until LoadLibrary names it, a module
// is invisible: GetModuleHandle doesn't find it, nothing runs in it.
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "host.h"
#include "rt.h"

enum { DLL_PROCESS_DETACH = 0, DLL_PROCESS_ATTACH = 1 };

// Recompiled DLLs nothing imports, loaded only by LoadLibrary (rt_load_dll), as on Windows.
static const struct { const char *dll, *file; uint64_t base; } LAZY[] = {  // the name LoadLibrary gets; under game/
    {"vcomp140.dll", "vcomp140.dll", 0x150780000ull},  // MSVC OpenMP runtime (TODO 62)
    // Miles providers (tools/pe.py bases): AIL_startup loads every *.asi and *.flt of the redist directory "*mss"
    {"binkawin64.asi", "mss/binkawin64.asi", 0x14a100000ull},
    {"mss64dolby.flt", "mss/mss64dolby.flt", 0x14a140000ull},
    {"mss64ds3d.flt", "mss/mss64ds3d.flt", 0x14a180000ull},
    {"mss64dsp.flt", "mss/mss64dsp.flt", 0x14a1c0000ull},
    {"mss64eax.flt", "mss/mss64eax.flt", 0x14a200000ull},
    {"mss64mp3.asi", "mss/mss64mp3.asi", 0x14a240000ull},
    {"mss64ogg.asi", "mss/mss64ogg.asi", 0x14a280000ull},
    {"mss64srs.flt", "mss/mss64srs.flt", 0x14a2c0000ull},
};
enum { NLAZY = sizeof LAZY / sizeof *LAZY };
static char GAME_DIR[4096];
static uint64_t lazy_entry[NLAZY];
static int lazy_order[NLAZY], nlazy;  // load order, for DLL_PROCESS_DETACH in reverse
static pthread_mutex_t LAZY_LOCK = PTHREAD_MUTEX_INITIALIZER;
static uint64_t load_dll(CPU *c, const char *dll) {
    for (int i = 0; i < NLAZY; i++) {
        if (strcasecmp(LAZY[i].dll, dll)) continue;
        pthread_mutex_lock(&LAZY_LOCK);
        uint64_t base = rt_module_base(LAZY[i].dll);
        if (!base) {
            // As the Windows loader: imports bound before the module can be found (GetModuleHandle + GetProcAddress from
            // another thread would otherwise call through unbound IAT slots, teftiş k3), then DllMain, which sees itself
            // loaded. shortcut: another thread can find it while DllMain runs (Windows' loader lock makes it wait);
            // upgrade with a lock in GetModuleHandle/GetProcAddress if a lazy DLL's DllMain ever sets up what its exports need.
            rt_bind_imports(LAZY[i].base);
            rt_register_module(LAZY[i].dll, LAZY[i].base);
            base = LAZY[i].base;
            lazy_order[nlazy++] = i;
            // DllMain(base, DLL_PROCESS_ATTACH, NULL: a dynamic load); a FALSE return still leaves it mapped and
            // registered. shortcut: Windows unloads it and LoadLibrary fails; upgrade if a lazy DLL ever refuses
            uint64_t a[3] = {base, DLL_PROCESS_ATTACH, 0};
            if (lazy_entry[i] && !(uint32_t)call_guest(c, lazy_entry[i], 3, a))
                fprintf(stderr, "[as64mac] %s: DllMain failed\n", LAZY[i].dll);
        }
        pthread_mutex_unlock(&LAZY_LOCK);
        return base;
    }
    return 0;
}

void lazy_dll_init(const char *game_dir) {
    snprintf(GAME_DIR, sizeof GAME_DIR, "%s", game_dir);
    for (int i = 0; i < NLAZY; i++) {
        char p[4096];
        snprintf(p, sizeof p, "%s/%s", GAME_DIR, LAZY[i].file);
        lazy_entry[i] = rt_map_pe(p, LAZY[i].base);
    }
    rt_load_dll = load_dll;
}

void lazy_dll_detach(CPU *c) {
    for (int k = nlazy - 1; k >= 0; k--)
        if (lazy_entry[lazy_order[k]]) {
            uint64_t a[3] = {LAZY[lazy_order[k]].base, DLL_PROCESS_DETACH, 1};
            call_guest(c, lazy_entry[lazy_order[k]], 3, a);
        }
}
