// USER32 on SDL2 (user32.c): what the other host modules (DXGI/D3D11, GDI) use of its windows.
#pragma once
#include <stdint.h>
#include "cpu.h"
struct SDL_Window;
double user32_scale(void);                    // backing pixels per point of the main display
struct SDL_Window *user32_sdl_window(uint64_t hwnd);
void *user32_metal_layer(uint64_t hwnd);      // a CAMetalLayer on the window (made on the main thread)
void user32_set_client_size(CPU *c, uint64_t hwnd, int cw, int ch);
void user32_set_fullscreen(uint64_t hwnd, int on);
extern int USER32_MINIMIZED;                  // a swap chain's window is minimized (d3d11.m Present paces it)
int user32_fullscreen_client(uint64_t hwnd, int *cw, int *ch);
int user32_main_jobs(void);                   // main thread: run the SDL calls other threads wait on; 0 elsewhere
void user32_thread_reset(int slot);           // a thread slot is free again (kernel32_thread.c)
// A window DC's (hwnd + 0x30000) backing buffer, w x h top-down ARGB at the window's size, locked until
// user32_dc_unlock; NULL (not locked) for any other DC. Shown by the main thread after EndPaint / ReleaseDC.
uint32_t *user32_dc_lock(uint64_t dc, int *w, int *h);
void user32_dc_unlock(void);
int user32_layout_load(const char *id);  // the active macOS keyboard layout, or TIS id `id` (self-test); main thread
