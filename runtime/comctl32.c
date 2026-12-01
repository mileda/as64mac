// COMCTL32 (x64): TaskDialogIndirect (ordinal 345; AS64's updater runInstallWithDialog: a progress dialog with a Skip
// button, driven from its callback's timer). Shown as a macOS alert through CFUserNotification, as user32.c's MessageBox:
// it runs from any thread without the main thread. The dialog's messages (TDM_*: SendMessageW to the HWND the callback
// is given) reach comctl32_dialog_send; user32.c's SendMessageW hands it the HWNDs that aren't its windows.
// shortcut: CFUserNotification's alert has a header and a message: the main instruction is the header (the window
//   title when there is none) and the content, expanded information and footer make the message (no expander, no title
//   bar); hyperlinks show as their text, not clickable; the main icon picks the alert's icon (error: stop, warning:
//   caution, else note; an HICON or the shield: note); a disabled button can still be pressed (the press is ignored and
//   the dialog comes back); radio buttons are a pop-up menu; command links show their first line; the progress bar's
//   paused/error colours and marquee speed aren't shown; TDM_SET_BUTTON_ELEVATION_REQUIRED_STATE and
//   TDM_ENABLE_RADIO_BUTTON are taken and not shown. At most 3 buttons (more stop with "unimplemented").
// TDM_NAVIGATE_PAGE and resource-ID strings stop with "unimplemented" (no caller).
#include <CoreFoundation/CoreFoundation.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hle.h"
#include "host.h"
#include "kernel32_obj.h"

enum { TDF_ENABLE_HYPERLINKS = 1, TDF_USE_HICON_MAIN = 2, TDF_ALLOW_DIALOG_CANCELLATION = 8,
       TDF_VERIFICATION_FLAG_CHECKED = 0x100, TDF_SHOW_PROGRESS_BAR = 0x200, TDF_SHOW_MARQUEE_PROGRESS_BAR = 0x400,
       TDF_CALLBACK_TIMER = 0x800, TDF_NO_DEFAULT_RADIO_BUTTON = 0x4000 };
enum { TDN_CREATED = 0, TDN_BUTTON_CLICKED = 2, TDN_TIMER = 4, TDN_DESTROYED = 5, TDN_RADIO_BUTTON_CLICKED = 6,
       TDN_DIALOG_CONSTRUCTED = 7, TDN_VERIFICATION_CLICKED = 8 };
enum { WM_CLOSE = 0x10, WM_USER = 0x400, TDM_NAVIGATE_PAGE = WM_USER + 101, TDM_CLICK_BUTTON, TDM_SET_MARQUEE_PROGRESS_BAR,
       TDM_SET_PROGRESS_BAR_STATE, TDM_SET_PROGRESS_BAR_RANGE, TDM_SET_PROGRESS_BAR_POS, TDM_SET_PROGRESS_BAR_MARQUEE,
       TDM_SET_ELEMENT_TEXT, TDM_CLICK_RADIO_BUTTON = WM_USER + 110, TDM_ENABLE_BUTTON, TDM_ENABLE_RADIO_BUTTON,
       TDM_CLICK_VERIFICATION, TDM_UPDATE_ELEMENT_TEXT, TDM_SET_BUTTON_ELEVATION_REQUIRED_STATE, TDM_UPDATE_ICON };
enum { IDOK = 1, IDCANCEL = 2, IDRETRY = 4, IDYES = 6, IDNO = 7, IDCLOSE = 8 };
#define S_OK 0u
#define S_FALSE 1u
#define E_INVALIDARG 0x80070057u
#define E_OUTOFMEMORY 0x8007000Eu
enum { TIMER_MS = 200, SLICE_MS = 20 };

