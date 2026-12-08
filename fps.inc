/*
 * fps.inc - high-frame-rate presentation for FF4 (3D Remake, DS-engine port).
 * Part of FF4 HD Mod, Copyright (C) 2026 zethra0, licensed under the GNU GPL v3 (see hdfps.c).
 *
 * The engine runs ONE logic tick + ONE render per loop iteration and sleeps to a per-scene tick rate
 * (title 60 / field 30 / battle 15, variable `tickvar`).  Raising that rate would speed up the whole game
 * (no delta time anywhere).  Instead we keep the logic untouched and add presentation frames:
 *
 *   1. every OpenGL call of a tick is recorded (vertex arrays are copied at glDrawArrays time);
 *      the original calls still execute, so the game behaves exactly as before;
 *   2. when the tick ends (SDL_GL_SwapWindow from the main loop) we pair the draws / matrices of this tick
 *      with the previous tick and replay the recorded frame K-1 times with vertices and matrices linearly
 *      interpolated, then once exactly, spacing the swaps evenly over the tick period;
 *   3. the game's own frame limiter is skipped for those ticks (we already waited), so the tick period is
 *      unchanged: logic speed, ATB, random-encounter counters, animation speed are identical to vanilla.
 *
 * Interpolated frames are real renders of the game's geometry (no image-based frame generation).
 */

/* ------------------------------------------------------------------ configuration */
static int    cfg_target = 0;          /* 0 = off, -1 = monitor refresh, N = fixed Hz */
static double cfg_max2d = 24.0;        /* max vertex displacement still interpolated under an ortho (UI) projection; 0 = unlimited */
static double cfg_max3d = 40.0;         /* same for 3D; 0 = unlimited */
static int cfg_wm30 = 1;                /* 1 = world map (fields f00/f01/f02) at the game's own 30 fps */
static volatile const char* g_mapname;  /* live name of the current map (GameData +0x2340), found by signature */
static int cfg_cut30 = 1;               /* 1 = cinematic cutscenes (the subtitled ones) are shown at the game's own 30 fps */
static volatile const BYTE* g_evflag;   /* "event script running" flag, found by signature */
static volatile const char* g_scene;    /* name of the loaded event scene ("eNN_NN" for cinematic stages), found by signature */
static int g_cut_ticks, g_incut;
static double cfg_nonrigid = 0.0;       /* draws whose shape deforms by more than this fraction of their size are not interpolated */
static double cfg_cutrot = 0.45;       /* camera-matrix rotation delta above which the tick is treated as a camera cut */
static double cfg_cuttrans = 0.0;      /* translation delta above which the tick is a cut (0 = off) */
static int    cfg_interp = 1;          /* 0 = only pace, repeat frames */

/* ------------------------------------------------------------------ recording structures */
typedef struct { unsigned short id; unsigned short flags; unsigned off; unsigned len; unsigned sig; } RC;
typedef struct { BYTE* data; unsigned dlen, dcap; RC* c; int n, cap; int bad; } FRAME;
typedef struct { unsigned kind, size, type, stride, off; } ARRDESC;
typedef struct { unsigned mode, count, tex, narr, sig; ARRDESC a[4]; } DRAWHDR;

static FRAME g_fr[2]; static int g_cur;          /* g_fr[g_cur] is being recorded */
static int g_have_prev, g_prev_tick; static int g_badwhy; static unsigned g_bad_ticks;
static int g_fps_on;                              /* feature active (config + signatures ok) */
static int g_recording;                           /* this tick is being recorded */
static int g_replaying;
static int g_K = 1;                               /* presentation frames per tick for the current tick */
static int g_suppress_delay;
static volatile int* g_tickvar;                   /* game's logic tick rate variable (Hz) */
static BYTE* g_limiter_lo; static BYTE* g_limiter_hi;   /* code window of the main loop (frame limiter / game swap) */

static int cfg_dbg; static float g_cshift[3]; static unsigned g_amb; static int g_cutwhy, g_lastdraws, g_lastpaired; static unsigned g_cut1, g_cut2; static double g_rp_sum, g_rp_max, g_pb_max; static unsigned g_rp_n;
static int g_pairlog, g_pairlog_left; static double g_pairlog_thr = 6.0;
static unsigned s_matmode = 5888;
static int s_en[4];
static struct { unsigned size, type, stride; const BYTE* p; } s_ptr[4];
static unsigned s_tex; static int s_ortho;

static unsigned typesize(unsigned t) { switch (t) { case 5120: case 5121: return 1; case 5122: case 5123: return 2; case 5124: case 5125: case 5126: return 4; case 5130: return 8; } return 0; }

