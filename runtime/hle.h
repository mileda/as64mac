// Helpers shared by the HLE (natively implemented) DLL files (x64, adapted from ~/mow4mac/runtime/hle.h).
#pragma once
#include <stddef.h>
#include "cpu.h"

// Windows paths. The host file system appears as drive Z: (as in Wine), so the game directory is e.g.
// "Z:\Users\me\AS64". host_path: a Windows path (relative, or on Z:) to a host path (drive dropped,
// backslashes to slashes, a \\\\?\\ prefix dropped); 0 if it doesn't fit in n bytes or names another drive or a UNC share. AS64MAC_TRACE_FILES=1 logs each path. win_path: the
// reverse for an absolute host path.
int host_path(const char *win, char *out, size_t n);
// A file the runtime ships next to the binary (steam/libsteam_api.dylib, d3dc_helper, syms.tsv): <binary folder>/name,
// or, when that is missing, <AS64MAC_BUILD_DIR>/name (build_launcher.sh compiles the build folder in), so a test
// binary copied elsewhere still finds them. Writes the path tried last; returns 1 when it exists.
int side_file(const char *name, char *out, size_t n);
int win_path(const char *host, char *out, size_t n);

// The NUL-terminated UTF-16 string at `ws` to UTF-8 (unpaired surrogates become U+FFFD); 0 if it doesn't fit in n.
int utf16_to_utf8(uint64_t ws, char *out, size_t n);
// UTF-8 to UTF-16 at `out`, room for `cap` units including the NUL. Returns the length in units without the NUL, or
// if it doesn't fit (nothing written) the needed size including it.
uint32_t utf8_to_utf16(const char *s, uint64_t out, uint32_t cap);
// A malloc'd UTF-16 copy of a UTF-8 string (identity mapping: usable by guest code; never freed by it).
uint16_t *wstrdup_utf8(const char *s);

// TEB LastErrorValue of the calling guest thread.
void set_last_error(CPU *c, uint32_t e);

// 1 the first time `key` is seen (logs once per name); stub_log says a deliberate stub was reached.
int rt_once(const char *key);
void stub_log(const char *what, uint64_t from);