typedef struct Dlg {
    uint64_t hwnd;
    uint32_t flags;
    char title[512], text[4][4096];  // text: TDE_CONTENT 0, EXPANDED_INFORMATION 1, FOOTER 2, MAIN_INSTRUCTION 3
    struct { int id, enabled; char text[256]; } b[3];
    int nb, cancel_id;               // cancel_id: what Esc / closing gives (0: not allowed)
    struct { int id; char text[256]; } r[16];
    int nr, radio, checked;          // radio: the selected id (0: none)
    char verify[512];
    int lo, hi, pos, state, marquee, level;
    int click;                       // a TDM_CLICK_BUTTON to act on (0: none)
    int dirty;
    struct Dlg *next;
} Dlg;
static pthread_mutex_t DL = PTHREAD_MUTEX_INITIALIZER;
static Dlg *DLGS;
static uint64_t NEXT_HWND = 0x7d000000;  // apart from user32's windows (0x10010 + 4 n)

static void text_of(uint64_t ws, char *out, size_t n, int strip_links) {  // UTF-16 (NULL: empty) to UTF-8
    out[0] = 0;
    if (!ws) return;
    if (ws < 0x10000) {
        fprintf(stderr, "unimplemented import comctl32.dll!TaskDialogIndirect with a string resource (#%u)\n", (unsigned)ws);
        exit(9);
    }
    if (!utf16_to_utf8(ws, out, n)) out[0] = 0;
    if (!strip_links) return;
    char *w = out;  // <a href="...">text</a> -> text
    for (const char *s = out; *s;) {
        if (*s == '<' && (s[1] == 'a' || s[1] == 'A' || (s[1] == '/' && (s[2] == 'a' || s[2] == 'A')))) {
            const char *e = strchr(s, '>');
            if (e) { s = e + 1; continue; }
        }
        *w++ = *s++;
    }
    *w = 0;
}
static int level_of(uint64_t icon, int hicon) {
    if (hicon) return kCFUserNotificationNoteAlertLevel;
    uint16_t i = (uint16_t)icon;  // TD_WARNING_ICON -1, TD_ERROR_ICON -2, TD_INFORMATION_ICON -3, TD_SHIELD_ICON -4
    return icon >= 0x10000 ? kCFUserNotificationNoteAlertLevel : i == 0xFFFE ? kCFUserNotificationStopAlertLevel
         : i == 0xFFFF ? kCFUserNotificationCautionAlertLevel : kCFUserNotificationNoteAlertLevel;
}
static CFStringRef cfs(const char *s) { return CFStringCreateWithCString(NULL, s, kCFStringEncodingUTF8); }
static void put(CFMutableDictionaryRef d, CFStringRef k, const char *s) {
    if (!s || !*s) return;
    CFStringRef v = cfs(s);
    if (v) CFDictionarySetValue(d, k, v), CFRelease(v);
}
static CFDictionaryRef dict_of(Dlg *d) {  // DL held
    CFMutableDictionaryRef m = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    put(m, kCFUserNotificationAlertHeaderKey, d->text[3][0] ? d->text[3] : d->title);
    char msg[16384];
    snprintf(msg, sizeof msg, "%s%s%s%s%s", d->text[0], d->text[0][0] && d->text[1][0] ? "\n\n" : "", d->text[1],
             (d->text[0][0] || d->text[1][0]) && d->text[2][0] ? "\n\n" : "", d->text[2]);
    put(m, kCFUserNotificationAlertMessageKey, msg);
    CFStringRef keys[3] = {kCFUserNotificationDefaultButtonTitleKey, kCFUserNotificationAlternateButtonTitleKey,
                           kCFUserNotificationOtherButtonTitleKey};
    for (int i = 0; i < d->nb; i++) put(m, keys[i], d->b[i].text);
    if (d->flags & (TDF_SHOW_PROGRESS_BAR | TDF_SHOW_MARQUEE_PROGRESS_BAR)) {
        if (d->marquee) CFDictionarySetValue(m, kCFUserNotificationProgressIndicatorValueKey, kCFBooleanTrue);
        else {
            double v = d->hi > d->lo ? (double)(d->pos - d->lo) / (d->hi - d->lo) : 0;
            v = v < 0 ? 0 : v > 1 ? 1 : v;
            CFNumberRef n = CFNumberCreate(NULL, kCFNumberDoubleType, &v);
            CFDictionarySetValue(m, kCFUserNotificationProgressIndicatorValueKey, n), CFRelease(n);
        }
    }
    if (d->verify[0]) {
        CFStringRef v = cfs(d->verify);
        CFArrayRef a = CFArrayCreate(NULL, (const void **)&v, 1, &kCFTypeArrayCallBacks);
        CFDictionarySetValue(m, kCFUserNotificationCheckBoxTitlesKey, a), CFRelease(a), CFRelease(v);
    }
    if (d->nr) {
        CFMutableArrayRef a = CFArrayCreateMutable(NULL, d->nr, &kCFTypeArrayCallBacks);
        for (int i = 0; i < d->nr; i++) { CFStringRef v = cfs(d->r[i].text); CFArrayAppendValue(a, v); CFRelease(v); }
        CFDictionarySetValue(m, kCFUserNotificationPopUpTitlesKey, a), CFRelease(a);
    }
    return m;
}
static CFOptionFlags flags_of(Dlg *d) {  // DL held
    CFOptionFlags f = (CFOptionFlags)d->level;
    if (d->checked) f |= CFUserNotificationCheckBoxChecked(0);
    for (int i = 0; i < d->nr; i++)
        if (d->r[i].id == d->radio) f |= CFUserNotificationPopUpSelection(i);
    return f;
}
static uint32_t notify(CPU *c, uint64_t cb, uint64_t data, Dlg *d, uint32_t note, uint64_t wp) {
    if (!cb) return S_OK;
    uint64_t a[5] = {d->hwnd, note, wp, 0, data};
    return (uint32_t)call_guest(c, cb, 5, a);
}
static Dlg *find(uint64_t hwnd) {  // DL held
    Dlg *d = DLGS;
    while (d && d->hwnd != hwnd) d = d->next;
    return d;
}
static int button_index(Dlg *d, int id) {
    for (int i = 0; i < d->nb; i++)
        if (d->b[i].id == id) return i;
    return -1;
}

