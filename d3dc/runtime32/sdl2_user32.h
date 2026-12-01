// mow4mac USER32 on SDL2 (sdl2_user32.c): what the D3D11/DXGI swap chain needs from the window system.
#pragma once
#include <stdint.h>
struct SDL_Window;
struct SDL_Window *user32_sdl_window(uint32_t hwnd);  // NULL if hwnd isn't one of our windows
double user32_scale(void);                            // backing pixels per point of the main display
void *user32_metal_layer(uint32_t hwnd);              // CAMetalLayer * of a new Metal view on hwnd, or NULL
struct CPU;
// Client area -> w x h guest pixels (SDL window resized, WM_SIZE sent to the window proc on the window's thread); any thread.
void user32_set_client_size(struct CPU *c, uint32_t hwnd, int w, int h);
void user32_set_fullscreen(uint32_t hwnd, int on);  // IDXGISwapChain::SetFullscreenState: cover the display, keep the client size
int user32_fullscreen_client(uint32_t hwnd, int *w, int *h);  // 1 and its client size if user32_set_fullscreen is on
void user32_thread_reset(int slot);  // thread slot released: drop its message queue, sent messages and timers
