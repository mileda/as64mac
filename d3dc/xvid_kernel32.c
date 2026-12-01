// The kernel32 functions d3dcompiler_47 imports that mow4mac defines in its runtime/xvid.c (the video decoder, not
// linked here: VideoToolbox), copied as they are there (d3dc/runtime32/xvid.c lines 280-303).
#include "hle.h"
#include "host.h"
#include "proc.h"
#include "rt.h"

enum { ERROR_ENVVAR_NOT_FOUND = 203 };
static void set_error(CPU *c, uint32_t e) { wr32(c->fs_base + TEB_LAST_ERROR, e); }

HOST_STDCALL(kernel32, GetVersion, 0) { ret_i32(c, 7601u << 16 | 1 << 8 | 6); }  // Windows 7 SP1, as GetVersionExA
HOST_STDCALL(kernel32, GetEnvironmentVariableA, 12) { set_error(c, ERROR_ENVVAR_NOT_FOUND); ret_i32(c, 0); }
HOST_STDCALL(kernel32, HeapCreate, 12) { ret_i32(c, PROCESS_HEAP); }  // HeapAlloc & co. ignore the handle
HOST_STDCALL(kernel32, HeapDestroy, 4) { ret_i32(c, 1); }
HOST_STDCALL(kernel32, InterlockedIncrement, 4) { ret_i32(c, (uint32_t)__atomic_add_fetch((int32_t *)P(ARG(0)), 1, __ATOMIC_SEQ_CST)); }
HOST_STDCALL(kernel32, InterlockedDecrement, 4) { ret_i32(c, (uint32_t)__atomic_sub_fetch((int32_t *)P(ARG(0)), 1, __ATOMIC_SEQ_CST)); }
