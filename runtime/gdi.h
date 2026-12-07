// GDI32 (gdi32.m): what USER32 uses of it.
#pragma once
#include <stdint.h>
int gdi_fill_rect(uint64_t dc, int l, int t, int r, int b, uint64_t brush);  // FillRect; stops on a system-colour brush
uint64_t gdi_load_bmp(const char *path);                                     // LoadImageW of a .bmp file; 0 if not read
uint32_t *gdi_bitmap_pixels(uint64_t bitmap, int *w, int *h);                // malloc'd top-down ARGB copy; NULL if not 32-bit
void *gdi_make_cursor(const uint32_t *px, int w, int h, int hx, int hy);    // an SDL3 cursor at backing-pixel size (main thread)
void gdi_set_cursor(void *cur);                                              // it, or NULL for the arrow (main thread)
void gdi_free_cursor(void *cur);
void gdi_delete_bitmap(uint64_t bitmap);                                     // DeleteObject of a clipboard-owned bitmap
int gdi_pasteboard_image(const uint32_t *px, int w, int h);                  // macOS pasteboard := PNG of top-down pixels (main)
void gdi_pasteboard_clear(void);                                             // EmptyClipboard (main thread)
void mac_menu_install(void);  // the app menu's "MetalFX Upscaling" item (main thread, after SDL's video init)
int mac_metalfx_wanted(void); // its state (any thread): 1 on (the default), 0 off; kept in the as64mac user defaults
int mac_fps_wanted(void);    // the app menu's "FPS Counter" (any thread): 1 on (the default); user default AS64FPS
// The active macOS keyboard layout (main thread; user32's VKs, docs/TODO.md 39). id NULL: the current one, else a TIS id
// ("com.apple.keylayout.French"). plain/shifted: the character of each Mac virtual key code 0..127 without / with
// Shift (0: none); lcid: Windows LCID of the layout's first language (0 unknown); iso: an ISO keyboard. 1 if read.
int mac_kbd_layout(const char *id, uint16_t plain[128], uint16_t shifted[128], char *name, int n, uint32_t *lcid, int *iso);
void mac_kbd_watch(void (*changed)(void));  // calls it (main thread) when the user picks another input source
