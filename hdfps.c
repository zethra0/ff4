/*
 * FF4 HD Mod - version.dll proxy for FINAL FANTASY IV (3D Remake), Steam appid 312750
 * Copyright (C) 2026 zethra0
 *
 * This program is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, version 3.
 * This program is distributed WITHOUT ANY WARRANTY. See the LICENSE file or <https://www.gnu.org/licenses/>.
 *
 *  1. Frame rate: extra interpolated frames between game ticks (fps.inc); world map / cutscenes optionally at 30.
 *  2. Font:       raises the glyph-cache resolution multiplier (hard-coded to 2 = 720p) to match the screen height.
 *  3. Icons / UI: replaces the button icons and the interface textures with high-resolution versions (hdtex\*.hdt, hdtex\ui\*.hdt).
 *  4. Window:     sets the game's window size to the monitor's native resolution (Auto=1).
 *  5. Debug menu: optional hotkey (DebugMenuKey) for the developers' menu that is still compiled into the game.
 *
 * No hard-coded addresses: every patch point is located by a byte signature (with wildcards for relocated
 * addresses) inside FF4.exe's code; if a signature is not found that feature is disabled and the game runs
 * unmodified. Everything runs under SEH. Nothing on disk is modified except the window size in FF4.ini.
 */
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <intrin.h>
#include <math.h>
#pragma comment(lib, "winmm.lib")

#include "fwd.h"

/* ------------------------------------------------------------------ globals */
static char g_dir[MAX_PATH];          /* folder of this DLL (= game folder) */
static char g_ini[MAX_PATH];
static char g_capdir[MAX_PATH];
static int g_glhooks;
static int g_autoall = 1;   /* [hdmod] Auto=1 : everything is chosen automatically for the user's monitor */
static int  g_devtools, g_dump, g_tex_idx, g_logn;
static FILE* g_log;
static CRITICAL_SECTION g_cs;

static void L(const char* f, ...)
{
    va_list a;
    if (!g_log) return;
    va_start(a, f);
    EnterCriticalSection(&g_cs);
    vfprintf(g_log, f, a); fputc('\n', g_log); fflush(g_log);
    LeaveCriticalSection(&g_cs);
    va_end(a);
}

/* ------------------------------------------------------------------ signature scan */
static int hexval(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }

/* pattern: "8B 1D ?? ?? ?? ?? 0F AF" ; returns address of first match or NULL */
static BYTE* scan(BYTE* lo, size_t len, const char* pat)
{
    int bytes[96], mask[96], n = 0;
    const char* p = pat;
    size_t i, j;
    while (*p && n < 96) {
        while (*p == ' ') p++;
        if (!*p) break;
        if (p[0] == '?') { bytes[n] = 0; mask[n++] = 0; p += (p[1] == '?') ? 2 : 1; }
        else { bytes[n] = hexval(p[0]) * 16 + hexval(p[1]); mask[n++] = 1; p += 2; }
    }
    if (n == 0 || len < (size_t)n) return NULL;
    for (i = 0; i + n <= len; i++) {
        if (mask[0] && lo[i] != bytes[0]) continue;
        for (j = 1; j < (size_t)n; j++) if (mask[j] && lo[i + j] != bytes[j]) break;
        if (j == (size_t)n) return lo + i;
    }
    return NULL;
}

static BYTE* g_text; static size_t g_textlen;
static void find_text(void)
{
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);
    IMAGE_DOS_HEADER* dh = (IMAGE_DOS_HEADER*)base;
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + dh->e_lfanew);
    IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt);
    int i;
    for (i = 0; i < nt->FileHeader.NumberOfSections; i++, s++)
        if (s->Characteristics & IMAGE_SCN_CNT_CODE) { g_text = base + s->VirtualAddress; g_textlen = s->Misc.VirtualSize; return; }
}


/* ------------------------------------------------------------------ GL entry-point hooks (generated) */
typedef void (WINAPI *PFN_GetIntegerv)(unsigned, int*);
static PFN_GetIntegerv p_GetIntegerv;
static int patch_iat_mod(HMODULE hm, const char* dll, const char* fn, void* hook, void** orig);
static int gl_on_call(int id, const void* args, int n);
static void do_capture(const char* outpath);
static int gl_fake_ret(int id) { (void)id; return 0; }
#include "gl_hooks.inc"

typedef struct { DWORD crc, uw, uh, scale, cw, ch; char path[MAX_PATH]; BYTE* data; int failed; } HDTEX;
static HDTEX g_tex[64]; static int g_ntex;