static void fr_reset(FRAME* f) { f->dlen = 0; f->n = 0; f->bad = 0; }
static BYTE* fr_alloc(FRAME* f, unsigned n, unsigned* off)
{
    unsigned need = (f->dlen + n + 3) & ~3u;
    if (need > f->dcap) { unsigned nc = f->dcap ? f->dcap : 1u << 20; BYTE* nd; while (nc < need) nc *= 2; nd = (BYTE*)realloc(f->data, nc); if (!nd) { f->bad = 1; return NULL; } f->data = nd; f->dcap = nc; }
    *off = f->dlen; f->dlen = need;
    return f->data + *off;
}
static RC* fr_call(FRAME* f)
{
    if (f->n >= f->cap) { int nc = f->cap ? f->cap * 2 : 4096; RC* nr = (RC*)realloc(f->c, nc * sizeof(RC)); if (!nr) { f->bad = 1; return NULL; } f->c = nr; f->cap = nc; }
    return &f->c[f->n++];
}

/* index of the pointer argument & payload size for calls that take a float pointer */
static int ptr_payload(int id, const void* args, int* argoff)
{
    const unsigned* a = (const unsigned*)args;
    switch (id) {
    case GLI_glLoadMatrixf: case GLI_glMultMatrixf: *argoff = 0; return 64;
    case GLI_glMaterialfv: *argoff = 8; return a[1] == 5633 ? 4 : 16;
    case GLI_glLightfv: *argoff = 8; return (a[1] == 4612) ? 12 : (a[1] <= 4611 ? 16 : 4);
    case GLI_glFogfv: *argoff = 4; return a[0] == 2918 ? 16 : 4;
    }
    return 0;
}

static int rec_skip(int id)
{
    switch (id) { case GLI_glGetError: case GLI_glGenTextures: case GLI_glDeleteTextures: case GLI_glTexImage2D: case GLI_glTexSubImage2D:
    case GLI_glTexParameteri: case GLI_glReadPixels: case GLI_glVertexPointer: case GLI_glNormalPointer: case GLI_glColorPointer: case GLI_glTexCoordPointer: return 1; }
    return 0;
}

static unsigned fnv(unsigned h, unsigned v) { h ^= v; h *= 16777619u; return h; }

static void rec_draw(FRAME* f, const unsigned* a)
{
    unsigned mode = a[0], first = a[1], count = a[2]; unsigned off, k, total = sizeof(DRAWHDR), narr = 0; int j;
    DRAWHDR h; unsigned eff[4]; RC* rc; BYTE* dst;
    if (count == 0) return;
    if (count > 400000) { f->bad = 1; g_badwhy = 1000 + (int)(count > 400000); return; }
    memset(&h, 0, sizeof h);
    for (j = 0; j < 4; j++) {
        if (!s_en[j] || !s_ptr[j].p) continue;
        k = s_ptr[j].stride ? s_ptr[j].stride : s_ptr[j].size * typesize(s_ptr[j].type);
        if (!k) { f->bad = 1; g_badwhy = 2000 + (int)s_ptr[j].type; return; }
        eff[narr] = k; h.a[narr].kind = j; h.a[narr].size = s_ptr[j].size; h.a[narr].type = s_ptr[j].type; h.a[narr].stride = k;
        total += (count * k + 3) & ~3u; narr++;
    }
    h.mode = mode; h.count = count; h.tex = s_tex; h.narr = narr;
    h.sig = fnv(fnv(fnv(2166136261u, mode), count), s_tex);
    for (j = 0; j < (int)narr; j++) h.sig = fnv(fnv(fnv(fnv(h.sig, h.a[j].kind), h.a[j].size), h.a[j].type), h.a[j].stride);
    dst = fr_alloc(f, total, &off); if (!dst) return;
    {   unsigned pos = sizeof(DRAWHDR);
        for (j = 0; j < (int)narr; j++) {
            int kind = h.a[j].kind; h.a[j].off = off + pos;
            memcpy(dst + pos, s_ptr[kind].p + (size_t)first * eff[j], (size_t)count * eff[j]);
            pos += (count * eff[j] + 3) & ~3u;
        }
    }
    memcpy(dst, &h, sizeof h);
    rc = fr_call(f); if (!rc) return;
    rc->id = GLI_glDrawArrays; rc->flags = (unsigned short)(s_ortho ? 1 : 0); rc->off = off; rc->len = total; rc->sig = h.sig;
}

/* called by every generated GL hook; returns nonzero to suppress the original call */
static int gl_on_call(int id, const void* args, int n);