// A message to a task dialog's HWND (user32.c SendMessageW for HWNDs that aren't its windows): *handled 0 if hwnd
// isn't a task dialog.
__attribute__((visibility("default"))) uint64_t comctl32_dialog_send(CPU *c, uint64_t hwnd, uint32_t msg, uint64_t wp,
                                                                      uint64_t lp, int *handled) {
    (void)c;
    pthread_mutex_lock(&DL);
    Dlg *d = find(hwnd);
    *handled = d != NULL;
    uint64_t r = 0;
    if (d) switch (msg) {
    case TDM_NAVIGATE_PAGE:
        fprintf(stderr, "unimplemented import comctl32.dll!TaskDialogIndirect TDM_NAVIGATE_PAGE\n");
        exit(9);
    case WM_CLOSE: if (d->cancel_id) d->click = IDCANCEL; break;
    case TDM_CLICK_BUTTON: d->click = (int)wp; break;
    case TDM_SET_MARQUEE_PROGRESS_BAR: d->marquee = wp != 0, d->dirty = 1; r = 1; break;
    case TDM_SET_PROGRESS_BAR_STATE: r = (uint64_t)d->state, d->state = (int)wp; break;  // previous state
    case TDM_SET_PROGRESS_BAR_RANGE:
        r = (uint64_t)((uint32_t)(uint16_t)d->lo | (uint32_t)(uint16_t)d->hi << 16);  // previous range
        d->lo = (uint16_t)lp, d->hi = (uint16_t)(lp >> 16), d->dirty = 1;
        break;
    case TDM_SET_PROGRESS_BAR_POS: r = (uint64_t)d->pos; if (d->pos != (int)wp) d->pos = (int)wp, d->dirty = 1; break;
    case TDM_SET_PROGRESS_BAR_MARQUEE: d->marquee = wp != 0, d->dirty = 1; r = 1; break;
    case TDM_SET_ELEMENT_TEXT:
    case TDM_UPDATE_ELEMENT_TEXT:
        if (wp < 4) {
            char t[4096];
            text_of(lp, t, sizeof t, (d->flags & TDF_ENABLE_HYPERLINKS) != 0);
            if (strcmp(t, d->text[wp])) strcpy(d->text[wp], t), d->dirty = 1;
            r = 1;
        }
        break;
    case TDM_CLICK_RADIO_BUTTON: d->radio = (int)wp, d->dirty = 1; break;
    case TDM_ENABLE_BUTTON: { int i = button_index(d, (int)wp); if (i >= 0) d->b[i].enabled = lp != 0; break; }
    case TDM_CLICK_VERIFICATION: d->checked = wp != 0, d->dirty = 1; break;
    case TDM_UPDATE_ICON: if (wp == 0) d->level = level_of(lp, (d->flags & TDF_USE_HICON_MAIN) != 0), d->dirty = 1; break;
    default: break;  // TDM_ENABLE_RADIO_BUTTON, TDM_SET_BUTTON_ELEVATION_REQUIRED_STATE, window messages: taken
    }
    pthread_mutex_unlock(&DL);
    return r;
}