static DWORD g_crctab[256]; static int g_crcinit;
static DWORD crc32buf(const BYTE* p, size_t n)
{
    DWORD c = 0xFFFFFFFFu; size_t i;
    if (!g_crcinit) { DWORD k, j; for (k = 0; k < 256; k++) { DWORD x = k; for (j = 0; j < 8; j++) x = (x & 1) ? 0xEDB88320u ^ (x >> 1) : x >> 1; g_crctab[k] = x; } g_crcinit = 1; }
    for (i = 0; i < n; i++) c = g_crctab[(c ^ p[i]) & 255] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static void load_hdtex_index(const char* sub)
{
    char pat[MAX_PATH]; WIN32_FIND_DATAA fd; HANDLE h;
    _snprintf(pat, sizeof pat, "%s\\hdtex\\%s*.hdt", g_dir, sub);
    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        char fn[MAX_PATH]; FILE* f; DWORD hdr[7];
        if (g_ntex >= 64) break;
        _snprintf(fn, sizeof fn, "%s\\hdtex\\%s%s", g_dir, sub, fd.cFileName);
        f = fopen(fn, "rb"); if (!f) continue;
        if (fread(hdr, 4, 7, f) == 7 && hdr[0] == 0x31544448u /* 'HDT1' */ && hdr[4] >= 1 && hdr[4] <= 8 && hdr[5] > 0 && hdr[6] > 0 && hdr[5] <= hdr[2] && hdr[6] <= hdr[3]) {
            HDTEX* t = &g_tex[g_ntex++];
            t->crc = hdr[1]; t->uw = hdr[2]; t->uh = hdr[3]; t->scale = hdr[4]; t->cw = hdr[5]; t->ch = hdr[6];
            strcpy(t->path, fn); t->data = NULL; t->failed = 0;
            L("hd texture: %s crc=%08x %ux%u x%u", fd.cFileName, t->crc, t->uw, t->uh, t->scale);
        }
        fclose(f);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

static BYTE* hdtex_data(HDTEX* t)
{
    FILE* f; size_t n;
    if (t->data) return t->data;
    if (t->failed) return NULL;
    n = (size_t)t->cw * t->scale * t->ch * t->scale * 4;
    f = fopen(t->path, "rb");
    if (f) { t->data = (BYTE*)malloc(n); if (t->data) { fseek(f, 28, SEEK_SET); if (fread(t->data, 1, n, f) != n) { free(t->data); t->data = NULL; } } fclose(f); }
    if (!t->data) t->failed = 1;
    return t->data;
}

static void dump_tga(int w, int h, const void* px)
{
    char p[MAX_PATH]; FILE* f; unsigned char hdr[18]; const unsigned char* s = (const unsigned char*)px; int i, n = w * h; unsigned char* o;
    _snprintf(p, sizeof p, "%s/tex_%04d_%dx%d.tga", g_capdir, g_tex_idx++, w, h);
    f = fopen(p, "wb"); if (!f) return;
    memset(hdr, 0, 18); hdr[2] = 2; hdr[12] = w & 255; hdr[13] = w >> 8; hdr[14] = h & 255; hdr[15] = h >> 8; hdr[16] = 32; hdr[17] = 8 | 32;
    fwrite(hdr, 1, 18, f);
    o = (unsigned char*)malloc((size_t)n * 4);
    if (o) { for (i = 0; i < n; i++) { o[i * 4] = s[i * 4 + 2]; o[i * 4 + 1] = s[i * 4 + 1]; o[i * 4 + 2] = s[i * 4]; o[i * 4 + 3] = s[i * 4 + 3]; } fwrite(o, 1, (size_t)n * 4, f); free(o); }
    fclose(f);
}

static int try_replace(unsigned t, int lv, int ifmt, int w, int h, int b, unsigned fmt, unsigned ty, const void* px)
{
    int i, maxtex = 0;
    if (!g_ntex || t != 0x0DE1 || lv != 0 || ifmt != 0x1908 || fmt != 0x1908 || ty != 0x1401 || !px || b) return 0;
    for (i = 0; i < g_ntex; i++) {
        HDTEX* x = &g_tex[i];
        if ((int)x->uw != w || (int)x->uh != h) continue;
        if (crc32buf((const BYTE*)px, (size_t)w * h * 4) != x->crc) continue;
        {
            BYTE* src = hdtex_data(x); BYTE* out; int nw = w * x->scale, nh = h * x->scale; unsigned y; size_t rowin = (size_t)x->cw * x->scale * 4;
            if (!src) return 0;
            if (p_GetIntegerv) p_GetIntegerv(0x0D33, &maxtex);
            if (maxtex && (nw > maxtex || nh > maxtex)) { L("hd texture %08x skipped: needs %d, GL max %d", x->crc, nw > nh ? nw : nh, maxtex); return 0; }
            out = (BYTE*)calloc((size_t)nw * nh, 4);
            if (!out) return 0;
            for (y = 0; y < x->ch * x->scale; y++) memcpy(out + (size_t)y * nw * 4, src + (size_t)y * rowin, rowin);
            o_glTexImage2D(t, lv, ifmt, nw, nh, b, fmt, ty, out);
            free(out);
            L("hd texture applied: %08x %dx%d -> %dx%d", x->crc, w, h, nw, nh);
            return 1;
        }
    }
    return 0;
}


/* ------------------------------------------------------------------ fps module (recording + pacing) */
#include "fps.inc"

static int gl_on_call(int id, const void* args, int n)
{
    if (id == GLI_glTexImage2D) {
        const unsigned* a = (const unsigned*)args;      /* target, level, internalformat, w, h, border, format, type, pixels */
        __try {
            if (g_dump && a[8] && a[2] == 0x1908 && a[6] == 0x1908 && a[7] == 0x1401 && a[1] == 0 && (int)a[3] >= 32) dump_tga((int)a[3], (int)a[4], (const void*)(size_t)a[8]);
            if (try_replace(a[0], (int)a[1], (int)a[2], (int)a[3], (int)a[4], (int)a[5], a[6], a[7], (const void*)(size_t)a[8])) return 1;
        } __except (EXCEPTION_EXECUTE_HANDLER) { L("exception in TexImage2D hook"); }
        return 0;
    }
    if (g_recording && !g_replaying) {
        __try { rec_call(id, args, n); } __except (EXCEPTION_EXECUTE_HANDLER) { g_fr[g_cur].bad = 1; }
    }
    return 0;
}

typedef void (__cdecl *PFN_SwapWindow)(void*);   static PFN_SwapWindow o_SwapWindow;
typedef void (__cdecl *PFN_Delay)(unsigned);     static PFN_Delay o_Delay;
typedef int  (__cdecl *PFN_SwapInterval)(int);   static PFN_SwapInterval o_SwapInterval;
static int cfg_vsync = -1;
static double qms_(void);
static int cur_H(void);
static int g_H, g_auto, g_hz = 60, g_swapint = 1; static double g_lastflip, g_grid0;                           /* target presentation rate; auto = never exceed the display refresh */
static LARGE_INTEGER g_qpf;
static double g_S; static int g_haveS; static int g_prev_T, g_tick_T;
static unsigned g_stat_ticks, g_stat_frames, g_j_long, g_j_short, g_j_n; static double g_stat_t0, g_lastpresent, g_logic_sum, g_logic_max, g_t_exit; static unsigned g_logic_n;
static double g_ring[80]; static int g_ringn;
static void note_present(double slot)
{
    if (g_devtools && g_ringn < 80) { double n0 = qms_(); g_ring[g_ringn++] = n0; if (g_ringn == 80) { int q; L("frame times (ms between presents):"); for (q = 1; q < 80; q++) L("  %.2f", g_ring[q] - g_ring[q-1]); } }
    double n = qms_(); if (g_lastpresent > 0 && slot > 0) { double d = n - g_lastpresent; g_j_n++; if (d > slot * 1.5) g_j_long++; else if (d < slot * 0.5) g_j_short++; } g_lastpresent = n;
}

static int g_seq_left, g_seq_n;
static void seq_capture(void)
{
    char p[MAX_PATH];
    if (!g_devtools) return;
    if (!g_seq_left) {
        char go[MAX_PATH]; _snprintf(go, sizeof go, "%s/seq.go", g_capdir);
        if (GetFileAttributesA(go) == INVALID_FILE_ATTRIBUTES) return;
        DeleteFileA(go); g_seq_left = 24; g_seq_n = 0;
    }
    _snprintf(p, sizeof p, "%s/seq_%03d.bmp", g_capdir, g_seq_n++); g_seq_left--;
    do_capture(p);
}
static double qms(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return (double)t.QuadPart * 1000.0 / (double)g_qpf.QuadPart; }
static double qms_(void) { return qms(); }
static void wait_until(double t)
{
    for (;;) {
        double n = qms();
        if (n >= t) break;
        if (t - n > 2.5) Sleep((DWORD)(t - n - 2.0)); else YieldProcessor();
    }
}

static double g_swapcost;
static void timed_swap(void* w)
{
    double t = qms(), d;
    o_SwapWindow(w);
    d = qms() - t; g_swapcost += (d - g_swapcost) * (d > g_swapcost ? 0.5 : 0.05);     /* rises fast, decays slowly */
}
static int cur_H(void)
{
    /* with vsync on a rate above the refresh rate can only be shown partially: never ask for more than the monitor can display */
    if (!g_auto && g_swapint && g_H > g_hz + 1) return g_hz;
    return g_H;
}

static int cfg_ffkey, g_ff = 1, g_ffdown, g_ffidx; static int g_ffspeeds[8] = { 1, 2, 3, 4, 8, 0, 0, 0 }; static int g_ffn = 5;
static void ff_poll(void)
{
    SHORT ks; DWORD pid = 0; HWND fg;
    if (g_devtools) { char fp[MAX_PATH]; FILE* f; _snprintf(fp, sizeof fp, "%s/ff.set", g_capdir); f = fopen(fp, "r"); if (f) { int v = 1; if (fscanf(f, "%d", &v) == 1 && v >= 1 && v <= 32) g_ff = v; fclose(f); DeleteFileA(fp); L("fast-forward (dev) x%d", g_ff); } }
    if (!cfg_ffkey) return;
    fg = GetForegroundWindow(); if (fg) GetWindowThreadProcessId(fg, &pid);
    if (pid != GetCurrentProcessId()) { g_ffdown = 0; return; }
    ks = GetAsyncKeyState(cfg_ffkey);
    if (ks & 0x8000) { if (!g_ffdown) { g_ffdown = 1; g_ffidx = (g_ffidx + 1) % g_ffn; g_ff = g_ffspeeds[g_ffidx]; L("fast-forward x%d", g_ff); } }
    else g_ffdown = 0;
}
static int g_hudlog; static unsigned g_hudtick;
static void fps_hudlog(FRAME* C, FRAME* P, PAIRS* pr)
{
    int i, any = 0; g_hudtick++;
    for (i = 0; i < C->n; i++) {
        RC* r = &C->c[i];
        if (r->id == GLI_glDrawArrays && (r->flags & 1)) {
            const DRAWHDR* hc = (const DRAWHDR*)(C->data + r->off); const float* fc; double dx, dy;
            if (!(hc->narr && hc->a[0].kind == 0 && hc->a[0].type == 5126 && hc->count)) continue;
            fc = (const float*)(C->data + hc->a[0].off);
            if (pr->link[i] >= 0 && pr->ok[i]) {
                const DRAWHDR* hp = (const DRAWHDR*)(P->data + P->c[pr->link[i]].off); const float* fp = (const float*)(P->data + hp->a[0].off);
                dx = fc[0] - fp[0]; dy = fc[1] - fp[1];
                if (dx > 0.5 || dx < -0.5 || dy > 0.5 || dy < -0.5) { L("HUD t=%u i=%d cnt=%u tex=%u at=(%.0f,%.0f) d=(%.1f,%.1f) paired", g_hudtick, i, hc->count, hc->tex, fc[0], fc[1], dx, dy); any = 1; }
            } else { L("HUD t=%u i=%d cnt=%u tex=%u at=(%.0f,%.0f) UNPAIRED", g_hudtick, i, hc->count, hc->tex, fc[0], fc[1]); any = 1; }
        }
    }
    {   int unp = 0, d3 = 0; char buf[256]; int bl = 0; buf[0] = 0;
        for (i = 0; i < C->n; i++) {
            RC* r = &C->c[i];
            if (r->id == GLI_glDrawArrays && !(r->flags & 1)) {
                const DRAWHDR* hc = (const DRAWHDR*)(C->data + r->off); if (hc->count == 0) continue; d3++;
                if (!(pr->link[i] >= 0 && pr->ok[i]) && hc->count > 6) { unp++; if (bl < 220) bl += _snprintf(buf + bl, sizeof buf - bl, " (%u,%u)", hc->count, hc->tex); }
            }
        }
        if (unp) { L("UNP3D t=%u d3=%d unp=%d:%s", g_hudtick, d3, unp, buf); any = 1;
            if (g_hudtick % 40 == 7) {   /* occasional full listing of both frames' 3D draw sequences to see why pairing fails */
                int k; char sb[1800]; int sl = 0;
                sl += _snprintf(sb + sl, sizeof sb - sl, "C:");
                for (k = 0; k < C->n && sl < 880; k++) if (C->c[k].id == GLI_glDrawArrays && !(C->c[k].flags & 1)) { const DRAWHDR* q = (const DRAWHDR*)(C->data + C->c[k].off); if (q->count) sl += _snprintf(sb + sl, sizeof sb - sl, " %u/%u%s", q->count, q->tex, (pr->link[k] >= 0 && pr->ok[k]) ? "" : "!"); }
                L("UNP3D-LIST %s", sb); sl = 0; sl += _snprintf(sb + sl, sizeof sb - sl, "P:");
                for (k = 0; k < P->n && sl < 880; k++) if (P->c[k].id == GLI_glDrawArrays && !(P->c[k].flags & 1)) { const DRAWHDR* q = (const DRAWHDR*)(P->data + P->c[k].off); if (q->count) sl += _snprintf(sb + sl, sizeof sb - sl, " %u/%u", q->count, q->tex); }
                L("UNP3D-LIST %s", sb);
            }
        }
    }
    for (i = 0; i < C->n; i++) {
        RC* r = &C->c[i];
        if (r->id == GLI_glLoadMatrixf && (r->flags == 5888 || r->flags == 5889)) {
            const float* m = (const float*)(C->data + r->off + 4);
            if (pr->link[i] >= 0 && pr->ok[i]) {
                const float* p = (const float*)(P->data + P->c[pr->link[i]].off + 4); double dd = 0; int e;
                for (e = 0; e < 16; e++) { double d = m[e] - p[e]; if (d < 0) d = -d; if (d > dd) dd = d; }
                if (dd > 0.02) { L("MAT t=%u i=%d mode=%d link=%d maxdiff=%.3f t=(%.2f %.2f %.2f) prev=(%.2f %.2f %.2f)", g_hudtick, i, r->flags, pr->link[i], dd, m[12], m[13], m[14], p[12], p[13], p[14]); any = 1; }
            } else { L("MAT t=%u i=%d mode=%d UNPAIRED t=(%.2f %.2f %.2f)", g_hudtick, i, r->flags, m[12], m[13], m[14]); any = 1; }
        }
    }
    if (any) L("HUD t=%u ---", g_hudtick);
}
static void fps_dump_frame(FRAME* C, FRAME* P, PAIRS* pr)
{
    char p[MAX_PATH]; FILE* f; int i; _snprintf(p, sizeof p, "%s/dump.txt", g_capdir); f = fopen(p, "w"); if (!f) return;
    fprintf(f, "cut=%d n=%d\n", pr->cutframe, C->n);
    for (i = 0; i < C->n; i++) {
        RC* r = &C->c[i];
        if (r->id == GLI_glDrawArrays) { const DRAWHDR* h = (const DRAWHDR*)(C->data + r->off); const float* v0 = (h->narr && h->a[0].kind == 0 && h->a[0].type == 5126 && h->count) ? (const float*)(C->data + h->a[0].off) : 0; const float* w0 = 0; if (v0 && pr->link[i] >= 0) { const DRAWHDR* hp = (const DRAWHDR*)(P->data + P->c[pr->link[i]].off); if (hp->narr && hp->count) w0 = (const float*)(P->data + hp->a[0].off); }
            fprintf(f, "%4d DRAW mode=%u cnt=%u tex=%u sig=%08x ortho=%d link=%d ok=%d v0=(%.1f %.1f %.1f) prevv0=(%.1f %.1f %.1f) fd=(%.2f %.2f %.2f %.0f)\n", i, h->mode, h->count, h->tex, r->sig, r->flags & 1, pr->link[i], pr->ok[i], v0 ? v0[0] : 0, v0 ? v0[1] : 0, v0 && h->a[0].size >= 3 ? v0[2] : 0, w0 ? w0[0] : 0, w0 ? w0[1] : 0, w0 && h->a[0].size >= 3 ? w0[2] : 0, pr->fd[i * 4], pr->fd[i * 4 + 1], pr->fd[i * 4 + 2], pr->fd[i * 4 + 3]); }
        else if (r->id == GLI_glLoadMatrixf) { const float* m = (const float*)(C->data + r->off + 4); const float* pm = pr->link[i] >= 0 ? (const float*)(P->data + P->c[pr->link[i]].off + 4) : m; fprintf(f, "%4d LoadMatrix mode=%d link=%d ok=%d  t=(%.2f %.2f %.2f) prev_t=(%.2f %.2f %.2f) r0=%.2f prev_r0=%.2f\n", i, r->flags, pr->link[i], pr->ok[i], m[12], m[13], m[14], pm[12], pm[13], pm[14], m[0], pm[0]); }
        else if (r->id == GLI_glMultMatrixf || r->id == GLI_glTranslatef || r->id == GLI_glPushMatrix || r->id == GLI_glPopMatrix || r->id == GLI_glMatrixMode || r->id == GLI_glLoadIdentity) fprintf(f, "%4d %s\n", i, gl_names[r->id]);
    }
    fclose(f);
}

static void fps_swap(void* w)
{
    { double t0 = qms(); if (g_t_exit > 0) { double l = t0 - g_t_exit; g_logic_sum += l; g_logic_n++; if (l > g_logic_max) g_logic_max = l; } }
    if (g_pairlog) g_pairlog_left = 400;
    FRAME* C = &g_fr[g_cur]; FRAME* P = &g_fr[g_cur ^ 1];
    int T = g_tick_T, K = 1, can;
    can = g_recording && !C->bad && g_have_prev && g_prev_T == T && T > 0 && T == *g_tickvar;
    if (g_devtools && g_have_prev && g_pairs.link && g_pairs.n == C->n) { char go[MAX_PATH]; _snprintf(go, sizeof go, "%s/dump.go", g_capdir); if (GetFileAttributesA(go) != INVALID_FILE_ATTRIBUTES) { DeleteFileA(go); fps_dump_frame(C, P, &g_pairs); } }
    if (cfg_cut30 && g_evflag && g_scene) {
        /* Cinematic cutscenes play on their own stages named "eNN_NN"; dialogue scenes on ordinary maps and battles are left alone.
           3 ticks in a row switch to the game's own rate, the player getting control back switches at once. */
        int cand = 0;
        __try { volatile const char* n = g_scene; cand = T == 30 && *g_evflag && n[0] == 'e' && n[1] >= '0' && n[1] <= '9' && n[2] >= '0' && n[2] <= '9'; }
        __except (EXCEPTION_EXECUTE_HANDLER) { g_evflag = NULL; }
        if (cand) { if (!g_incut && ++g_cut_ticks >= 3) { g_incut = 1; if (g_devtools) L("cutscene mode ON"); } }
        else { g_cut_ticks = 0; if (g_incut) { g_incut = 0; if (g_devtools) L("cutscene mode OFF"); } }
        if (g_incut) can = 0;
    }
    if (cfg_wm30 && g_mapname && can && T == 30) {
        /* world map = map name "fNN" (f00 overworld, f01 underworld, f02 moon); battles started there run at tick 15 and stay unlocked */
        __try { volatile const char* m = g_mapname; if (m[0] == 'f' && m[1] >= '0' && m[1] <= '9' && m[2] >= '0' && m[2] <= '9' && m[3] == 0) can = 0; }
        __except (EXCEPTION_EXECUTE_HANDLER) { g_mapname = NULL; }
    }
    ff_poll();
    if (can) { int H = cur_H(); K = g_auto ? H / T : (H + T / 2) / T; if (K > 32) K = 32; if (K < 2) can = 0; }
    if (g_ff > 1) can = 0;       /* fast-forward: show only the game's own frames */
    if (can) {
        double Pms = 1000.0 / (double)T, slot = Pms / K, now = qms(), S; int i, dirty = 0;
        S = g_haveS ? g_S : now;
        if (S < now - 2.0 * Pms) S = now;
        { double tb = qms(); g_cutwhy = 0; pairs_build(P, C, &g_pairs); tb = qms() - tb; if (tb > g_pb_max) g_pb_max = tb; if (g_cutwhy == 1) g_cut1++; else if (g_cutwhy == 2) g_cut2++; }
        if (g_devtools && g_hudlog) fps_hudlog(C, P, &g_pairs);
        if (g_auto) {
            /* Monitor-locked mode: a free-running grid with the monitor's refresh period; every grid time inside this tick's interval
               [S, S+P] gets one frame whose interpolation phase is its display time: alpha = (G-S)/P. Phase is continuous across ticks,
               so motion is perfectly even at ANY refresh rate (144, 165, 175, ...). */
            double Tv = 1000.0 / (double)g_hz, G; int guard = 0;
            if (g_grid0 <= 0) g_grid0 = now;
            G = g_grid0 + ceil((now - g_grid0) / Tv) * Tv;
            for (;;) {
                double al = (G - S) / Pms;
                if (al > 1.0 + 1e-6 || guard++ > 256) break;
                if (al > 0.0 && qms() > G + 0.5 * Tv) { G += Tv; continue; }      /* presents run slower than the grid: skip, never stretch the tick */
                if (al > 0.0) {
                    wait_until(G - 1.2);
                    { double tr = qms(); g_replaying = 1; replay_frame(C, P, &g_pairs, (float)(al < 1.0 ? al : 1.0)); g_replaying = 0; tr = qms() - tr; g_rp_sum += tr; g_rp_n++; if (tr > g_rp_max) g_rp_max = tr; }
                    seq_capture(); o_SwapWindow(w); dirty = 1; g_stat_frames++; note_present(Tv);
                }
                G += Tv;
            }
            if (!dirty) { o_SwapWindow(w); g_stat_frames++; }
            wait_until(S + Pms);
            g_S = S + Pms; g_haveS = 1; g_suppress_delay = 1; g_stat_ticks++;
            goto done_present;
        }
        for (i = 1; i < K; i++) {
            double t = S + i * slot;
            wait_until(t);
            if (qms() > t + slot * 0.9) continue;                 /* running late: drop this in-between frame */
            if (g_swapcost > 1.5 * slot && qms() + 2.0 * g_swapcost > S + Pms) continue;   /* slow presents: no room left for it and the tick's own frame */
            g_replaying = 1; replay_frame(C, P, &g_pairs, (float)i / (float)K); g_replaying = 0;
            seq_capture(); timed_swap(w); dirty = 1; g_stat_frames++; note_present(slot);
        }
        wait_until(S + Pms);
        if (dirty) { g_replaying = 1; replay_frame(C, NULL, NULL, 1.0f); g_replaying = 0; }
        seq_capture(); timed_swap(w); g_stat_frames++; note_present(slot);
        g_S = S + Pms; g_haveS = 1; g_suppress_delay = 1; g_stat_ticks++;
    done_present:;
    } else {
        seq_capture(); o_SwapWindow(w); g_haveS = 0; g_suppress_delay = 0; g_stat_frames++; g_stat_ticks++;
    }
    {   double now = qms();
        if (g_stat_t0 == 0) g_stat_t0 = now;
        if (now - g_stat_t0 >= 5000.0) {
            L("fps stats: %.1f ticks/s, %.1f frames/s (K=%d, tick rate %d, pairs cut=%d, badticks=%u why=%d rec=%d prev=%d, uneven: %u long %u short of %u; logic %.1f avg %.1f max ms; draws %d paired %d cutrot %u cutpair %u replay %.2f avg %.2f max ms pairs_build max %.2f ms amb %u)", g_stat_ticks * 1000.0 / (now - g_stat_t0), g_stat_frames * 1000.0 / (now - g_stat_t0), K, T, g_pairs.cutframe, g_bad_ticks, g_badwhy, g_recording, g_have_prev, g_j_long, g_j_short, g_j_n, g_logic_n ? g_logic_sum / g_logic_n : 0.0, g_logic_max, g_lastdraws, g_lastpaired, g_cut1, g_cut2, g_rp_n ? g_rp_sum / g_rp_n : 0.0, g_rp_max, g_pb_max, g_amb); g_amb = 0; g_cut1 = g_cut2 = 0; g_rp_sum = g_rp_max = g_pb_max = 0; g_rp_n = 0; g_j_long = g_j_short = g_j_n = 0; g_logic_sum = g_logic_max = 0; g_logic_n = 0;
            g_stat_ticks = g_stat_frames = 0; g_stat_t0 = now;
        }
    }
    if (C->bad) g_bad_ticks++;
    g_t_exit = qms();
    g_prev_T = T; g_have_prev = g_recording && !C->bad;
    g_cur ^= 1; fr_reset(&g_fr[g_cur]);
    g_tick_T = *g_tickvar;
    g_recording = (g_tick_T > 0 && (g_auto ? cur_H() / g_tick_T : (cur_H() + g_tick_T / 2) / g_tick_T) >= 2);
}

static void __cdecl h_SwapWindow(void* w)
{
    BYTE* ra = (BYTE*)_ReturnAddress();
    if (!g_fps_on || ra < g_limiter_lo || ra > g_limiter_hi) { o_SwapWindow(w); return; }
    __try { fps_swap(w); }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        L("exception in fps module -> FPS feature disabled"); g_fps_on = 0; g_recording = 0; g_suppress_delay = 0; g_replaying = 0; o_SwapWindow(w);
    }
}
static char g_savedir[MAX_PATH];
typedef HRESULT (WINAPI *PFN_SHGetFolderPathA)(HWND, int, HANDLE, DWORD, LPSTR);
static PFN_SHGetFolderPathA o_SHGetFolderPathA;
static HRESULT WINAPI h_SHGetFolderPathA(HWND hw, int csidl, HANDLE tok, DWORD fl, LPSTR path)
{
    HRESULT r = o_SHGetFolderPathA(hw, csidl, tok, fl, path);
    if (g_devtools) L("SHGetFolderPathA csidl=0x%x -> %s", csidl, path ? path : "(null)");
    if (g_savedir[0] && (csidl & 0xff) == 0x1c && path) { lstrcpynA(path, g_savedir, MAX_PATH); return S_OK; }   /* CSIDL_LOCAL_APPDATA -> the game's save/config folder lives in <that>\FF4 */
    return r;
}
static void __cdecl h_Delay(unsigned ms)
{
    BYTE* ra = (BYTE*)_ReturnAddress();
    if (g_suppress_delay && ra >= g_limiter_lo && ra <= g_limiter_hi) return;     /* tick already paced by the presentation loop */
    if (g_ff > 1 && ra >= g_limiter_lo && ra <= g_limiter_hi) ms /= (unsigned)g_ff;
    o_Delay(ms);
}
static int __cdecl h_SwapInterval(int v)
{
    g_swapint = cfg_vsync >= 0 ? cfg_vsync : v;
    L("SDL_GL_SetSwapInterval(%d)%s", v, cfg_vsync >= 0 ? " -> overridden" : "");
    return o_SwapInterval(cfg_vsync >= 0 ? cfg_vsync : v);
}

static void fps_init(void)
{
    BYTE* hit; DEVMODEA dm; int hz = 60;
    cfg_target = g_autoall ? -1 : GetPrivateProfileIntA("hdmod", "FrameRate", 0, g_ini);
    cfg_vsync = GetPrivateProfileIntA("hdmod", "VSync", -1, g_ini);
    cfg_ffkey = GetPrivateProfileIntA("hdmod", "FastForwardKey", 0, g_ini);
    if (cfg_ffkey) {
        char sp[64]; char* p; int n = 0; GetPrivateProfileStringA("hdmod", "FastForwardSpeeds", "1,2,3,4,8", sp, 64, g_ini);
        for (p = sp; *p && n < 8; ) { int v = atoi(p); if (v >= 1 && v <= 32) g_ffspeeds[n++] = v; while (*p && *p != ',') p++; if (*p == ',') p++; }
        if (n >= 2) g_ffn = n;
    }
    if (cfg_target == 0 && !cfg_ffkey) { L("fps: FrameRate=0 -> disabled"); return; }
    {   char b[32]; GetPrivateProfileStringA("hdmod", "InterpMax2D", "24", b, 32, g_ini); cfg_max2d = atof(b);
        GetPrivateProfileStringA("hdmod", "InterpMax3D", "40", b, 32, g_ini); cfg_max3d = atof(b);
        GetPrivateProfileStringA("hdmod", "CutRot", "0.45", b, 32, g_ini); cfg_cutrot = atof(b); cfg_dbg = g_devtools ? GetPrivateProfileIntA("hdmod", "Dbg", 0, g_ini) : 0;
        GetPrivateProfileStringA("hdmod", "NonRigid", "0", b, 32, g_ini); cfg_nonrigid = atof(b);
        GetPrivateProfileStringA("hdmod", "CutTrans", "0", b, 32, g_ini); cfg_cuttrans = atof(b);
        cfg_interp = GetPrivateProfileIntA("hdmod", "Interpolate", 1, g_ini); cfg_cut30 = GetPrivateProfileIntA("hdmod", "Cutscenes30fps", 1, g_ini); cfg_wm30 = GetPrivateProfileIntA("hdmod", "WorldMap30fps", 1, g_ini); g_pairlog = g_devtools && GetPrivateProfileIntA("hdmod", "PairLog", 0, g_ini); g_hudlog = g_devtools && GetPrivateProfileIntA("hdmod", "HudLog", 0, g_ini); }
    hit = scan(g_text, g_textlen, "B8 E8 03 00 00 FF 05 ?? ?? ?? ?? 99 F7 3D ?? ?? ?? ?? 2B C1");
    if (!hit) { L("fps: tick-rate signature not found -> disabled (game build differs)"); return; }
    g_tickvar = *(volatile int**)(hit + 14);
    g_limiter_lo = hit - 0x500; g_limiter_hi = hit + 0x200;
    memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
    if (EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1) hz = (int)dm.dmDisplayFrequency;
    if (g_devtools) { int fh = GetPrivateProfileIntA("hdmod", "TestRefreshHz", 0, g_ini); if (fh > 0) hz = fh; }
    if (hz % 30 == 29 || hz % 30 == 14) hz++;                    /* 59.94 -> 60, 119.88 -> 120, 143.99... (drivers report the rounded-down value) */
    g_hz = hz;
    if (cfg_target < 0) {
        /* AUTO: refresh a multiple of 30 (60/90/120/150/180/240...) -> exactly N frames per tick;
           anything else (144, 165, 175...) -> monitor-locked mode: one frame per refresh, interpolation phase = display time */
        g_auto = (hz % 30 != 0) ? 1 : 0; g_H = hz;
    } else { g_auto = 0; g_H = cfg_target ? cfg_target : 30; }
    L("fps: refresh %d Hz -> %s", hz, cfg_target < 0 ? (g_auto ? "monitor-locked mode (any refresh rate)" : "exact frames-per-tick mode") : "fixed target");
    if (g_H < 30) g_H = 30; if (g_H > 360) g_H = 360;
    QueryPerformanceFrequency(&g_qpf);
    timeBeginPeriod(1);
    if (!patch_iat_mod(GetModuleHandleA(NULL), "SDL2.dll", "SDL_GL_SwapWindow", h_SwapWindow, (void**)&o_SwapWindow) ||
        !patch_iat_mod(GetModuleHandleA(NULL), "SDL2.dll", "SDL_Delay", h_Delay, (void**)&o_Delay)) { L("fps: SDL imports not found -> disabled"); return; }
    patch_iat_mod(GetModuleHandleA(NULL), "SDL2.dll", "SDL_GL_SetSwapInterval", h_SwapInterval, (void**)&o_SwapInterval);
    g_tick_T = *g_tickvar; g_recording = (g_tick_T > 0 && (g_auto ? g_H / g_tick_T : (g_H + g_tick_T / 2) / g_tick_T) >= 2);
    g_fps_on = 1;
    L("fps: enabled, target %d Hz (display %d Hz), tick var at %p = %d, loop window %p..%p", g_H, hz, g_tickvar, g_tick_T, g_limiter_lo, g_limiter_hi);
}
/* ------------------------------------------------------------------ dev tool: frame capture */
typedef BOOL(WINAPI *PFN_SwapBuffers)(HDC);
static PFN_SwapBuffers o_SwapBuffers;
typedef void (WINAPI *PFN_ReadPixels)(int, int, int, int, unsigned, unsigned, void*);
typedef void (WINAPI *PFN_PixelStorei)(unsigned, int);
static void do_capture(const char* outpath)
{
    HMODULE gl = GetModuleHandleA("opengl32.dll");
    PFN_ReadPixels rp; PFN_PixelStorei ps; int vp[4]; int w, h; unsigned char* buf; FILE* f; BITMAPFILEHEADER bf; BITMAPINFOHEADER bi; int stride;
    if (!gl || !p_GetIntegerv) return;
    rp = (PFN_ReadPixels)GetProcAddress(gl, "glReadPixels"); ps = (PFN_PixelStorei)GetProcAddress(gl, "glPixelStorei");
    if (!rp || !ps) return;
    p_GetIntegerv(0x0BA2, vp); w = vp[2]; h = vp[3]; if (w <= 0 || h <= 0) return;
    ps(0x0D05, 1);
    buf = (unsigned char*)malloc((size_t)w * h * 3); if (!buf) return;
    rp(0, 0, w, h, 0x80E0, 0x1401, buf);
    stride = w * 3;
    memset(&bf, 0, sizeof bf); memset(&bi, 0, sizeof bi);
    bf.bfType = 0x4D42; bf.bfOffBits = sizeof bf + sizeof bi; bf.bfSize = bf.bfOffBits + stride * h;
    bi.biSize = sizeof bi; bi.biWidth = w; bi.biHeight = h; bi.biPlanes = 1; bi.biBitCount = 24;
    f = fopen(outpath, "wb"); if (f) { fwrite(&bf, sizeof bf, 1, f); fwrite(&bi, sizeof bi, 1, f); fwrite(buf, 1, (size_t)stride * h, f); fclose(f); }
    free(buf);
}
static BOOL WINAPI h_SwapBuffers(HDC dc)
{
    static DWORD lastchk; DWORD now = GetTickCount();
    if (now - lastchk > 100) {
        char req[MAX_PATH]; FILE* f; lastchk = now;
        _snprintf(req, sizeof req, "%s/cap.req", g_capdir);
        f = fopen(req, "rb");
        if (f) {
            char out[MAX_PATH]; char* e; out[0] = 0;
            fgets(out, sizeof out, f); fclose(f); remove(req);
            e = out + strlen(out); while (e > out && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ')) *--e = 0;
            if (out[0]) __try { do_capture(out); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
    }
    return o_SwapBuffers(dc);
}

/* ------------------------------------------------------------------ IAT patching */
static int patch_iat_mod(HMODULE hm, const char* dll, const char* fn, void* hook, void** orig)
{
    BYTE* base = (BYTE*)hm;
    IMAGE_DOS_HEADER* dh = (IMAGE_DOS_HEADER*)base;
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + dh->e_lfanew);
    IMAGE_DATA_DIRECTORY d = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    IMAGE_IMPORT_DESCRIPTOR* imp;
    if (!d.VirtualAddress) return 0;
    imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + d.VirtualAddress);
    for (; imp->Name; imp++) {
        IMAGE_THUNK_DATA* ot; IMAGE_THUNK_DATA* ft;
        if (_stricmp((char*)(base + imp->Name), dll)) continue;
        ot = (IMAGE_THUNK_DATA*)(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        ft = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
        for (; ot->u1.AddressOfData; ot++, ft++) {
            IMAGE_IMPORT_BY_NAME* ibn;
            if (ot->u1.Ordinal & IMAGE_ORDINAL_FLAG32) continue;
            ibn = (IMAGE_IMPORT_BY_NAME*)(base + ot->u1.AddressOfData);
            if (!strcmp((char*)ibn->Name, fn)) {
                DWORD old;
                if (!VirtualProtect(&ft->u1.Function, 4, PAGE_READWRITE, &old)) return 0;
                *orig = (void*)ft->u1.Function; ft->u1.Function = (DWORD)hook;
                VirtualProtect(&ft->u1.Function, 4, old, &old);
                return 1;
            }
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ debug-menu hotkey */
static volatile BYTE* g_keystate;     /* game's logical key-state array (13 entries) */
static int g_dbgkey = 0x70, g_anyfocus;
static DWORD WINAPI keythread(LPVOID p)
{
    int prev = 0; DWORD pid = GetCurrentProcessId();
    (void)p;
    for (;;) {
        HWND fg; DWORD fpid = 0; int down;
        Sleep(15);
        fg = GetForegroundWindow(); GetWindowThreadProcessId(fg, &fpid);
        if (fpid != pid && !g_anyfocus) { prev = 0; continue; }
        down = (GetAsyncKeyState(g_dbgkey) & 0x8000) != 0;
        if (down && !prev) {
            __try { g_keystate[11] = 1; g_keystate[2] = 1; Sleep(700); g_keystate[11] = 0; g_keystate[2] = 0; } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
        }
        prev = down;
    }
}

/* ------------------------------------------------------------------ init */

/* Auto resolution: make the game's window match the monitor's native resolution by updating [Video] in the game's own FF4.ini
   (done before the game reads it; a one-time backup FF4.ini.hdmod_backup is kept next to it). Fullscreen setting is left as the user chose. */
static void auto_resolution(void)
{
    char ini[MAX_PATH], bak[MAX_PATH]; DEVMODEA dm; int w, h, cw, ch; DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", ini, MAX_PATH);
    if (n == 0 || n > MAX_PATH - 20) return;
    strcat(ini, "\\FF4\\FF4.ini");
    memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
    if (!EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &dm) || dm.dmPelsWidth < 640 || dm.dmPelsHeight < 360) return;
    w = (int)dm.dmPelsWidth; h = (int)dm.dmPelsHeight;
    cw = GetPrivateProfileIntA("Video", "WindowWidth", 0, ini); ch = GetPrivateProfileIntA("Video", "WindowHeight", 0, ini);
    if (GetFileAttributesA(ini) == INVALID_FILE_ATTRIBUTES) { L("auto resolution: %s not found yet (first start) - skipped", ini); return; }
    if (cw == w && ch == h) { L("auto resolution: %dx%d already set", w, h); return; }
    _snprintf(bak, sizeof bak, "%s.hdmod_backup", ini);
    if (GetFileAttributesA(bak) == INVALID_FILE_ATTRIBUTES) CopyFileA(ini, bak, TRUE);
    {   char b[16];
        _snprintf(b, sizeof b, "%d", w); WritePrivateProfileStringA("Video", "WindowWidth", b, ini);
        _snprintf(b, sizeof b, "%d", h); WritePrivateProfileStringA("Video", "WindowHeight", b, ini);
    }
    L("auto resolution: window %dx%d -> %dx%d (monitor native)", cw, ch, w, h);
}

static int auto_font_scale(void)
{
    char gini[MAX_PATH]; int wh = 720, fsc = 0, v; DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", gini, MAX_PATH);
    if (n > 0 && n < MAX_PATH - 20) {
        strcat(gini, "\\FF4\\FF4.ini");
        wh = GetPrivateProfileIntA("Video", "WindowHeight", 720, gini);
        fsc = GetPrivateProfileIntA("Video", "Fullscreen", 0, gini);
    }
    if (fsc) { int sh = GetSystemMetrics(SM_CYSCREEN); if (sh > 0) wh = sh; }
    v = (int)(wh / 360.0 + 0.5); if (v < 2) v = 2; if (v > 5) v = 5;
    L("auto font scale: height %d fullscreen %d -> %d", wh, fsc, v);
    return v;
}

static void do_init(void)
{
    char sdlpath[MAX_PATH];
    HMODULE sdl; BYTE* hit;
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)((BYTE*)GetModuleHandleA(NULL) + ((IMAGE_DOS_HEADER*)GetModuleHandleA(NULL))->e_lfanew);
    (void)sdlpath;
    L("FF4HD loaded. exe base=%p timestamp=%08x imagesize=%08x", GetModuleHandleA(NULL), nt->FileHeader.TimeDateStamp, nt->OptionalHeader.SizeOfImage);
    find_text();
    if (!g_text) { L("no code section found, aborting"); return; }
    g_autoall = GetPrivateProfileIntA("hdmod", "Auto", 1, g_ini);
    L("settings mode: %s", g_autoall ? "AUTO (everything chosen for your monitor)" : "MANUAL (values from hdmod.ini)");
    if (g_autoall) auto_resolution();

    /* --- GL entry points (all hooked; used by HD icons and the fps recorder) --- */
    {
        HMODULE gl = GetModuleHandleA("opengl32.dll");
        if (gl) p_GetIntegerv = (PFN_GetIntegerv)GetProcAddress(gl, "glGetIntegerv");
        if (g_autoall || GetPrivateProfileIntA("hdmod", "HDIcons", 1, g_ini)) load_hdtex_index("");
        if (g_autoall || GetPrivateProfileIntA("hdmod", "HDInterface", 1, g_ini)) load_hdtex_index("ui\\");
        g_glhooks = gl_install();
        L("GL hooks installed: %d of %d", g_glhooks, GLI_COUNT);
    }

    /* --- separate save/config profile (SaveDir=<folder> or env HDMOD_SAVEDIR): the game keeps SAVE.BIN and FF4.ini in <SaveDir>\FF4 instead of %LOCALAPPDATA%\FF4 --- */
    {
        char sd[MAX_PATH]; sd[0] = 0;
        GetPrivateProfileStringA("hdmod", "SaveDir", "", sd, MAX_PATH, g_ini);
        if (!sd[0]) GetEnvironmentVariableA("HDMOD_SAVEDIR", sd, MAX_PATH);
        if (sd[0]) {
            lstrcpynA(g_savedir, sd, MAX_PATH); CreateDirectoryA(g_savedir, NULL);
            if (patch_iat_mod(GetModuleHandleA(NULL), "SHELL32.dll", "SHGetFolderPathA", h_SHGetFolderPathA, (void**)&o_SHGetFolderPathA)) L("SaveDir: game profile redirected to %s/FF4", g_savedir);
            else { g_savedir[0] = 0; L("SaveDir: SHGetFolderPathA import not found -> not redirected"); }
        }
    }

    /* --- dev tools --- */
    g_devtools = GetPrivateProfileIntA("hdmod", "DevTools", 0, g_ini);
    if (g_devtools) {
        char tmp[MAX_PATH];
        _snprintf(tmp, sizeof tmp, "%s\\cap", g_dir);
        GetPrivateProfileStringA("hdmod", "CapDir", tmp, g_capdir, MAX_PATH, g_ini);
        CreateDirectoryA(g_capdir, NULL);
        g_dump = GetPrivateProfileIntA("hdmod", "DumpTextures", 0, g_ini);
        if (!p_GetIntegerv) { HMODULE gl = GetModuleHandleA("opengl32.dll"); if (gl) p_GetIntegerv = (PFN_GetIntegerv)GetProcAddress(gl, "glGetIntegerv"); }
        sdl = GetModuleHandleA("SDL2.dll");
        if (sdl) patch_iat_mod(sdl, "GDI32.dll", "SwapBuffers", h_SwapBuffers, (void**)&o_SwapBuffers);
    }

    /* --- font multiplier: signature  mov ebx,[X] / imul ebx,ebx / shl ebx,12 / push ebx / call [..] --- */
    {
        int v = g_autoall ? 0 : GetPrivateProfileIntA("hdmod", "FontScale", 0, g_ini);
        hit = scan(g_text, g_textlen, "8B 1D ?? ?? ?? ?? 0F AF DB C1 E3 12 53 FF 15");
        if (!hit) L("font signature NOT found -> font scaling disabled (game build differs)");
        else {
            DWORD* fs = *(DWORD**)(hit + 2);
            __try {
                if (*fs == 2 || *fs == 4) {            /* sanity: default value is 2 */
                    if (v <= 0) v = auto_font_scale();
                    if (v >= 1 && v <= 8) { L("font scale %u -> %d (at %p)", *fs, v, fs); *fs = v; }
                } else L("font variable has unexpected value %u -> not touched", *fs);
            } __except (EXCEPTION_EXECUTE_HANDLER) { L("exception while patching font scale"); }
        }
    }

    /* --- current map name (for WorldMap30fps): GetCurrentMapName() = "lea eax,[ecx+0x2340]; ret", called on the GameData global right after "mov ecx, GameData" --- */
    {
        BYTE* acc = scan(g_text, g_textlen, "8D 81 ?? ?? 00 00 C3 CC");
        BYTE* site = scan(g_text, g_textlen, "56 8B 75 0C B9 ?? ?? ?? ?? E8");
        BYTE* tgt = site ? site + 14 + *(int*)(site + 10) : NULL;
        if (site && tgt && tgt[0] == 0x8D && tgt[1] == 0x81 && tgt[6] == 0xC3) {
            g_mapname = (const char*)(*(DWORD*)(site + 5) + *(DWORD*)(tgt + 2));
            L("map name at %p", (void*)g_mapname);
        } else L("map-name signature not found (acc=%p site=%p) -> WorldMap30fps unavailable", acc, site);
    }

    /* --- cutscene state (for Cutscenes30fps) ---
       IsEventRunning() = "mov al,[flag]; ret", asked by the field update right after "xor bl,bl";
       the event-scene loader is called as "mov ecx, SceneLoader; mov byte [SceneLoader+0x34], 0", its stage name sits at +3 */
    {
        BYTE* site = scan(g_text, g_textlen, "32 DB E8 ?? ?? ?? ?? 84 C0 74 ?? 80 BF 28 01 00 00 64");
        BYTE* tgt = site ? site + 7 + *(int*)(site + 3) : NULL;
        BYTE* ld = scan(g_text, g_textlen, "B9 ?? ?? ?? ?? C6 05 ?? ?? ?? ?? 00 E8 ?? ?? ?? ?? A0");
        if (site && tgt[0] == 0xA0 && tgt[5] == 0xC3 && ld && *(DWORD*)(ld + 7) == *(DWORD*)(ld + 1) + 0x34) {
            g_evflag = *(const BYTE**)(tgt + 1);
            g_scene = (const char*)(*(DWORD*)(ld + 1) + 3);
            L("event flag at %p, event scene at %p", (void*)g_evflag, (void*)g_scene);
        } else L("cutscene signatures not found (event=%p scene=%p) -> Cutscenes30fps unavailable", site, ld);
    }

    /* --- debug menu hotkey --- */
    {
        int k = GetPrivateProfileIntA("hdmod", "DebugMenuKey", 0, g_ini);   /* off unless the ini asks for it */
        if (k > 0) {
            BYTE* fnsig = scan(g_text, g_textlen, "56 8B F1 8B 4E 10 E8 ?? ?? ?? ?? 66 83 F8 44 74 ?? 8B 4E 10 E8 ?? ?? ?? ?? B9 84 00 00 00 66 3B C1");
            BYTE* arr = scan(g_text, g_textlen, "C6 80 ?? ?? ?? ?? 01 C7 05 ?? ?? ?? ?? 00 00 00 00 40 83 F8 0D 7C");
            if (!fnsig || !arr) L("debug-menu signatures not found (fn=%p arr=%p) -> hotkey disabled", fnsig, arr);
            else {
                g_keystate = *(volatile BYTE**)(arr + 2);
                g_dbgkey = k; g_anyfocus = GetPrivateProfileIntA("hdmod", "DebugMenuAnyFocus", 0, g_ini);
                CreateThread(NULL, 0, keythread, NULL, 0, NULL);
                L("debug menu hotkey VK=0x%x, key array at %p", k, g_keystate);
            }
        }
    }

    /* --- high frame rate --- */
    if (g_glhooks == GLI_COUNT) fps_init(); else L("fps: GL hooks incomplete -> disabled");
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD r, LPVOID x)
{
    (void)x;
    if (r == DLL_PROCESS_ATTACH) {
        char ex[MAX_PATH], sp[MAX_PATH]; char* s; int i; HMODULE vo;
        DisableThreadLibraryCalls(h);
        /* forward the 17 version.dll exports to the real system DLL */
        GetSystemWow64DirectoryA(sp, MAX_PATH); if (!sp[0]) GetSystemDirectoryA(sp, MAX_PATH);
        strcat(sp, "\\version.dll");
        vo = LoadLibraryA(sp);
        for (i = 0; i < (int)(sizeof(g_fw) / sizeof(g_fw[0])); i++) g_fw[i] = vo ? GetProcAddress(vo, g_fwnames[i]) : 0;
        /* only act inside FF4.exe (the launcher and other tools just get forwarding) */
        GetModuleFileNameA(NULL, ex, MAX_PATH); s = strrchr(ex, '\\'); s = s ? s + 1 : ex;
        if (!_stricmp(s, "FF4.exe")) {
            char path[MAX_PATH]; char* q;
            InitializeCriticalSection(&g_cs);
            GetModuleFileNameA(h, g_dir, MAX_PATH); q = strrchr(g_dir, '\\'); if (q) *q = 0;
            _snprintf(g_ini, sizeof g_ini, "%s\\hdmod.ini", g_dir);
            _snprintf(path, sizeof path, "%s\\hdmod.log", g_dir);
            if (GetPrivateProfileIntA("hdmod", "Enabled", 1, g_ini)) {
                g_log = fopen(path, "w");
                __try { do_init(); } __except (EXCEPTION_EXECUTE_HANDLER) { L("unhandled exception in init - mod disabled"); }
            }
        }
    }
    return TRUE;
}