static void rec_call(int id, const void* args, int n)
{
    FRAME* f = &g_fr[g_cur];
    if (f->bad) return;
    switch (id) {
    case GLI_glVertexPointer: { const unsigned* a = (const unsigned*)args; s_ptr[0].size = a[0]; s_ptr[0].type = a[1]; s_ptr[0].stride = a[2]; s_ptr[0].p = (const BYTE*)(size_t)a[3]; return; }
    case GLI_glNormalPointer: { const unsigned* a = (const unsigned*)args; s_ptr[1].size = 3; s_ptr[1].type = a[0]; s_ptr[1].stride = a[1]; s_ptr[1].p = (const BYTE*)(size_t)a[2]; return; }
    case GLI_glColorPointer: { const unsigned* a = (const unsigned*)args; s_ptr[2].size = a[0]; s_ptr[2].type = a[1]; s_ptr[2].stride = a[2]; s_ptr[2].p = (const BYTE*)(size_t)a[3]; return; }
    case GLI_glTexCoordPointer: { const unsigned* a = (const unsigned*)args; s_ptr[3].size = a[0]; s_ptr[3].type = a[1]; s_ptr[3].stride = a[2]; s_ptr[3].p = (const BYTE*)(size_t)a[3]; return; }
    }
    if (rec_skip(id)) return;
    if (id == GLI_glDrawArrays) { rec_draw(f, (const unsigned*)args); return; }
    {
        int argoff = 0, pay = ptr_payload(id, args, &argoff); unsigned off; BYTE* dst; RC* rc; unsigned tot = n + pay;
        if (id == GLI_glEnableClientState || id == GLI_glDisableClientState) {
            unsigned c = *(const unsigned*)args; int v = (id == GLI_glEnableClientState);
            if (c == 32884) s_en[0] = v; else if (c == 32885) s_en[1] = v; else if (c == 32886) s_en[2] = v; else if (c == 32888) s_en[3] = v;
        } else if (id == GLI_glMatrixMode) s_matmode = *(const unsigned*)args;
        else if (id == GLI_glBindTexture) { const unsigned* a = (const unsigned*)args; if (a[0] == 3553) s_tex = a[1]; }
        else if (id == GLI_glOrtho) s_ortho = 1;
        else if (id == GLI_glLoadIdentity && s_matmode == 5889) s_ortho = 1;
        dst = fr_alloc(f, tot ? tot : 4, &off); if (!dst) return;
        if (n) memcpy(dst, args, n);
        if (pay) { const void* src = *(const void* const*)((const BYTE*)args + argoff); if (!src) { f->bad = 1; g_badwhy = 3000 + id; return; } memcpy(dst + n, src, pay); }
        rc = fr_call(f); if (!rc) return;
        rc->id = (unsigned short)id; rc->off = off; rc->len = tot; rc->sig = 0;
        rc->flags = (unsigned short)((id == GLI_glLoadMatrixf || id == GLI_glMultMatrixf) ? s_matmode : 0);
        if (id == GLI_glLoadMatrixf && s_matmode == 5889) { const float* m = (const float*)(dst + n); s_ortho = (m[15] > 0.999f && m[15] < 1.001f && m[11] > -0.001f && m[11] < 0.001f) ? 1 : 0; }
    }
}

/* ------------------------------------------------------------------ pairing / replay */
typedef struct { int* link; int* ok; float* fd; int cutframe; int n; } PAIRS;
static PAIRS g_pairs;
static float* g_tmp; static size_t g_tmpcap;

static double draw_extent(const DRAWHDR* h, const BYTE* base)
{
    const float* f = (const float*)(base + h->a[0].off); unsigned sz = h->a[0].size, st = h->a[0].stride / 4, q, e; double ext = 0;
    for (e = 0; e < sz && e < 3; e++) { double lo = 1e30, hi = -1e30; for (q = 0; q < h->count; q++) { double v = f[q * st + e]; if (v < lo) lo = v; if (v > hi) hi = v; } if (hi - lo > ext) ext = hi - lo; }
    return ext;
}

/* a fast move (camera dolly, a dash) shifts every vertex of a part by about the same vector; such a part may be interpolated however far it travels,
   while a part replaced by a different mesh of the same layout deviates from its mean shift and must not be smeared */
static int rigid_shift(const float* fc, const float* fp, unsigned count, unsigned sz, unsigned st, double ext)
{
    double mean[3] = { 0, 0, 0 }, dev = 0; unsigned q, e, ne = sz < 3 ? sz : 3;
    if (ne < 3 || !count) return 0;
    for (q = 0; q < count; q++) for (e = 0; e < ne; e++) mean[e] += fc[q * st + e] - fp[q * st + e];
    for (e = 0; e < ne; e++) mean[e] /= count;
    for (q = 0; q < count; q++) for (e = 0; e < ne; e++) { double d = fc[q * st + e] - fp[q * st + e] - mean[e]; if (d < 0) d = -d; if (d > dev) dev = d; }
    return dev <= 0.12 * ext + 1.5;
}

static unsigned next_draw_sig(const FRAME* F, int i)
{
    int j; for (j = i + 1; j < F->n && j < i + 96; j++) if (F->c[j].id == GLI_glDrawArrays) return F->c[j].sig;
    return 0;
}