static uint64_t now_ms(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000; }
static CFUserNotificationRef show(Dlg *d) {
    pthread_mutex_lock(&DL);
    CFDictionaryRef m = dict_of(d);
    CFOptionFlags f = flags_of(d);
    d->dirty = 0;
    pthread_mutex_unlock(&DL);
    SInt32 err = 0;
    CFUserNotificationRef n = CFUserNotificationCreate(NULL, 0, f, &err, m);
    CFRelease(m);
    return n;
}

// TaskDialogIndirect(TASKDIALOGCONFIG *, int *button, int *radio button, BOOL *verification checked) -> HRESULT.
// TASKDIALOGCONFIG and TASKDIALOG_BUTTON are packed (pshpack1): cbSize @0 (160), hwndParent @4, hInstance @12,
// dwFlags @20, dwCommonButtons @24, pszWindowTitle @28, pszMainIcon @36, pszMainInstruction @44, pszContent @52,
// cButtons @60, pButtons @64, nDefaultButton @72, cRadioButtons @76, pRadioButtons @80, nDefaultRadioButton @88,
// pszVerificationText @92, pszExpandedInformation @100, pszExpandedControlText @108, pszCollapsedControlText @116,
// pszFooterIcon @124, pszFooter @132, pfCallback @140, lpCallbackData @148, cxWidth @156; a button: id @0, text @4.
static void task_dialog(CPU *c, uint64_t sp) {
    uint64_t cfg = ARG(0);
    if (!cfg || rd32(cfg) != 160) return ret_i32(c, E_INVALIDARG);
    Dlg *d = calloc(1, sizeof *d);
    if (!d) return ret_i32(c, E_OUTOFMEMORY);
    d->flags = rd32(cfg + 20);
    int links = (d->flags & TDF_ENABLE_HYPERLINKS) != 0;
    text_of(rd64(cfg + 28), d->title, sizeof d->title, 0);
    text_of(rd64(cfg + 52), d->text[0], sizeof d->text[0], links);
    text_of(rd64(cfg + 100), d->text[1], sizeof d->text[1], links);
    text_of(rd64(cfg + 132), d->text[2], sizeof d->text[2], links);
    text_of(rd64(cfg + 44), d->text[3], sizeof d->text[3], 0);
    text_of(rd64(cfg + 92), d->verify, sizeof d->verify, 0);
    d->level = level_of(rd64(cfg + 36), (d->flags & TDF_USE_HICON_MAIN) != 0);
    d->checked = (d->flags & TDF_VERIFICATION_FLAG_CHECKED) != 0;
    d->hi = 100, d->state = 1, d->marquee = (d->flags & TDF_SHOW_MARQUEE_PROGRESS_BAR) != 0;
    if (!d->title[0]) snprintf(d->title, sizeof d->title, "as64mac");  // Windows: the program's file name
    // the buttons: the custom ones, then the common ones in Windows' order
    struct { int id; char text[256]; } all[16];
    int n = 0;
    uint32_t nc = rd32(cfg + 60);
    for (uint32_t i = 0; i < nc && n < 16; i++) {
        uint64_t b = rd64(cfg + 64) + 12 * (uint64_t)i;
        all[n].id = (int32_t)rd32(b);
        text_of(rd64(b + 4), all[n].text, sizeof all[n].text, 0);
        char *nl = strchr(all[n].text, '\n');  // a command link's note
        if (nl) *nl = 0;
        n++;
    }
    static const struct { uint32_t bit; int id; const char *text; } COMMON[] = {
        {1, IDOK, "OK"}, {2, IDYES, "Yes"}, {4, IDNO, "No"}, {0x10, IDRETRY, "Retry"}, {8, IDCANCEL, "Cancel"}, {0x20, IDCLOSE, "Close"}};
    for (int i = 0; i < 6 && n < 16; i++)
        if (rd32(cfg + 24) & COMMON[i].bit) all[n].id = COMMON[i].id, snprintf(all[n].text, sizeof all[n].text, "%s", COMMON[i].text), n++;
    if (!n) all[0].id = IDOK, snprintf(all[0].text, sizeof all[0].text, "OK"), n = 1;  // none given: OK, as Windows
    if (n > 3) {
        fprintf(stderr, "unimplemented import comctl32.dll!TaskDialogIndirect with %d buttons (the alert has 3)\n", n);
        exit(9);
    }
    int def = (int32_t)rd32(cfg + 72), first = 0;
    for (int i = 0; i < n; i++)
        if (all[i].id == def) first = i;
    d->nb = n;
    int order[3], m = 0;  // the default button first: the alert's default (Return) button
    order[m++] = first;
    for (int i = 0; i < n; i++)
        if (i != first) order[m++] = i;
    for (int i = 0; i < n; i++) {
        int k = order[i];
        d->b[i].id = all[k].id, d->b[i].enabled = 1;
        memcpy(d->b[i].text, all[k].text, sizeof d->b[i].text);
        if (all[k].id == IDCANCEL) d->cancel_id = IDCANCEL;
    }
    if (d->flags & TDF_ALLOW_DIALOG_CANCELLATION) d->cancel_id = IDCANCEL;
    uint32_t nr = rd32(cfg + 76);
    for (uint32_t i = 0; i < nr && i < 16; i++) {
        uint64_t b = rd64(cfg + 80) + 12 * (uint64_t)i;
        d->r[i].id = (int32_t)rd32(b);
        text_of(rd64(b + 4), d->r[i].text, sizeof d->r[i].text, 0);
        d->nr++;
    }
    if (d->nr && !(d->flags & TDF_NO_DEFAULT_RADIO_BUTTON)) {
        int dr = (int32_t)rd32(cfg + 88);
        d->radio = d->r[0].id;
        for (int i = 0; i < d->nr; i++)
            if (d->r[i].id == dr) d->radio = dr;
    }
    uint64_t cb = rd64(cfg + 140), data = rd64(cfg + 148);
    pthread_mutex_lock(&DL);
    d->hwnd = NEXT_HWND, NEXT_HWND += 4, d->next = DLGS, DLGS = d;
    pthread_mutex_unlock(&DL);
    fprintf(stderr, "[as64mac] TaskDialog \"%s\": %s\n", d->title, d->text[3][0] ? d->text[3] : d->text[0]);

    CFUserNotificationRef note = show(d);
    int result = 0;
    if (!note) result = -1;
    else {
        notify(c, cb, data, d, TDN_DIALOG_CONSTRUCTED, 0);
        notify(c, cb, data, d, TDN_CREATED, 0);
    }
    uint64_t t0 = now_ms(), last = t0;
    while (note && !result) {
        CFOptionFlags rf = 0;
        if (!CFUserNotificationReceiveResponse(note, SLICE_MS / 1000.0, &rf)) {  // pressed (the alert is gone)
            CFRelease(note), note = NULL;
            int resp = (int)(rf & 3), id = 0;
            pthread_mutex_lock(&DL);
            int checked = (rf & CFUserNotificationCheckBoxChecked(0)) != 0, was_checked = d->checked;
            int ri = (int)((rf >> 24) & 0xff), radio = d->nr && ri < d->nr ? d->r[ri].id : d->radio, was_radio = d->radio;
            d->checked = checked, d->radio = radio;
            if (resp == kCFUserNotificationCancelResponse) id = d->cancel_id;
            else if (resp < d->nb && d->b[resp].enabled) id = d->b[resp].id;
            pthread_mutex_unlock(&DL);
            if (radio != was_radio) notify(c, cb, data, d, TDN_RADIO_BUTTON_CLICKED, (uint64_t)radio);
            if (checked != was_checked) notify(c, cb, data, d, TDN_VERIFICATION_CLICKED, (uint64_t)checked);
            if (id && notify(c, cb, data, d, TDN_BUTTON_CLICKED, (uint64_t)id) != S_FALSE) { result = id; break; }
            note = show(d);  // the callback kept it open (or the button was disabled): back
            if (!note) { result = -1; break; }
            continue;
        }
        obj_main_pump();  // the window calls other threads hand the main thread (as a blocked kernel wait runs them)
        uint64_t t = now_ms();
        if ((d->flags & TDF_CALLBACK_TIMER) && t - last >= TIMER_MS) {
            last = t;
            if (notify(c, cb, data, d, TDN_TIMER, t - t0) == S_FALSE) t0 = t;  // S_FALSE restarts the count
        }
        pthread_mutex_lock(&DL);
        int click = d->click;
        d->click = 0;
        pthread_mutex_unlock(&DL);
        if (click && notify(c, cb, data, d, TDN_BUTTON_CLICKED, (uint64_t)click) != S_FALSE) { result = click; break; }
        pthread_mutex_lock(&DL);
        int dirty = d->dirty;
        CFDictionaryRef m = dirty ? dict_of(d) : NULL;
        CFOptionFlags f = flags_of(d);
        d->dirty = 0;
        pthread_mutex_unlock(&DL);
        if (m) CFUserNotificationUpdate(note, 0, f, m), CFRelease(m);
    }
    if (note) CFUserNotificationCancel(note), CFRelease(note);
    if (result > 0) notify(c, cb, data, d, TDN_DESTROYED, 0);
    pthread_mutex_lock(&DL);
    for (Dlg **p = &DLGS; *p; p = &(*p)->next)
        if (*p == d) { *p = d->next; break; }
    pthread_mutex_unlock(&DL);
    if (result > 0) {
        if (ARG(1)) wr32(ARG(1), (uint32_t)result);
        if (ARG(2)) wr32(ARG(2), (uint32_t)d->radio);
        if (ARG(3)) wr32(ARG(3), (uint32_t)d->checked);
    }
    free(d);
    ret_i32(c, result > 0 ? S_OK : E_OUTOFMEMORY);  // the alert couldn't be shown
}
HOST_NAMED(comctl32, TaskDialogIndirect, "TaskDialogIndirect") { task_dialog(c, sp); }
__attribute__((constructor)) static void comctl32_ordinals(void) { rt_register_ordinal("comctl32.dll", 345, "TaskDialogIndirect"); }