static void pairs_build(FRAME* P, FRAME* C, PAIRS* pr)
{
    int i, pd = 0, nP = P->n, nC = C->n; int* pdraw; int np = 0;
    int lastmat[3][2048]; int nm[3] = { 0, 0, 0 }; int ord[3] = { 0, 0, 0 };
    unsigned char mused[3][2048]; unsigned short sigcnt[4096]; unsigned gsig[64]; float gt[64][3]; int gok[64]; int ng = 0; unsigned char* pused = 0;
    pr->cutframe = 0; pr->n = nC; memset(mused, 0, sizeof mused);
    pr->link = (int*)realloc(pr->link, (nC + 1) * sizeof(int)); pr->ok = (int*)realloc(pr->ok, (nC + 1) * sizeof(int)); pr->fd = (float*)realloc(pr->fd, (nC + 1) * 4 * sizeof(float));
    if (!pr->link || !pr->ok || !pr->fd) { pr->cutframe = 1; return; }
    for (i = 0; i < nC; i++) { pr->link[i] = -1; pr->ok[i] = 0; pr->fd[i * 4 + 3] = 0; }
    pused = (unsigned char*)calloc((size_t)nP + 1, 1);
    pdraw = (int*)malloc((nP + 1) * sizeof(int)); if (!pdraw) { pr->cutframe = 1; return; }
    memset(sigcnt, 0, sizeof sigcnt); for (i = 0; i < nC; i++) if (C->c[i].id == GLI_glDrawArrays) sigcnt[C->c[i].sig & 4095]++;
    for (i = 0; i < nP; i++) {
        RC* r = &P->c[i];
        if (r->id == GLI_glDrawArrays) pdraw[np++] = i;
        else if ((r->id == GLI_glLoadMatrixf) && (r->flags == 5888 || r->flags == 5889) && nm[r->flags - 5888] < 2048) lastmat[r->flags - 5888][nm[r->flags - 5888]++] = i;
    }
    /* draw pairing: among the equal-signature draws of the previous tick within a small window pick the one whose first vertex is nearest;
       accept only if the whole vertex array stays within the displacement guard (otherwise the draw is treated as new, not interpolated) */
    for (i = 0; i < nC; i++) {
        RC* r = &C->c[i];
        if (r->id == GLI_glDrawArrays) {
            const DRAWHDR* hc = (const DRAWHDR*)(C->data + r->off); int w, best = -1, gflag = 0; double bestd = 1e30;
            if (!(hc->narr && hc->a[0].kind == 0 && hc->a[0].type == 5126)) continue;
            {   const float* fc = (const float*)(C->data + hc->a[0].off);
                for (w = pd; w < np && w < pd + 24; w++) {
                    RC* q = &P->c[pdraw[w]];
                    if (q->sig == r->sig) {
                        const DRAWHDR* hp = (const DRAWHDR*)(P->data + q->off); const float* fp = (const float*)(P->data + hp->a[0].off); unsigned e; double d = 0;
                        for (e = 0; e < hc->a[0].size; e++) { double x = fc[e] - fp[e]; d += x < 0 ? -x : x; }
                        if (d < bestd) { bestd = d; best = w; }
                    }
                }
            }
            /* groups of equal small sprites (candle flames, sparks): the camera scrolls all of them by the same amount; find that common shift
               and pair every sprite with the previous-tick sprite that stands at (its position - shift) */
            if (pused && hc->a[0].size >= 2 && hc->count > 0 && draw_extent(hc, C->data) < 80.0) {
                int g, found = -1; for (g = 0; g < ng; g++) if (gsig[g] == r->sig) { found = g; break; }
                if (found < 0 && ng < 64) {
                    int cg[48], pg[48], ncg = 0, npg = 0, j, a, b; float* tt = gt[ng]; int bestsc = 0; double bestmag = 1e30;
                    gsig[ng] = r->sig; gok[ng] = 0; tt[0] = tt[1] = tt[2] = 0;
                    for (j = 0; j < nC && ncg < 48; j++) if (C->c[j].id == GLI_glDrawArrays && C->c[j].sig == r->sig) { const DRAWHDR* h = (const DRAWHDR*)(C->data + C->c[j].off); if (h->narr && h->a[0].kind == 0 && h->a[0].type == 5126 && h->count == hc->count && h->a[0].size >= 2) cg[ncg++] = j; }
                    for (j = 0; j < np && npg < 48; j++) if (P->c[pdraw[j]].sig == r->sig) { const DRAWHDR* h = (const DRAWHDR*)(P->data + P->c[pdraw[j]].off); if (h->narr && h->a[0].kind == 0 && h->a[0].type == 5126 && h->count == hc->count && h->a[0].size >= 2) pg[npg++] = pdraw[j]; }
                    if (ncg >= 3 && npg >= 3) {
                        double tol = 0.35 * draw_extent(hc, C->data) + 0.5;
                        for (a = 0; a < ncg && a < 3; a++) for (b = 0; b < npg; b++) {
                            const DRAWHDR* ha = (const DRAWHDR*)(C->data + C->c[cg[a]].off); const DRAWHDR* hb = (const DRAWHDR*)(P->data + P->c[pg[b]].off);
                            const float* fa = (const float*)(C->data + ha->a[0].off); const float* fb = (const float*)(P->data + hb->a[0].off);
                            double t0 = fa[0] - fb[0], t1 = fa[1] - fb[1], t2 = (ha->a[0].size >= 3 && hb->a[0].size >= 3) ? fa[2] - fb[2] : 0, mag = t0 < 0 ? -t0 : t0; int sc = 0, x, y;
                            mag += t1 < 0 ? -t1 : t1;
                            for (x = 0; x < ncg; x++) {
                                const DRAWHDR* hx = (const DRAWHDR*)(C->data + C->c[cg[x]].off); const float* fx = (const float*)(C->data + hx->a[0].off);
                                for (y = 0; y < npg; y++) {
                                    const DRAWHDR* hy = (const DRAWHDR*)(P->data + P->c[pg[y]].off); const float* fy = (const float*)(P->data + hy->a[0].off);
                                    double d0 = fx[0] - fy[0] - t0, d1 = fx[1] - fy[1] - t1; if (d0 < 0) d0 = -d0; if (d1 < 0) d1 = -d1;
                                    if (d0 <= tol && d1 <= tol) { sc++; break; }
                                }
                            }
                            if (sc > bestsc || (sc == bestsc && mag < bestmag)) { bestsc = sc; bestmag = mag; tt[0] = (float)t0; tt[1] = (float)t1; tt[2] = (float)t2; }
                        }
                        if (bestsc >= 3 && bestmag < 300.0) gok[ng] = 1;
                    }
                    found = ng++;
                }
                if (found >= 0 && gok[found]) {
                    const float* fc = (const float*)(C->data + hc->a[0].off); double tol = 0.35 * draw_extent(hc, C->data) + 0.5, bd = 1e30; int bw = -1;
                    for (w = 0; w < np; w++) {
                        RC* q = &P->c[pdraw[w]];
                        if (q->sig == r->sig && !pused[pdraw[w]]) {
                            const DRAWHDR* hp = (const DRAWHDR*)(P->data + q->off);
                            if (hp->count == hc->count && hp->narr && hp->a[0].kind == 0 && hp->a[0].type == 5126 && hp->a[0].size >= 2) {
                                const float* fp = (const float*)(P->data + hp->a[0].off); double d0 = fc[0] - fp[0] - gt[found][0], d1 = fc[1] - fp[1] - gt[found][1];
                                if (d0 < 0) d0 = -d0; if (d1 < 0) d1 = -d1; if (d0 + d1 < bd) { bd = d0 + d1; bw = w; }
                            }
                        }
                    }
                    if (bw >= 0 && bd <= 2 * tol) { pr->link[i] = pdraw[bw]; pr->ok[i] = 1; pused[pdraw[bw]] = 1; }
                    continue;
                }
            }
            /* same draw order as in the previous tick is the most reliable match (identical sprites such as candle flames stand side by side) */
            if (pd < np && P->c[pdraw[pd]].sig == r->sig) {
                const DRAWHDR* hq = (const DRAWHDR*)(P->data + P->c[pdraw[pd]].off);
                if (hq->narr && hq->a[0].kind == 0 && hq->a[0].type == 5126 && hq->count == hc->count) {
                    const float* f1 = (const float*)(C->data + hc->a[0].off); const float* f2 = (const float*)(P->data + hq->a[0].off);
                    unsigned sz2 = hc->a[0].size, st2 = hc->a[0].stride / 4, q2, e2; double md2 = 0;
                    for (q2 = 0; q2 < hc->count; q2++) for (e2 = 0; e2 < sz2; e2++) { double d2 = f1[q2 * st2 + e2] - f2[q2 * st2 + e2]; if (d2 < 0) d2 = -d2; if (d2 > md2) md2 = d2; }
                    if (md2 <= ((r->flags & 1) ? cfg_max2d : cfg_max3d) && (sigcnt[r->sig & 4095] < 2 || md2 <= 0.5 * draw_extent(hc, C->data))) best = pd;
                }
            }
            /* the draw order of a scrolling scene (world map) changes as objects come and go, so the same-signature partner may lie outside the window above:
               look through the whole previous tick, but take it only if it is clearly the nearest copy (copies of one mesh at other places are not partners) */
            gflag = 0;
            if (best < 0 && pused) {
                const float* fc = (const float*)(C->data + hc->a[0].off); int gw, gb = -1; double gd = 1e30, g2 = 1e30;
                for (gw = 0; gw < np; gw++) {
                    RC* q = &P->c[pdraw[gw]]; const DRAWHDR* hp; const float* fp; unsigned e; double d = 0;
                    if (q->sig != r->sig || pused[pdraw[gw]]) continue;
                    hp = (const DRAWHDR*)(P->data + q->off);
                    if (hp->count != hc->count || !hp->narr || hp->a[0].kind != 0 || hp->a[0].type != 5126) continue;
                    fp = (const float*)(P->data + hp->a[0].off);
                    for (e = 0; e < hc->a[0].size; e++) { double x = fc[e] - fp[e]; d += x < 0 ? -x : x; }
                    if (d < gd) { g2 = gd; gd = d; gb = gw; } else if (d < g2) g2 = d;
                }
                if (gb >= 0 && (g2 > 1e29 || gd < 0.5 * g2)) { best = gb; gflag = 1; }
            }
            /* a part whose texture was swapped (mouth/eyes of a character) has another signature but the same mesh layout: pair it with the draw at the same place in the order */
            if (best < 0 && pd < np && !(r->flags & 1)) {
                const DRAWHDR* hq = (const DRAWHDR*)(P->data + P->c[pdraw[pd]].off); unsigned ja; int same = (hq->mode == hc->mode && hq->count == hc->count && hq->narr == hc->narr && hq->count > 0);
                for (ja = 0; same && ja < hc->narr; ja++) if (hq->a[ja].kind != hc->a[ja].kind || hq->a[ja].size != hc->a[ja].size || hq->a[ja].type != hc->a[ja].type || hq->a[ja].stride != hc->a[ja].stride) same = 0;
                if (same && hq->a[0].kind == 0 && hq->a[0].type == 5126) best = pd;
            }
            if (best >= 0) {
                RC* pr_ = &P->c[pdraw[best]]; const DRAWHDR* hp = (const DRAWHDR*)(P->data + pr_->off);
                const float* fc = (const float*)(C->data + hc->a[0].off); const float* fp = (const float*)(P->data + hp->a[0].off);
                unsigned sz = hc->a[0].size, st = hc->a[0].stride / 4, q; double md = 0; int allow = 1;
                for (q = 0; q < hc->count; q++) { unsigned e; for (e = 0; e < sz; e++) { double d = fc[q * st + e] - fp[q * st + e]; if (d < 0) d = -d; if (d > md) md = d; } }
                if (r->flags & 1) { if (cfg_max2d > 0 && md > cfg_max2d) allow = 0; }
                else if (cfg_max3d > 0 && md > cfg_max3d && !rigid_shift(fc, fp, hc->count, sz, st, draw_extent(hc, C->data))) allow = 0;
                if (g_pairlog && md > g_pairlog_thr && g_pairlog_left > 0) { g_pairlog_left--; L("pair: draw#%d mode=%u count=%u tex=%u ortho=%d maxdelta=%.2f accepted=%d", i, hc->mode, hc->count, hc->tex, r->flags & 1, md, allow); }
                /* HUD / menu quads (ortho): a different glyph (other texture coordinates) or a panel of another size is a different element that merely sits at
                   the same place in the draw order (text that changed length, a new name banner...) - show it as the game drew it, never slide it from the old one */
                if (allow && (r->flags & 1)) {
                    unsigned j3; double ec = draw_extent(hc, C->data), ep = draw_extent(hp, P->data), de = ec - ep; if (de < 0) de = -de;
                    if (de > 0.12 * ec + 1.0) allow = 0;
                    for (j3 = 1; allow && j3 < hc->narr && j3 < hp->narr; j3++) {
                        if (hc->a[j3].kind != 3 || hp->a[j3].kind != 3 || hc->a[j3].type != 5126) continue;
                        {   const float* tc = (const float*)(C->data + hc->a[j3].off); const float* tp = (const float*)(P->data + hp->a[j3].off);
                            unsigned nn = hc->count * hc->a[j3].stride / 4, e4; for (e4 = 0; e4 < nn; e4++) { float dd = tc[e4] - tp[e4]; if (dd > 1e-4f || dd < -1e-4f) { allow = 0; break; } } }
                    }
                }
                /* small sprites (flames, sparks): a displacement above half of the sprite's own size means a different sprite, not movement */
                if (allow && sigcnt[r->sig & 4095] >= 2 && md > 0.5 * draw_extent(hc, C->data)) allow = 0;   /* only where identical sprites could be confused with each other */
                /* a mesh that deforms (new mouth shape, effect geometry, gauge refilled) must not be smeared between two unrelated shapes */
                if (allow && sz >= 2 && hc->count > 1) {
                    double mean[3] = { 0, 0, 0 }, dev = 0; unsigned e3, ne = sz < 3 ? sz : 3;
                    for (q = 0; q < hc->count; q++) for (e3 = 0; e3 < ne; e3++) mean[e3] += fc[q * st + e3] - fp[q * st + e3];
                    for (e3 = 0; e3 < ne; e3++) mean[e3] /= hc->count;
                    for (q = 0; q < hc->count; q++) for (e3 = 0; e3 < ne; e3++) { double d = fc[q * st + e3] - fp[q * st + e3] - mean[e3]; if (d < 0) d = -d; if (d > dev) dev = d; }
                    if (cfg_nonrigid > 0 && dev > cfg_nonrigid * draw_extent(hc, C->data) && dev > 2.0) allow = 0;
                }
                if (allow) { pr->link[i] = pdraw[best]; pr->ok[i] = 1; if (pused) pused[pdraw[best]] = 1; if (!gflag) pd = best + 1; }
                else if (g_pairlog && g_pairlog_left > 0) { g_pairlog_left--; L("unpaired(guard) draw#%d mode=%u count=%u tex=%u md=%.2f", i, hc->mode, hc->count, hc->tex, md); }
            } else if (g_pairlog && g_pairlog_left > 0) { g_pairlog_left--; L("unpaired(nomatch) draw#%d mode=%u count=%u tex=%u sig=%08x", i, hc->mode, hc->count, hc->tex, r->sig); }
        } else if ((r->id == GLI_glLoadMatrixf) && (r->flags == 5888 || r->flags == 5889)) {
            /* pair with the previous-tick matrix that was followed by the same kind of draw (same signature) and is numerically nearest;
               matching by position in the call list would pair unrelated matrices whenever a part appears or disappears (open mouth, effects, HUD changes) */
            int m = r->flags - 5888; int o = ord[m]++; unsigned ctx = next_draw_sig(C, i); int k, lo = o - 64, hi = o + 64, bk = -1, pass; double bdist = 1e30;
            const float* fc = (const float*)(C->data + r->off + 4);
            if (lo < 0) lo = 0; if (hi > nm[m]) hi = nm[m];
            /* pass 0: previous-tick matrices that were followed by the same kind of draw; pass 1 (part changed its mesh, e.g. mouth opened): any unused matrix of the same bone */
            for (pass = 0; pass < 2 && bk < 0; pass++) {
                double sdist = 1e30; bdist = 1e30;
                for (k = lo; k < hi; k++) {
                    if (mused[m][k]) continue;
                    if (pass == 0 && next_draw_sig(P, lastmat[m][k]) != ctx) continue;
                    {   const float* fp = (const float*)(P->data + P->c[lastmat[m][k]].off + 4); double dist = 0; int e;
                        for (e = 0; e < 16; e++) { double d = fc[e] - fp[e]; dist += d < 0 ? -d : d; }
                        if (dist < bdist) { sdist = bdist; bdist = dist; bk = k; } else if (dist < sdist) sdist = dist;
                    }
                }
                if (bk >= 0 && pass == 1 && bdist > (m == 1 ? 100.0 : 40.0)) bk = -1;
            }
            if (bk >= 0) {
                const float* fp = (const float*)(P->data + P->c[lastmat[m][bk]].off + 4); double dr = 0, dt = 0; int e, okm = 1;
                for (e = 0; e < 16; e++) {
                    double d = fc[e] - fp[e], ad = d < 0 ? -d : d; if (e == 12 || e == 13 || e == 14) { if (ad > dt) dt = ad; } else if (ad > dr) dr = ad;
                    if (m == 1 && e != 12 && e != 13 && e != 14) { double q = fp[e] < 0 ? -fp[e] : fp[e]; if (ad > 0.05 + 0.5 * q) okm = 0; }   /* projection: same kind (perspective/ortho) and similar scale; a camera dolly (translation) is interpolated */
                }
                if (m == 0 && ((cfg_cutrot > 0 && dr > cfg_cutrot) || (cfg_cuttrans > 0 && dt > cfg_cuttrans))) { pr->cutframe = 1; g_cutwhy = 1; }
                if (okm) { pr->link[i] = lastmat[m][bk]; pr->ok[i] = 1; mused[m][bk] = 1; }
                else if (g_pairlog && g_pairlog_left > 0) { g_pairlog_left--; L("unpaired(proj) mat#%d mode=%d", i, m); }
            } else if (g_pairlog && g_pairlog_left > 0) { g_pairlog_left--; L("unpaired(nomatch) mat#%d mode=%d ctx=%08x o=%d nm=%d", i, m, ctx, o, nm[m]); }
        }
    }
    /* safety net against seams: a 3D part of a model that could not be paired (changed mesh) follows the mean motion of the nearby paired draws,
       so it stays attached to its neighbours instead of being shown at the other phase */
    {   float* md3 = (float*)calloc((size_t)nC * 4 + 4, sizeof(float));
        if (md3) {
            for (i = 0; i < nC; i++) if (C->c[i].id == GLI_glDrawArrays && pr->link[i] >= 0 && pr->ok[i] && !(C->c[i].flags & 1)) {
                const DRAWHDR* hc2 = (const DRAWHDR*)(C->data + C->c[i].off); const DRAWHDR* hp2 = (const DRAWHDR*)(P->data + P->c[pr->link[i]].off);
                const float* a = (const float*)(C->data + hc2->a[0].off); const float* b = (const float*)(P->data + hp2->a[0].off);
                unsigned sz = hc2->a[0].size, st = hc2->a[0].stride / 4, q, e; double sm[3] = { 0, 0, 0 };
                if (hc2->count == 0 || sz < 3) continue;
                for (q = 0; q < hc2->count; q++) for (e = 0; e < 3; e++) sm[e] += a[q * st + e] - b[q * st + e];
                for (e = 0; e < 3; e++) md3[i * 4 + e] = (float)(sm[e] / hc2->count);
                md3[i * 4 + 3] = 1;
            }
            for (i = 0; i < nC; i++) if (C->c[i].id == GLI_glDrawArrays && pr->link[i] < 0 && !(C->c[i].flags & 1)) {
                const DRAWHDR* hc2 = (const DRAWHDR*)(C->data + C->c[i].off); int j, cnt = 0; double sm[3] = { 0, 0, 0 };
                if (!(hc2->narr && hc2->a[0].kind == 0 && hc2->a[0].type == 5126 && hc2->a[0].size >= 3) || hc2->count <= 6) continue;
                for (j = i - 1; j >= 0 && j >= i - 40 && cnt < 4; j--) if (md3[j * 4 + 3] > 0) { sm[0] += md3[j * 4]; sm[1] += md3[j * 4 + 1]; sm[2] += md3[j * 4 + 2]; cnt++; if (i - j > 12) break; }
                for (j = i + 1; j < nC && j <= i + 40 && cnt < 8; j++) if (md3[j * 4 + 3] > 0) { sm[0] += md3[j * 4]; sm[1] += md3[j * 4 + 1]; sm[2] += md3[j * 4 + 2]; cnt++; if (j - i > 12) break; }
                if (cnt > 0) { pr->fd[i * 4] = (float)(sm[0] / cnt); pr->fd[i * 4 + 1] = (float)(sm[1] / cnt); pr->fd[i * 4 + 2] = (float)(sm[2] / cnt); pr->fd[i * 4 + 3] = 1; }
            }
            free(md3);
        }
    }
    {   int paired = 0, totald = 0; for (i = 0; i < nC; i++) if (C->c[i].id == GLI_glDrawArrays) { totald++; if (pr->link[i] >= 0) paired++; }
        g_lastdraws = totald; g_lastpaired = paired; if (totald > 0 && paired * 2 < totald) { pr->cutframe = 1; g_cutwhy = 2; }   /* scene changed: too few draws match */
    }
    free(pdraw); free(pused);
}

static void gl_clear_errors(void) { int n = 0; while (o_glGetError() != 0 && n++ < 8) {} }

static void replay_frame(FRAME* C, FRAME* P, PAIRS* pr, float a)
{
    int i; int interp = (P && pr && pr->link && !pr->cutframe && a < 1.0f && cfg_interp);
    for (i = 0; i < C->n; i++) {
        RC* r = &C->c[i];
        if (r->id == GLI_glDrawArrays) {
            const DRAWHDR* h = (const DRAWHDR*)(C->data + r->off); unsigned j; const BYTE* ptrs[4]; int lerped = 0;
            for (j = 0; j < h->narr; j++) {
                const BYTE* d = C->data + h->a[j].off;
                if (interp && !(cfg_dbg & 4) && j == 0 && h->a[0].kind == 0 && h->a[0].type == 5126 && pr->link[i] >= 0 && pr->ok[i]) {
                    const DRAWHDR* hp = (const DRAWHDR*)(P->data + P->c[pr->link[i]].off); const float* fp = (const float*)(P->data + hp->a[0].off); const float* fc = (const float*)d;
                    size_t nf = (size_t)h->count * h->a[0].stride / 4, q;
                    if (nf > g_tmpcap) { float* nt = (float*)realloc(g_tmp, nf * sizeof(float)); if (nt) { g_tmp = nt; g_tmpcap = nf; } }
                    if (nf <= g_tmpcap) { for (q = 0; q < nf; q++) g_tmp[q] = fp[q] + (fc[q] - fp[q]) * a; d = (const BYTE*)g_tmp; lerped = 1; }
                }
                else if (interp && !(cfg_dbg & 8) && j == 0 && h->a[0].kind == 0 && h->a[0].type == 5126 && pr->link[i] < 0 && pr->fd && pr->fd[i * 4 + 3] > 0 && h->a[0].size >= 3) {
                    const float* fc = (const float*)d; size_t st = h->a[0].stride / 4, q, e, nf = (size_t)h->count * st;
                    if (nf > g_tmpcap) { float* nt = (float*)realloc(g_tmp, nf * sizeof(float)); if (nt) { g_tmp = nt; g_tmpcap = nf; } }
                    if (nf <= g_tmpcap) { memcpy(g_tmp, fc, nf * sizeof(float)); for (q = 0; q < h->count; q++) for (e = 0; e < 3; e++) g_tmp[q * st + e] -= (1.0f - a) * pr->fd[i * 4 + e]; d = (const BYTE*)g_tmp; }
                }
                ptrs[j] = d;
            }
            for (j = 0; j < h->narr; j++) {
                const ARRDESC* ad = &h->a[j];
                switch (ad->kind) {
                case 0: o_glVertexPointer(ad->size, ad->type, ad->stride, ptrs[j]); break;
                case 1: o_glNormalPointer(ad->type, ad->stride, ptrs[j]); break;
                case 2: o_glColorPointer(ad->size, ad->type, ad->stride, ptrs[j]); break;
                case 3: o_glTexCoordPointer(ad->size, ad->type, ad->stride, ptrs[j]); break;
                }
            }
            (void)lerped;
            o_glDrawArrays(h->mode, 0, h->count);
        } else {
            BYTE buf[160]; int argoff = 0; int pay;
            const BYTE* src = C->data + r->off;
            if (r->len > sizeof buf) continue;
            memcpy(buf, src, r->len);
            pay = ptr_payload(r->id, buf, &argoff);
            if (pay) {
                const BYTE* pl = src + (r->len - pay);
                if ((r->id == GLI_glLoadMatrixf) && interp && pr->link[i] >= 0 && pr->ok[i] && ((r->flags == 5888 && !(cfg_dbg & 1)) || (r->flags == 5889 && !(cfg_dbg & 2)))) {
                    const float* fc = (const float*)pl; const float* fp = (const float*)(P->data + P->c[pr->link[i]].off + 4); float* m = (float*)(buf + 64); int e;
                    for (e = 0; e < 16; e++) m[e] = fp[e] + (fc[e] - fp[e]) * a;
                    *(const void**)(buf + argoff) = m;
                } else *(const void**)(buf + argoff) = pl;
            }
            gl_replay_call(r->id, buf);
        }
    }
    gl_clear_errors();
}
