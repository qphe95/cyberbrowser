/* tab_main.c - cb_tab.exe: a tab process (SANDBOX_DESIGN.md section 2.3).
 *
 * Started by the coordinator with its channels to the UI, the network process,
 * (unless its site is opaque) the storage service and the GPU process, the
 * viewport size and the URL (hex):
 *   cb_tab.exe --chan S E0 E1 --ctl S E0 E1 --net S E0 E1 [--store S E0 E1]
 *              --gpu S E0 E1 --size W H --tab N --url HEX
 * --ctl is the coordinator's channel to it, one way: a new draw channel
 * when the GPU process starts again.
 *
 * It has no network or files of its own: every request and document.cookie
 * goes to the network process, which adds the site's cookies, and
 * localStorage is loaded from and saved to the storage service.
 *
 * It loads the page with the page engine, then runs the page's event loop,
 * sends the part of each new frame around the viewport to the GPU process as
 * a display list (gpu_client.c), which draws it, and answers the
 * UI's input: resizes, scrolls and clicks.  A click on a link asks the UI to
 * navigate; every navigation gets a new tab process (the engine holds one
 * page per process). */
#include "cyber_sampler.h"
#include <math.h>
#include "css_anim.h"
#include <stdio.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <timeapi.h>
#include <psapi.h>
#include <malloc.h>
#include "cyber_env.h"

#include "chan.h"
#include "bigmsg.h"
#include "proto.h"
#include "spawn.h"
#include "site.h"
#include "store_core.h"       /* STORE_QUOTA_BYTES */

#include "platform.h"
#include "quickjs.h"
#include "quickjs_gc_unified.h"
#include "js_quickjs.h"
#include "det_clock.h"
#include "page_engine.h"
#include "dom_fetch.h"
#include "code_cache.h"
#include "gpu_client.h"
#include "svg_render.h"      /* g_svg_slot_lin */
static void anims_table_note(void);
#include "dom_store.h"
#include "browser/canvas2d.h"
#include "display_list.h"
#include "image_cache.h"
/* (an image the GPU draws, its pixels back from the GPU process: image_cache_set_reader) */
static bool tab_read_image(int handle, int *w, int *h, uint8_t **rgba) { return gpu_client_read_image(handle, w, h, rgba, 5000); }
#include "text_shaper.h"
#include "http_download.h"
#include "image_cache.h"
#include "browser/layout_api.h"   /* layout_render_tick_pending */
#include "browser/storage_api.h"
#include "url_whatwg.h"
#include "browser/webgpu_bridge.h"

unsigned long long timer_next_due_ms(void);
unsigned long long page_time_ms(void);

static Chan g_chan;                     /* side 1: the tab */
static Chan g_ctl;                      /* side 1: from the coordinator */
static bool g_have_ctl;
static uint32_t g_tab, g_width, g_height;
static uint32_t g_scroll, g_content_height;
static uint32_t g_scroll_seq;           /* the UI's last scroll (UtScroll.seq) */
static uint32_t g_frame_no;
static ULONGLONG g_in_flight_at;   /* (when the frame in flight was sent: CYBER_LOAD_PAINT_LOG says how long one held a load frame) */
static bool g_in_flight, g_need_paint;
/* Not shown (UT_VISIBLE): scripts and timers run, nothing is laid out or painted. */
static bool g_hidden;
void timer_set_raf_paused(bool paused);     /* (browser/timer_api.c) */
static char g_title[PROTO_TITLE_MAX];
static char g_url_sent[PROTO_URL_MAX + 1];   /* (the address last told the UI: TU_URL) */
/* The next document (UT_NAVIGATE): loaded in this process when the turn is
 * over, in place of this one.  Empty: none. */
static char g_next_url[PROTO_URL_MAX + 1];
static char g_site[SITE_MAX];   /* (the page's site: below) */
static void navigate_request(const uint8_t *url, uint32_t len);

/* CYBER_REFTEST_HOOKS=1 (a reftest run's): __cyberFramePending(), true while
 * what the page last laid out (or is to lay out) has not gone to the GPU
 * process or been drawn there, or its rendering tick is owed; the harness's ready script waits a
 * frame more then. */
static GCValue js_frame_pending(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)ctx; (void)this_val; (void)argc; (void)argv;
    return JS_NewBool(ctx, g_need_paint || g_in_flight || page_needs_layout() || layout_render_tick_pending());
}

/* CYBER_TRACE_STEPS=1: a timestamped line at each step of a load (by the
 * clock the UI's script log uses), to see where a page's time goes. */
static void trace(const char *what, unsigned v) {
    static int on = -1;
    if (on < 0) on = getenv("CYBER_TRACE_STEPS") ? 1 : 0;
    if (!on) return;
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    ULARGE_INTEGER t = { .LowPart = ft.dwLowDateTime, .HighPart = ft.dwHighDateTime };
    fprintf(stderr, "[trace] %.1f %s %u\n", (double)(t.QuadPart % 1000000000ull) / 1e4, what, v);
}

/* CYBER_MEM=1: where the private bytes are: the JS heap, the C heaps, and
 * the rest of the committed private memory by region size (VirtualAlloc'd
 * buffers, stacks, ...).  CYBER_MEM=2: also the C heaps' blocks by size class
 * and the JS heap's objects by type. */
static void mem_type_cb(GCHandle h, void *d) {
    unsigned long long *tc = (unsigned long long *)d;
    tc[0]++;
    tc[1] += gc_header_total_size(gc_header_from_handle(h));
}
static void memory_breakdown(void) {
    GCStats gs;
    gc_get_stats(&gs);
    HANDLE heaps[64];
    unsigned long long hc = 0, ha = 0;
    DWORD nh = GetProcessHeaps(64, heaps);
    for (DWORD i = 0; i < nh && i < 64; i++) {
        HEAP_SUMMARY hs;
        memset(&hs, 0, sizeof(hs));
        hs.cb = sizeof(hs);
        if (HeapSummary(heaps[i], 0, &hs)) {
            hc += hs.cbCommitted; ha += hs.cbAllocated;
            fprintf(stderr, "[tab %u] memory heap %p%s%s: %.1f MB committed, %.1f MB allocated\n", g_tab, (void *)heaps[i],
                    heaps[i] == GetProcessHeap() ? " (process)" : "", heaps[i] == (HANDLE)_get_heap_handle() ? " (crt)" : "",
                    hs.cbCommitted / 1048576.0, hs.cbAllocated / 1048576.0);
        }
    }
    /* committed private regions, grouped by allocation */
    unsigned long long priv = 0, by_cls[40] = { 0 }, n_cls[40] = { 0 }, img = 0, mapped = 0;
    unsigned char *p = 0;
    MEMORY_BASIC_INFORMATION mb;
    void *cur_base = NULL;
    unsigned long long cur_sz = 0;
    #define FLUSH_ALLOC() do { if (cur_sz) { int c = 0; while (c < 39 && (1ull << (c + 1)) <= cur_sz) c++; by_cls[c] += cur_sz; n_cls[c]++; } cur_sz = 0; } while (0)
    while (VirtualQuery(p, &mb, sizeof(mb)) == sizeof(mb)) {
        if (mb.State == MEM_COMMIT) {
            if (mb.Type == MEM_PRIVATE) {
                if (mb.AllocationBase != cur_base) { FLUSH_ALLOC(); cur_base = mb.AllocationBase; }
                cur_sz += mb.RegionSize;
                priv += mb.RegionSize;
            } else if (mb.Type == MEM_IMAGE) img += mb.RegionSize;
            else mapped += mb.RegionSize;
        }
        unsigned char *np = (unsigned char *)mb.BaseAddress + mb.RegionSize;
        if (np <= p) break;
        p = np;
    }
    FLUSH_ALLOC();
    #undef FLUSH_ALLOC
    fprintf(stderr, "[tab %u] memory parts: committed private %.1f MB: JS heap %.1f MB committed (%.1f used, %u regions), "
            "C heaps %.1f MB committed (%.1f allocated, %lu heaps); images %.1f MB, mapped %.1f MB\n", g_tab,
            priv / 1048576.0, gs.heap_committed / 1048576.0, gs.heap_used / 1048576.0, gs.regions_in_use,
            hc / 1048576.0, ha / 1048576.0, (unsigned long)nh, img / 1048576.0, mapped / 1048576.0);
    for (int c = 16; c < 40; c++)
        if (n_cls[c])
            fprintf(stderr, "[tab %u] memory private allocations %8llu KB..: %5llu, %8.1f MB\n", g_tab, (1ull << c) >> 10, n_cls[c], by_cls[c] / 1048576.0);
    { extern void js_lazy_queue_report(void); if (gs.regions_in_use) js_lazy_queue_report(); }
    { extern size_t frame_arena_pool_blocks(void);
      extern size_t job_arenas_cap(void); extern _Atomic size_t g_ctx_arena_cap;
      fprintf(stderr, "[tab %u] memory frame arena pool: %zu free blocks (%.1f MB); job arenas %.1f MB, layout contexts' %.1f MB\n", g_tab,
              frame_arena_pool_blocks(), frame_arena_pool_blocks() * 0.25, job_arenas_cap() / 1048576.0, g_ctx_arena_cap / 1048576.0);
      extern void css_style_maps_report(FILE *f); css_style_maps_report(stderr); }
    { extern void js_mem_details(void); if (gs.regions_in_use && atoi(cyber_getenv("CYBER_MEM")) >= 3) js_mem_details(); }
    if (atoi(cyber_getenv("CYBER_MEM")) >= 2 && gs.regions_in_use) {
        HANDLE walk[2] = { GetProcessHeap(), (HANDLE)_get_heap_handle() };
        for (DWORD i = 0; i < 2; i++) { if (i == 1 && walk[1] == walk[0]) break; HANDLE hh = walk[i];
            unsigned long long cls_n[40] = { 0 }, cls_b[40] = { 0 };
            static unsigned char sample[40][3][48];
            int ns[40] = { 0 };
            PROCESS_HEAP_ENTRY e;
            memset(&e, 0, sizeof(e));
            if (!HeapLock(hh)) continue;
            while (HeapWalk(hh, &e)) {
                if (!(e.wFlags & PROCESS_HEAP_ENTRY_BUSY)) continue;
                unsigned long long sz = e.cbData;
                int c = 0;
                while (c < 39 && (1ull << (c + 1)) <= sz) c++;
                cls_n[c]++;
                cls_b[c] += sz;
                /* (a few blocks' first bytes: every 997th) */
                if (ns[c] < 3 && cls_n[c] % 997 == 1 && sz >= 48) memcpy(sample[c][ns[c]++], e.lpData, 48);
                if (i == 0 && sz >= (2u << 20) && cls_n[c] <= 2) {
                    const unsigned char *b = (const unsigned char *)e.lpData;
                    fprintf(stderr, "[tab %u]     big block %llu bytes at %p:", g_tab, sz, e.lpData);
                    for (size_t off = 0; off < sz; off += sz / 8) {
                        fprintf(stderr, " @%zu ", off);
                        for (int j = 0; j < 16; j++) fprintf(stderr, "%02x", b[off + j]);
                    }
                    fprintf(stderr, "\n");
                }
            }
            HeapUnlock(hh);
            for (int c = 0; c < 40; c++) {
                if (!cls_n[c]) continue;
                fprintf(stderr, "[tab %u] memory %s blocks %10llu..: %9llu blocks %8.1f MB\n", g_tab, i ? "crt" : "process",
                        1ull << c, cls_n[c], cls_b[c] / 1048576.0);
                if (i == 0 && cls_b[c] > (4u << 20))
                    for (int k = 0; k < ns[c]; k++) {
                        char t[49];
                        for (int j = 0; j < 48; j++) t[j] = sample[c][k][j] >= 32 && sample[c][k][j] < 127 ? sample[c][k][j] : '.';
                        t[48] = 0;
                        fprintf(stderr, "[tab %u]     %s |", g_tab, t);
                        for (int j = 0; j < 24; j++) fprintf(stderr, "%02x", sample[c][k][j]);
                        fprintf(stderr, "\n");
                    }
            }
        }
        for (int t = 0; t < 24; t++) {
            unsigned long long tc[2] = { 0, 0 };
            gc_for_each_object_of_type((JSGCObjectTypeEnum)t, mem_type_cb, tc);
            if (tc[0]) fprintf(stderr, "[tab %u] memory JS type %2d: %9llu objects %8.1f MB\n", g_tab, t, tc[0], tc[1] / 1048576.0);
        }
    }
}

/* Give the C heaps' free pages back to the system (what was freed stays
 * committed otherwise, in the process's private bytes). */
static void heaps_release(void) {
    struct { ULONG Version, Flags; } oi = { 1, 0 };   /* HEAP_OPTIMIZE_RESOURCES_INFORMATION (Windows 8.1) */
    HeapSetInformation(NULL, (HEAP_INFORMATION_CLASS)3 /* HeapOptimizeResources */, &oi, sizeof(oi));
    HeapCompact(GetProcessHeap(), 0);
    HANDLE crt = (HANDLE)_get_heap_handle();
    if (crt != GetProcessHeap()) HeapCompact(crt, 0);
}

static void memory_report(const char *what) {
    PROCESS_MEMORY_COUNTERS_EX pm;
    memset(&pm, 0, sizeof(pm));
    pm.cb = sizeof(pm);
    K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pm, sizeof(pm));
    /* (and when: since the process was created, and its CPU time so far) */
    FILETIME c, e, k, u, now;
    GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER ci = { .LowPart = c.dwLowDateTime, .HighPart = c.dwHighDateTime },
                   ni = { .LowPart = now.dwLowDateTime, .HighPart = now.dwHighDateTime },
                   ki = { .LowPart = k.dwLowDateTime, .HighPart = k.dwHighDateTime },
                   ui = { .LowPart = u.dwLowDateTime, .HighPart = u.dwHighDateTime };
    fprintf(stderr, "[tab %u] memory %s: private %.1f MB (peak %.1f), working set %.1f MB (%.0f ms after the process was created "
            "at %.1f, %.0f ms cpu)\n", g_tab, what, pm.PrivateUsage / 1048576.0, pm.PeakPagefileUsage / 1048576.0,
            pm.WorkingSetSize / 1048576.0,
            (ni.QuadPart - ci.QuadPart) / 1e4, (double)(ci.QuadPart % 1000000000ull) / 1e4,
            (ki.QuadPart + ui.QuadPart) / 1e4);
    if (cyber_getenv("CYBER_MEM")) memory_breakdown();
    /* CYBER_MEM_GC=1: and again after a full collection (the live set) */
    if (cyber_getenv("CYBER_MEM_GC") && strcmp(what, "8 s after load") == 0) {
        gc_run();
        GCStats gs;
        gc_get_stats(&gs);
        fprintf(stderr, "[tab %u] memory after a full collection: JS heap %.1f MB committed, %.1f MB used\n", g_tab,
                gs.heap_committed / 1048576.0, gs.heap_used / 1048576.0);
        memory_breakdown();
    }
    { extern void mem_sites_report(FILE *f, int top); mem_sites_report(stderr, 5000); }
    fflush(stderr);
}

/* CYBER_SAMPLE: the main thread's instruction pointer every millisecond, as
 * offsets into the image; a slow page's most frequent are logged as it ends
 * (addr2line them: base 0x140000000). */
enum { SAMPLE_N = 1 << 16 };
static uint32_t g_sample_rva[SAMPLE_N], g_sample_hits[SAMPLE_N];
static volatile LONG g_sample_total;
static HANDLE g_sample_thread;

static DWORD WINAPI sampler_thread(LPVOID unused)
{
    (void)unused;
    uintptr_t base = (uintptr_t)GetModuleHandleW(NULL);
    /* (the first section, .text, in the image's own headers) */
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(base + ((const IMAGE_DOS_HEADER *)base)->e_lfanew);
    uintptr_t text_end = IMAGE_FIRST_SECTION(nt)->VirtualAddress + IMAGE_FIRST_SECTION(nt)->Misc.VirtualSize;
    HANDLE t = g_sample_thread;
    timeBeginPeriod(1);
    /* (CYBER_SAMPLE=cpu: only where the thread ran since the last sample, not its waits) */
    bool cpu_only = !strcmp(getenv("CYBER_SAMPLE"), "cpu");
    ULONG64 cycles_was = 0;
    for (;;) {
        Sleep(1);
        if (cpu_only) {
            ULONG64 cy = 0;
            QueryThreadCycleTime(t, &cy);
            bool ran = cy - cycles_was > 200000;   /* (some 50 us of a 4 GHz core) */
            cycles_was = cy;
            if (!ran) continue;
        }
        if (SuspendThread(t) == (DWORD)-1) break;
        CONTEXT c;
        memset(&c, 0, sizeof c);
        c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        BOOL ok = GetThreadContext(t, &c);
        /* (outside the image: a system function; the return address on its stack) */
        uintptr_t ip = ok ? (uintptr_t)c.Rip : 0;
        if (ok && (ip < base + 0x1000 || ip >= base + text_end)) {
            uintptr_t *sp = (uintptr_t *)c.Rsp;
            ip = 0;
            for (int k = 0; k < 400; k++) {
                uintptr_t v = sp[k];
                if (v >= base + 0x1000 && v < base + text_end) { ip = v; break; }
            }
        }
        ResumeThread(t);
        if (!ip) continue;
        uint32_t rva = (uint32_t)(ip - base), h = (rva * 2654435761u) >> 16;
        for (uint32_t i = 0; i < SAMPLE_N; i++, h = (h + 1) & (SAMPLE_N - 1)) {
            if (!g_sample_rva[h]) g_sample_rva[h] = rva;
            if (g_sample_rva[h] == rva) { g_sample_hits[h]++; break; }
        }
        InterlockedIncrement(&g_sample_total);
    }
    return 0;
}

static void sampler_start(void)
{
    if (!getenv("CYBER_SAMPLE")) return;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_sample_thread, 0, FALSE, DUPLICATE_SAME_ACCESS)) return;
    CloseHandle(CreateThread(NULL, 0, sampler_thread, NULL, 0, NULL));
}

static void sampler_report(const char *url)
{
    if (!getenv("CYBER_SAMPLE")) return;
    LONG total = InterlockedExchange(&g_sample_total, 0);
    if (total > 100) {
        fprintf(stderr, "[sample] %s %ld:", url, total);
        for (int shown = 0; shown < 60; shown++) {
            uint32_t best = 0;
            int at = -1;
            for (int k = 0; k < SAMPLE_N; k++) if (g_sample_hits[k] > best) { best = g_sample_hits[k]; at = k; }
            if (at < 0) break;
            fprintf(stderr, " %x*%u", g_sample_rva[at], best);
            g_sample_hits[at] = 0;
        }
        fprintf(stderr, "\n");
        memset(g_sample_hits, 0, sizeof g_sample_hits);
    } else {
        InterlockedAdd(&g_sample_total, total);   /* (small pages add up) */
    }
}

static void send_state(uint32_t state) {
    TuState s = { state };
    chan_send(&g_chan, TU_STATE, &s, sizeof(s), 1000);
}

/* ---- painting --------------------------------------------------------- */

static uint32_t frame_extent(const DisplayList *dl) {
    float bottom = 0;
    for (int i = 0; i < dl->count; i++) {
        /* (what draws: a mask's or a transform's own rect paints nothing, and
         * Amazon's clip of 200000 rows made the page scroll to row 100000) */
        int ty = (int)dl->cmds[i].type;
        if (ty == DL_MASK_BEGIN || ty == DL_MASK_END || ty == DL_XFORM) continue;
        /* (nor a box-shadow, ink overflow as browsers have it, not scrollable:
         * Amazon's home page has one 1600 rows past its box, the page 226 rows
         * too long; nor what stays put on the screen, a fixed box drawn where
         * the viewport is, which adds no scrollable overflow either) */
        if (ty == DL_SHADOW || dl->cmds[i].fix) continue;
        float b = dl->cmds[i].y + dl->cmds[i].h;
        if (b > bottom) bottom = b;
    }
    if (bottom > 1e6f) bottom = 1e6f;
    /* (and the boxes, painted or not: scripts can scroll to them) */
    uint32_t boxes = page_content_height();
    return bottom > (float)boxes ? (uint32_t)bottom : boxes;
}

static bool keys_scroll_viewport(void);

static void clamp_scroll(void) {
    uint32_t max = g_content_height > g_height ? g_content_height - g_height : 0;
    if (g_scroll > max) g_scroll = max;
}

/* A display list moved up by dy, without what lies wholly outside rows
 * [0, h). */
typedef struct Shifted {
    DisplayList dl;
    int cap, mask_cap;
    unsigned char *xf_keep;
    int xf_keep_cap;
} Shifted;
static Shifted g_main_layer, g_fixed_layer;
/* A layer's list as last sent (same_list): one the same again needn't go. */
typedef struct ListCopy {
    DisplayListCmd *cmds;
    DisplayMask *masks;
    int n, nm, cap, mcap;
    bool ok;
} ListCopy;
static bool g_resend_layers = true;     /* (a new GPU process: every layer goes again) */
/* Whether dl is the list kept in k (and keep it). */
static bool same_list(ListCopy *k, const DisplayList *dl) {
    bool same = k->ok && k->n == dl->count && k->nm == dl->mask_count &&
                (!dl->count || !memcmp(k->cmds, dl->cmds, (size_t)dl->count * sizeof(*dl->cmds))) &&
                (!dl->mask_count || !memcmp(k->masks, dl->masks, (size_t)dl->mask_count * sizeof(*dl->masks)));
    if (same) return true;
    if (k->cap < dl->count) {
        DisplayListCmd *c = (DisplayListCmd *)realloc(k->cmds, (size_t)dl->count * sizeof(*c));
        if (!c) { k->ok = false; return false; }
        k->cmds = c;
        k->cap = dl->count;
    }
    if (k->mcap < dl->mask_count) {
        DisplayMask *m = (DisplayMask *)realloc(k->masks, (size_t)dl->mask_count * sizeof(*m));
        if (!m) { k->ok = false; return false; }
        k->masks = m;
        k->mcap = dl->mask_count;
    }
    if (dl->count) memcpy(k->cmds, dl->cmds, (size_t)dl->count * sizeof(*dl->cmds));
    if (dl->mask_count) memcpy(k->masks, dl->masks, (size_t)dl->mask_count * sizeof(*dl->masks));
    k->n = dl->count;
    k->nm = dl->mask_count;
    k->ok = true;
    return false;
}
static ListCopy g_fixed_sent;
static uint32_t send_anim_layers(const DisplayList *dl, unsigned char layers, const GpuFrame *hdr);
static void prepare_anim_layers(const DisplayList *dl, unsigned char *layers);
static void slots_prepare(const DisplayList *dl, unsigned char layers, uint32_t frame);

/* What goes in which layer (split_fixed): 1 the page's, 2 the fixed one's. */
static unsigned char *g_route;
static int g_route_cap;

static void shift_frame(Shifted *o, const DisplayList *dl, float dx, float dy, uint32_t h, unsigned char want) {
    if (o->cap < dl->count) {
        o->cap = dl->count;
        o->dl.cmds = (DisplayListCmd *)realloc(o->dl.cmds, (size_t)o->cap * sizeof(DisplayListCmd));
    }
    if (o->mask_cap < dl->mask_count) {
        o->mask_cap = dl->mask_count;
        o->dl.masks = (DisplayMask *)realloc(o->dl.masks, (size_t)o->mask_cap * sizeof(DisplayMask));
    }
    DisplayList *out = &o->dl;
    int n = 0;
    /* (under a transform: the transform moved instead, its commands kept as
     * they are, and their masks; xf_keep marks those masks) */
    bool xf_on = false;
    if (o->xf_keep_cap < dl->mask_count) {
        o->xf_keep_cap = dl->mask_count;
        o->xf_keep = (unsigned char *)realloc(o->xf_keep, (size_t)o->xf_keep_cap);
    }
    unsigned char *xf_keep = o->xf_keep;
    if (xf_keep && dl->mask_count) memset(xf_keep, 0, (size_t)dl->mask_count);
    for (int i = 0; i < dl->count; i++) {
        if (want && !(g_route[i] & want)) continue;
        DisplayListCmd c = dl->cmds[i];
        if (c.type == DL_XFORM) {
            const float *f = c.u.xf;
            xf_on = !(f[0] == 1.0f && f[1] == 0.0f && f[2] == 0.0f && f[3] == 1.0f && f[4] == 0.0f && f[5] == 0.0f);
            if (xf_on) { c.u.xf[4] -= dx; c.u.xf[5] -= dy; }
            out->cmds[n++] = c;
            continue;
        }
        if (xf_on) {
            if ((c.type == DL_MASK_BEGIN || c.type == DL_SHADOW) && xf_keep && c.u.mask_index >= 0 &&
                c.u.mask_index < dl->mask_count)
            {
                xf_keep[c.u.mask_index] = 1;
                /* (a layered mask's layers with it) */
                const DisplayMask *hm = &dl->masks[c.u.mask_index];
                for (int k = 1; hm->kind == 12 && k <= hm->nstops && c.u.mask_index + k < dl->mask_count; k++)
                    xf_keep[c.u.mask_index + k] = 1;
            }
            out->cmds[n++] = c;
            continue;
        }
        c.y -= dy;
        c.x -= dx;
        bool bracket = c.type == DL_MASK_BEGIN || c.type == DL_MASK_END;
        /* (a scroller's content the GPU process moves: all that was painted of it, wherever its rows) */
        bool moves_ = g_dl_sslots.n && c.slot > g_dl_sslots.n_anim && c.slot <= g_dl_sslots.n_anim + g_dl_sslots.n;
        if (moves_ && !bracket && (c.w <= 0.0f || c.h <= 0.0f)) continue;
        if (!bracket && !moves_ && (c.y + c.h < 0 || c.y > (float)h)) continue;
        if (c.type == DL_BORDER) { c.u.border.y -= dy; c.u.border.x -= dx; }
        out->cmds[n++] = c;
    }
    for (int i = 0; i < dl->mask_count; i++) {
        DisplayMask m = dl->masks[i];
        if (!(xf_keep && xf_keep[i])) {
            m.y -= dy;
            m.x -= dx;
            if (m.kind != 9) { m.iy -= dy; m.ix -= dx; }   /* (a filter's: a drop-shadow's offsets) */
            dl_mask_move_clip(&m, -dx, -dy);
        }
        out->masks[i] = m;
    }
    out->count = n;
    out->capacity = o->cap;
    out->mask_count = dl->mask_count;
    out->mask_capacity = o->mask_cap;
}

/* In a browser's tab (not a test run's), what stays put as the viewport
 * scrolls (fixed boxes, sticky ones stuck: DisplayListCmd.fix) is drawn as a
 * layer of its own, as Chrome composites them: the GPU process shows it over
 * the page's layer at the viewport's top however far it has scrolled ahead,
 * and the page's layer has nothing of it to show moved.  Which layer each
 * command goes to, in g_route: a mask's brackets and a transform to each
 * layer that draws something under them.  Whether any goes to the fixed one. */
static bool g_fixed_layers;
static bool g_comp_layers;      /* (animations the compositor runs: layers of their own, 4 << (k - 1)) */
static bool g_ui_page;          /* (the browser's own UI page: below) */
/* Which layers the list has commands for (bits past the page's, 1). */
/* (what the builder adds to an element's painting past the ranges it marks,
 * its text among them: the unmarked records right after a layer's own and
 * inside where those paint, that layer's too) */
static void comp_extend(DisplayList *dl) {
    for (int i = 0; i < dl->count; i++) {
        unsigned char k = dl->cmds[i].comp;
        if (!k || dl->cmds[i].fix) continue;
        int first = i, last = i;
        float b[4] = { 1e30f, 1e30f, -1e30f, -1e30f };
        for (int j = i; j < dl->count && dl->cmds[j].comp == k; j++) {
            const DisplayListCmd *c = &dl->cmds[j];
            last = j;
            if (c->type == DL_MASK_BEGIN || c->type == DL_MASK_END || c->type == DL_XFORM || c->w <= 0.0f || c->h <= 0.0f) continue;
            if (c->x < b[0]) b[0] = c->x;
            if (c->y < b[1]) b[1] = c->y;
            if (c->x + c->w > b[2]) b[2] = c->x + c->w;
            if (c->y + c->h > b[3]) b[3] = c->y + c->h;
        }
        int j = last + 1;
        for (; j < dl->count; j++) {
            DisplayListCmd *c = &dl->cmds[j];
            if (c->comp || c->fix || c->type == DL_MASK_BEGIN || c->type == DL_MASK_END || c->type == DL_XFORM) break;
            if (!(c->x >= b[0] - 1.0f && c->y >= b[1] - 1.0f && c->x + c->w <= b[2] + 1.0f && c->y + c->h <= b[3] + 1.0f)) break;
            c->comp = k;
        }
        (void)first;
        i = j - 1;
    }
}

/* (the animations the page has now: sticky groups numbered on from them,
 * whatever the list was built with) */
/* CYBER_LAYER_DEBUG=1: each frame's layers, what the sticky groups are sent as (tab log) */
static bool layer_debug(void) { static int on = -1; if (on < 0) on = getenv("CYBER_LAYER_DEBUG") ? 1 : 0; return on; }
static int g_nca_now;
/* (by animation layer: whether what it has is in a fixed box, shown over the fixed layer then) */
static unsigned char g_anim_fix[TG_ANIM_MAX + 1];
static unsigned char split_layers(const DisplayList *dl) {
    memset(g_anim_fix, 0, sizeof(g_anim_fix));
    if (g_comp_layers) comp_extend((DisplayList *)dl);
    {
        LayoutContext *lc_ = page_comp_layout();
        const LayoutCompAnim *ca_;
        g_nca_now = lc_ ? css_layout_comp_anims(lc_, &ca_) : 0;
        if (g_nca_now < 0) g_nca_now = 0;
    }
    if (g_route_cap < dl->count) {
        g_route_cap = dl->count;
        g_route = (unsigned char *)realloc(g_route, (size_t)g_route_cap);
        if (!g_route) { g_route_cap = 0; return false; }
    }
    enum { DEPTH = 64 };
    int open[DEPTH], depth = 0, lost = 0;      /* (lost: brackets deeper than that, sent to all) */
    unsigned char any = 0;
    for (int i = 0; i < dl->count; i++) {
        const DisplayListCmd *c = &dl->cmds[i];
        if (c->type == DL_MASK_BEGIN) {
            g_route[i] = 0;
            if (depth < DEPTH) open[depth++] = i;
            else { lost++; g_route[i] = 0xFF; }
            continue;
        }
        if (c->type == DL_MASK_END) {
            if (lost) { lost--; g_route[i] = 0xFF; continue; }
            if (!depth) { g_route[i] = 1; continue; }
            int b = open[--depth];
            if (!g_route[b]) g_route[b] = 1;
            g_route[i] = g_route[b];
            continue;
        }
        if (c->type == DL_XFORM) { g_route[i] = 0xFF; continue; }
        int ck = c->comp;
        if (ck > dl->stk_k0 && ck <= dl->stk_k0 + dl->stk_n) {
            /* (a sticky group's: what its box paints across from where it is, not a part placed
             * far off (Wikipedia's pulsing dot by the title, in the sidebar's subtree), which stays
             * with the page) */
            const float *gb = dl->stk[ck - dl->stk_k0 - 1].box;
            ck = c->w > 0.0f && (c->x + c->w < gb[0] - 16.0f || c->x > gb[2] + 16.0f) ? 0 : ck - dl->stk_k0 + g_nca_now;
        }
        else if (ck > g_nca_now) ck = 0;   /* (an animation the page no longer has) */
        /* (an animation's in a fixed box: its own layer still, as before transformed fixed content joined the fixed one) */
        bool anim_ = g_comp_layers && ck > 0 && ck < TG_ANIM_MAX;
        unsigned char r = anim_ && c->comp && ck <= g_nca_now ? (unsigned char)(4u << (ck - 1)) : g_fixed_layers && c->fix ? 2 : anim_ ? (unsigned char)(4u << (ck - 1)) : 1;
        if (r >= 4 && c->fix && g_fixed_layers && c->type != DL_XFORM) g_anim_fix[ck] = 1;
        any |= r & ~1u;
        g_route[i] = r;
        for (int k = 0; k < depth; k++) g_route[open[k]] |= r;
    }
    while (depth) { int b = open[--depth]; if (!g_route[b]) g_route[b] = 1; }
    if (layer_debug()) {
        int per[9] = { 0 }, comp_cmds[16] = { 0 };
        for (int i = 0; i < dl->count; i++) {
            for (int b = 0; b < 8; b++) if (g_route[i] != 0xFF && (g_route[i] & (1u << b))) per[b]++;
            if (dl->cmds[i].comp < 16) comp_cmds[dl->cmds[i].comp]++;
        }
        fprintf(stderr, "[layers] nca %d stk_k0 %d stk_n %d; route bits 0..7: %d %d %d %d %d %d %d %d; comp 1..6: %d %d %d %d %d %d\n",
                g_nca_now, dl->stk_k0, dl->stk_n, per[0], per[1], per[2], per[3], per[4], per[5], per[6], per[7],
                comp_cmds[1], comp_cmds[2], comp_cmds[3], comp_cmds[4], comp_cmds[5], comp_cmds[6]);
    }
    return any;
}

/* The last frame's list as sent, and where its layer lay: what the next one
 * changed is drawn again, the rest kept (frame_damage, TG_DAMAGE), as a
 * browser repaints only what an animation's frame invalidated. */
static DisplayListCmd *g_prev_cmds;
static DisplayMask *g_prev_masks;
static int g_prev_n, g_prev_nm, g_prev_cap, g_prev_mcap;
static uint32_t g_prev_origin, g_prev_h, g_prev_w;
static bool g_prev_ok;

/* (rectangle x y w h under affine f, into the bounds d) */
static void dmg_add(float *d, const float *f, float x, float y, float w, float h) {
    float xs[2] = { x, x + w }, ys[2] = { y, y + h };
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 2; j++) {
            float X = f[0] * xs[i] + f[2] * ys[j] + f[4], Y = f[1] * xs[i] + f[3] * ys[j] + f[5];
            if (X < d[0]) d[0] = X;
            if (Y < d[1]) d[1] = Y;
            if (X > d[2]) d[2] = X;
            if (Y > d[3]) d[3] = Y;
        }
}

/* (where mask m can paint: its box, a filter's or a blend's reach past it) */
static void dmg_mask(float *d, const float *f, const DisplayMask *m) {
    float g = m->blur * 3.0f + 4.0f;
    if (m->kind == 8 || m->kind == 9 || m->kind == 10) g += 64.0f + fabsf(m->ix) + fabsf(m->iy);
    dmg_add(d, f, m->x - g, m->y - g, m->w + 2.0f * g, m->h + 2.0f * g);
    if ((m->kind == 3 || m->kind == 7) && m->iw > 0.0f && m->ih > 0.0f) dmg_add(d, f, m->ix, m->iy, m->iw, m->ih);
}

static bool mask_same(const DisplayList *dl, int m) {
    if (m < 0 || m >= dl->mask_count || m >= g_prev_nm) return false;
    int n = dl->masks[m].kind == 12 ? 1 + dl->masks[m].nstops : 1;
    for (int k = 0; k < n && m + k < dl->mask_count; k++)
        if (memcmp(&dl->masks[m + k], &g_prev_masks[m + k], sizeof(DisplayMask))) return false;
    return true;
}

/* What of the layer differs from the last frame's (x0 y0 x1 y1, empty when
 * nothing does); false when that can't be said (another place or size, other
 * records): all of it is drawn again. */
static bool frame_damage(const DisplayList *dl, uint32_t origin, uint32_t h, int32_t out[4]) {
    if (!g_prev_ok || origin != g_prev_origin || h != g_prev_h || g_width != g_prev_w || dl->count != g_prev_n ||
        dl->mask_count != g_prev_nm)
        return false;
    float d[4] = { 1e30f, 1e30f, -1e30f, -1e30f };
    float xa[6] = { 1, 0, 0, 1, 0, 0 }, xb[6] = { 1, 0, 0, 1, 0, 0 };
    bool xdiff = false;
    enum { DEPTH = 64 };
    int open[DEPTH], depth = 0;         /* (the masks open in the new list: a filter spreads what changes in it) */
    for (int i = 0; i < dl->count; i++) {
        const DisplayListCmd *a = &g_prev_cmds[i], *b = &dl->cmds[i];
        if (a->type != b->type) return false;
        bool same = memcmp(a, b, sizeof(*a)) == 0;
        if (b->type == DL_XFORM) {
            memcpy(xa, a->u.xf, sizeof(xa));
            memcpy(xb, b->u.xf, sizeof(xb));
            xdiff = memcmp(xa, xb, sizeof(xa)) != 0;
            continue;
        }
        if (b->type == DL_MASK_END) {
            if (depth) depth--;
            continue;
        }
        bool mref = b->type == DL_MASK_BEGIN || b->type == DL_SHADOW;
        bool mdiff = mref && (a->u.mask_index != b->u.mask_index || !mask_same(dl, b->u.mask_index));
        if (b->type == DL_MASK_BEGIN) {
            if (depth < DEPTH) open[depth++] = b->u.mask_index;
            else return false;
        }
        if (same && !xdiff && !mdiff) continue;
        if (mref) {
            if (a->u.mask_index >= 0 && a->u.mask_index < g_prev_nm) dmg_mask(d, xa, &g_prev_masks[a->u.mask_index]);
            if (b->u.mask_index >= 0 && b->u.mask_index < dl->mask_count) dmg_mask(d, xb, &dl->masks[b->u.mask_index]);
            if (b->type == DL_MASK_BEGIN) continue;
        }
        dmg_add(d, xa, a->x - 1.0f, a->y - 1.0f, a->w + 2.0f, a->h + 2.0f);
        dmg_add(d, xb, b->x - 1.0f, b->y - 1.0f, b->w + 2.0f, b->h + 2.0f);
        /* (inside a filter or a blend: what it does with the change reaches further) */
        for (int k = 0; k < depth; k++) {
            int m = open[k];
            if (m >= 0 && m < dl->mask_count && (dl->masks[m].kind == 8 || dl->masks[m].kind == 9 || dl->masks[m].kind == 10))
                dmg_mask(d, xb, &dl->masks[m]);
        }
    }
    if (d[2] < d[0]) { out[0] = out[1] = out[2] = out[3] = 0; return true; }
    float x0 = floorf(d[0]) - 2.0f, y0 = floorf(d[1]) - 2.0f, x1 = ceilf(d[2]) + 2.0f, y1 = ceilf(d[3]) + 2.0f;
    out[0] = x0 < 0.0f ? 0 : x0 > (float)g_width ? (int32_t)g_width : (int32_t)x0;
    out[1] = y0 < 0.0f ? 0 : y0 > (float)h ? (int32_t)h : (int32_t)y0;
    out[2] = x1 < 0.0f ? 0 : x1 > (float)g_width ? (int32_t)g_width : (int32_t)x1;
    out[3] = y1 < 0.0f ? 0 : y1 > (float)h ? (int32_t)h : (int32_t)y1;
    if (out[2] <= out[0] || out[3] <= out[1]) out[0] = out[1] = out[2] = out[3] = 0;
    return true;
}

/* (the list just sent, kept for the next frame's comparison) */
static void keep_frame(const DisplayList *dl, uint32_t origin, uint32_t h) {
    if (g_prev_cap < dl->count) {
        DisplayListCmd *c = (DisplayListCmd *)realloc(g_prev_cmds, (size_t)dl->count * sizeof(*c));
        if (!c) { g_prev_ok = false; return; }
        g_prev_cmds = c;
        g_prev_cap = dl->count;
    }
    if (g_prev_mcap < dl->mask_count) {
        DisplayMask *m = (DisplayMask *)realloc(g_prev_masks, (size_t)dl->mask_count * sizeof(*m));
        if (!m) { g_prev_ok = false; return; }
        g_prev_masks = m;
        g_prev_mcap = dl->mask_count;
    }
    if (dl->count) memcpy(g_prev_cmds, dl->cmds, (size_t)dl->count * sizeof(*dl->cmds));
    if (dl->mask_count) memcpy(g_prev_masks, dl->masks, (size_t)dl->mask_count * sizeof(*dl->masks));
    g_prev_n = dl->count;
    g_prev_nm = dl->mask_count;
    g_prev_origin = origin;
    g_prev_h = h;
    g_prev_w = g_width;
    g_prev_ok = true;
}

/* Where the last frame's layer lay in the page: the GPU process shows no
 * further than it while scrolling ahead of the next. */
static bool g_scroll_up;           /* (the last scroll was up: paint() draws further above) */
static uint32_t g_shown_origin, g_shown_layer_h;
static bool g_shown_any;
/* How far what the screen shows now is from the viewport here: scrolled
 * further than the last frame reaches, the screen stops at its edge until
 * the next comes; a click goes to what is shown where it was made. */
static int32_t shown_offset(void) {
    if (!g_shown_any) return 0;
    int64_t lo = g_shown_origin, hi = (int64_t)g_shown_origin + g_shown_layer_h - g_height;
    if (hi < lo) hi = lo;
    int64_t s = g_scroll, shown = s < lo ? lo : s > hi ? hi : s;
    return (int32_t)(shown - s);
}

/* The frame around the viewport (a layer, a viewport more above and
 * below) to the GPU process, which draws it into this tab's content and
 * shows the viewport's part, moving it at once when the user scrolls; the
 * next goes when it has (GT_FRAME_DONE).  The UI hears the frame's size and
 * scroll position. */
static void paint(void) {
    /* (a test run's: nobody watching, and a frame shown waits for the screen) */
    if (page_clock_virtual()) { g_need_paint = false; return; }
    PageFrame *f = page_frame();
    if (!f->valid) return;
    clamp_scroll();
    /* (a viewport's worth above and below: scrolling shows what is drawn
     * already until the next frame comes, the GPU process keeping inside it) */
    /* (two viewports the way the user last scrolled, one the other: a page
     * busy with its own work still has drawn where the scroll is going, as
     * Chrome's compositor draws further ahead in the scroll's direction) */
    /* (and further since the GPU process draws a window of it as it scrolls:
     * ten viewports ahead, four behind, as Chrome's interest area reaches
     * thousands of pixels past the viewport) */
    uint32_t ahead = 10 * g_height, behind = 4 * g_height;
    uint32_t above = g_scroll_up ? ahead : behind, below = g_scroll_up ? behind : ahead;
    uint32_t origin = g_scroll > above ? g_scroll - above : 0;
    uint32_t layer_h = g_scroll - origin + g_height + below;
    if (g_content_height > origin && layer_h > g_content_height - origin) layer_h = g_content_height - origin;
    if (layer_h < g_height) layer_h = g_height;
    if (layer_h > 65536) layer_h = 65536;
    /* (the last frame's layer kept while it still holds the viewport and a
     * viewport's more the way it is scrolling (or the page's end): a frame
     * then differs from the last only where the page changed, and the GPU
     * process draws only that (TG_DAMAGE), where moving the layer drew all
     * of it again, 20 ms and more, under the scroll; Chrome's tiles stay
     * put in the page the same way) */
    if (g_prev_ok && g_prev_w == g_width && g_shown_any) {
        uint64_t top = g_shown_origin, bottom = (uint64_t)g_shown_origin + g_shown_layer_h;
        uint64_t need_top = g_scroll_up && g_scroll > 5 * g_height ? g_scroll - 5 * g_height : (g_scroll_up ? 0 : g_scroll);
        uint64_t need_bottom = (uint64_t)g_scroll + g_height + (g_scroll_up ? 0 : 5 * g_height);
        if (need_bottom > g_content_height) need_bottom = g_content_height > (uint64_t)g_scroll + g_height ? g_content_height : (uint64_t)g_scroll + g_height;
        if (top <= need_top && bottom >= need_bottom && bottom <= (g_content_height > (uint64_t)g_scroll + g_height ? g_content_height : (uint64_t)g_scroll + g_height)) {
            origin = g_shown_origin;
            layer_h = g_shown_layer_h;
        }
    }
    g_shown_origin = origin;
    g_shown_layer_h = layer_h;
    g_shown_any = true;
    unsigned char layers = g_fixed_layers || g_comp_layers ? split_layers(&f->dl) : 0;
    if (layers & ~3u) prepare_anim_layers(&f->dl, &layers);
    bool layered = (layers & 2) != 0;
    shift_frame(&g_main_layer, &f->dl, 0.0f, (float)origin, layer_h, layers ? 1 : 0);
    text_shaper_frame_uses(&f->dl);     /* (what scrolls into the layer later is on screen too) */
    GpuFrame hdr = { ++g_frame_no, g_width, layer_h, 0, 0, origin, g_height, g_scroll, g_scroll_seq, g_content_height };
    uint32_t keep = 0;
    if (layered) {
        /* (its layer first: the GPU process takes it with the frame of its number) */
        shift_frame(&g_fixed_layer, &f->dl, 0.0f, (float)g_scroll, g_height, 2);
        GpuFrame lh = { hdr.frame, g_width, g_height, 0, 0, g_scroll, g_height, g_scroll, g_scroll_seq, g_content_height };
        static uint32_t sent_w, sent_h;
        /* (the same as the last frame's: kept where it is, TG_KEEP) */
        if (same_list(&g_fixed_sent, &g_fixed_layer.dl) && !g_resend_layers && sent_w == g_width && sent_h == g_height) {
            keep |= TG_KEEP_FIXED;
        } else {
            gpu_client_send_layer(&g_fixed_layer.dl, &lh);
            sent_w = g_width;
            sent_h = g_height;
            trace("fixed layer", (unsigned)g_fixed_layer.dl.count);
        }
    }
    if (g_comp_layers) keep |= send_anim_layers(&f->dl, layers, &hdr);
    anims_table_note();
    /* (the page's frames paced to the display's refresh, the GPU process's to say; not on a virtual clock) */
    if (g_comp_layers) {
        extern void timer_set_display_ms(double ms);
        TgProps *pp_ = gpu_client_props();
        /* (the UI page's at 60 a second, as the GPU process draws it: at the display's 2 ms its loading bar
         * and busy marks laid it out 1,500 times a second while another tab loaded) */
        if (pp_) timer_set_display_ms(g_ui_page ? 1000.0 / 60.0 : pp_->period);
    }
    if (!layered) g_fixed_sent.ok = false;
    if (keep) {
        TgKeep tk = { hdr.frame, keep };
        gpu_client_send_keep(&tk);
    }
    g_resend_layers = false;
    slots_prepare(&f->dl, layers, hdr.frame);
    {
        int32_t r[4];
        if (frame_damage(&g_main_layer.dl, origin, layer_h, r)) {
            TgDamage dmg = { hdr.frame, r[0], r[1], r[2], r[3] };
            gpu_client_send_damage(&dmg);
            trace("damage rows", (unsigned)(dmg.y1 - dmg.y0));
        }
    }
    if (!gpu_client_send(&g_main_layer.dl, &hdr)) {
        g_prev_ok = false;
        fprintf(stderr, "[tab %u] the GPU process isn't answering\n", g_tab);
        g_need_paint = false;
        return;
    }
    keep_frame(&g_main_layer.dl, origin, layer_h);
    trace("frame sent", g_frame_no);
    TuFrame fr = { g_frame_no, keys_scroll_viewport() ? TU_FRAME_KEYS_SCROLL : 0u, g_width, g_height, g_scroll, g_content_height, g_scroll_seq };
    chan_send(&g_chan, TU_FRAME, &fr, sizeof(fr), 1000);
    g_in_flight = true;
    g_in_flight_at = GetTickCount64();
    g_need_paint = false;
}

/* ---- animations the compositor runs ---- */

static double qpc_ms(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

/* ---- Animations the tab drives (proto.h TG_SLOTS) ----
 *
 * As HarmonyOS's apps animate the nodes their render service keeps: what
 * each slot's element paints is in the frame's list at rest, and the tab
 * moves it, the GPU process only drawing.  At each frame the page's thread
 * samples each slot's animation (css_layout_slot_sample) into a curve here;
 * this compositor thread then writes, every 4 ms while one moves, every
 * slot's place and opacity at the time the GPU process says its next draw
 * shows (TgProps.show_at) into the table in the draw channel's shared
 * arena: no message, no call into the GPU process, no layout or list for
 * the page's thread; the GPU process reads the table at each vsync. */
typedef struct SlotCurve {
    uint32_t ns;                /* samples: over one cycle (loop), else over [0, span] both ends in */
    bool loop;
    double span, q0;            /* ms; sample 0's time on the performance counter */
    float s[TG_ANIM_SAMPLES][7];
    /* (what it was sampled of, for the next frame to keep it: the animation, and sample 0's page time) */
    bool valid, script;
    uint32_t el;
    int ps;
    double a_span, a_end, t_first;
} SlotCurve;
static uint64_t g_sc_hash[2];             /* (css_layout_slots_hash of the layout each bank is of) */
static SlotCurve g_sc[2][TG_SLOT_MAX];    /* (by the frame's parity: the GPU process may show the last frame still) */
static uint32_t g_sc_n[2], g_sc_frame[2];
static CRITICAL_SECTION g_sc_cs;
static HANDLE g_sc_wake;
static bool g_sc_on;
/* (the compositor's layers each bank's frame has (TG_ANIM): their place and samples over a cycle, as sent;
 * the thread writes where each is at every read of the GPU process's, which draws it there) */
typedef struct AnimCurve {
    bool on;
    uint32_t pad, n;
    int32_t x, y;
    double cycle, t0;
    float s[TG_ANIM_SAMPLES][7];
} AnimCurve;
static AnimCurve g_ac[2][TG_ANIM_MAX];
static AnimCurve g_ac_next[TG_ANIM_MAX];   /* (the frame being sent's, slots_prepare's to put in its bank) */
static void anims_table_note(void);

/* (scrollers the GPU process moves, by bank: scroll_slot_hook below) */
typedef struct SsBank {
    uint32_t n, base;
    uint32_t el[DL_SSLOT_MAX];
    float bx[DL_SSLOT_MAX], by[DL_SSLOT_MAX], clip[DL_SSLOT_MAX][4], margin[DL_SSLOT_MAX], maxy[DL_SSLOT_MAX];
} SsBank;
static uint32_t g_ss_latch_el;   /* (the scroller a wheel step moved last, 0 another or none: TgPropBank.ss_latch) */
static uint32_t g_scroll_seq_taken;   /* (the last UtScroll taken: TgPropBank.ss_seq) */
static SsBank g_ss[2];

static void slot_at(const SlotCurve *c, double q, float out[7]) {
    double x = c->span > 0.0 ? (q - c->q0) / c->span : 1.0;
    uint32_t i0, i1;
    float fr;
    if (c->loop) {
        x -= floor(x);
        double pos = x * c->ns;
        i0 = (uint32_t)pos % c->ns;
        i1 = (i0 + 1) % c->ns;
        fr = (float)(pos - floor(pos));
    } else {
        x = x < 0.0 ? 0.0 : x > 1.0 ? 1.0 : x;
        double pos = x * (c->ns - 1);
        i0 = (uint32_t)pos;
        if (i0 >= c->ns - 1) { memcpy(out, c->s[c->ns - 1], 7 * sizeof(float)); return; }
        i1 = i0 + 1;
        fr = (float)(pos - i0);
    }
    for (int k = 0; k < 7; k++) out[k] = c->s[i0][k] + (c->s[i1][k] - c->s[i0][k]) * fr;
}

static double qpc_ms(void);
/* Bank bk of the table, for time q (g_sc_cs held); whether any of its slots moves past q. */
static bool slots_write(int bk, double q) {
    TgProps *p = gpu_client_props();
    if (!p) return false;
    TgPropBank *b = &p->bank[bk];
    uint32_t sq = __atomic_load_n(&b->seq, __ATOMIC_RELAXED) & ~1u;
    __atomic_store_n(&b->seq, sq + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    bool active = false;
    b->frame = g_sc_frame[bk];
    b->n = g_sc_n[bk];
    b->nss = g_ss[bk].n;
    b->ss_seq = g_scroll_seq_taken;
    b->ss_latch = 0;
    for (uint32_t j = 0; j < g_ss[bk].n && j < TG_SSLOT_MAX; j++) {
        b->ss_slot[j] = g_ss[bk].base + j + 1;
        memcpy(b->ss_clip[j], g_ss[bk].clip[j], sizeof(b->ss_clip[j]));
        /* (the translation y while what was painted covers the box and the scroll is in its range) */
        float by = g_ss[bk].by[j], M = g_ss[bk].margin[j], mx = g_ss[bk].maxy[j];
        float lo = by + M < mx ? by + M : mx, hi = by - M > 0.0f ? by - M : 0.0f;
        b->ss_lim[j][0] = by - lo;
        b->ss_lim[j][1] = by - hi;
        if (g_ss_latch_el && g_ss[bk].el[j] == g_ss_latch_el) b->ss_latch = j + 1;
    }
    for (uint32_t k = 0; k < g_sc_n[bk]; k++) {
        float v[7];
        slot_at(&g_sc[bk][k], q, v);
        memcpy(b->m[k], v, sizeof(v));
        b->m[k][7] = 0.0f;
        active = active || g_sc[bk][k].loop || q < g_sc[bk][k].q0 + g_sc[bk][k].span;
        /* (an <svg> child's: its move in the vector image's pixels, its parent's matrix's linear part
         * taking the move in its user space there; its opacity) */
        const float *L = k < SVG_SLOT_LIN_MAX ? g_svg_slot_lin[k] : NULL;
        float *vo = b->vec[k];
        if (L && (L[0] != 0.0f || L[1] != 0.0f || L[2] != 0.0f || L[3] != 0.0f)) {
            vo[0] = L[0] * v[4] + L[2] * v[5];
            vo[1] = L[1] * v[4] + L[3] * v[5];
            vo[2] = v[6] < 0.0f ? 0.0f : v[6] > 1.0f ? 1.0f : v[6];
            vo[3] = 1.0f;
        } else vo[3] = 0.0f;
    }
    /* (the compositor's layers: each where its cycle has it at q, in the page; a sticky group's is the
     * scroll's, not written here) */
    for (int k = 0; k < TG_ANIM_MAX; k++) {
        const AnimCurve *a = &g_ac[bk][k];
        float *o = b->anim[k];
        if (!a->on || a->pad == 1 || a->n < 2 || !(a->cycle > 0.0)) { o[7] = 0.0f; continue; }
        double ph = fmod(q - a->t0, a->cycle);
        if (ph < 0) ph += a->cycle;
        double pos = ph / a->cycle * a->n;
        uint32_t i0 = (uint32_t)pos % a->n, i1 = (i0 + 1) % a->n;
        float fr = (float)(pos - floor(pos)), m[7];
        for (int j = 0; j < 7; j++) m[j] = a->s[i0][j] + (a->s[i1][j] - a->s[i0][j]) * fr;
        o[0] = m[0]; o[1] = m[1]; o[2] = m[2]; o[3] = m[3];
        o[4] = m[0] * (float)a->x + m[2] * (float)a->y + m[4];
        o[5] = m[1] * (float)a->x + m[3] * (float)a->y + m[5];
        o[6] = m[6] < 0.0f ? 0.0f : m[6] > 1.0f ? 1.0f : m[6];
        o[7] = 1.0f;
        if (a->pad == 0) active = true;
    }
    b->active = active;
    __atomic_store_n(&b->seq, sq + 2, __ATOMIC_RELEASE);
    return active;
}

static DWORD WINAPI slot_thread(LPVOID u) {
    (void)u;
    HANDLE tm = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    if (!tm) tm = CreateWaitableTimerW(NULL, TRUE, NULL);
    bool active = false;
    double last_ra = 0.0, period_ = 0.0;   /* (period_: between the GPU process's reads, averaged) */
    static double lead = -1.0;
    if (lead < 0.0) { const char *e_ = getenv("CYBER_COMP_LEAD_MS"); lead = e_ ? atof(e_) : 0.8; }
    for (;;) {
        /* (while something moves: just before each read of the GPU process's (TgProps.read_at), for what it
         * draws then; when it isn't pacing to the display, every 4 ms) */
        double ra_ = 0.0;
        if (!active || !tm) {
            WaitForSingleObject(g_sc_wake, active ? 4 : INFINITE);
        } else {
            TgProps *p0 = gpu_client_props();
            double now0 = qpc_ms(), due_ms = 4.0;
            ra_ = p0 ? p0->read_at : 0.0;
            bool paced = ra_ > now0 - 1.0 && ra_ < now0 + 50.0;
            bool fresh = paced && ra_ != last_ra;
            if (fresh) {
                due_ms = ra_ - lead - now0;
                double d_ = ra_ - last_ra;
                if (last_ra > 0.0 && d_ > 0.5 && d_ < 50.0) period_ = period_ > 0.0 ? period_ * 0.9 + d_ * 0.1 : d_;
            }
            /* (written for that read: until about when the GPU process says the next, then as often as that's late) */
            else if (paced) { due_ms = last_ra + (period_ > 0.0 ? period_ : 2.0) - 1.5 * lead - now0; if (due_ms < 0.25) due_ms = 0.25; }
            else ra_ = 0.0;
            if (due_ms > 0.05) {
                LARGE_INTEGER due;
                due.QuadPart = -(LONGLONG)(due_ms * 10000.0);
                SetWaitableTimer(tm, &due, 0, NULL, NULL, FALSE);
                HANDLE hs[2] = { g_sc_wake, tm };
                WaitForMultipleObjects(2, hs, FALSE, INFINITE);
            }
            if (paced && !fresh) continue;
        }
        EnterCriticalSection(&g_sc_cs);
        active = false;
        TgProps *p = gpu_client_props();
        double now = qpc_ms(), q = now + 8.0;
        uint32_t shown = 0;
        if (p) {
            double rs = p->read_show, sa = p->show_at;
            if (ra_ > 0.0 && rs > now && rs < now + 100.0) q = rs;      /* (what the GPU process draws at that read shows then) */
            else if (sa > now && sa < now + 100.0) q = sa;              /* (when its next draw shows) */
            shown = p->shown;
        }
        if (ra_ > 0.0) last_ra = ra_;
        /* (both banks: the frame shown and the one coming; one the GPU process has passed, not) */
        for (int bk = 0; bk < 2; bk++) {
            /* (a bank of the compositor's animations only, no slots: written too, or a spinner froze where its frame left it) */
            bool anims_ = false;
            for (int k = 0; k < TG_ANIM_MAX && !anims_; k++) anims_ = g_ac[bk][k].on && g_ac[bk][k].pad != 1;
            if (!g_sc_n[bk] && !anims_) continue;
            uint32_t d = g_sc_frame[bk] - shown;
            bool behind = shown && d != 0 && d >= 0x80000000u;
            if (behind) continue;
            if (slots_write(bk, q)) active = true;
        }
        LeaveCriticalSection(&g_sc_cs);
    }
    return 0;
}

/* ---- Inline slots: script moving an element by its own style at every frame (GSAP's) ----
 * An element whose inline style changes in transform and opacity alone, three times within 300 ms, is
 * laid out at rest as a slot (css_layout_inline_slot_set); its later such changes go to the table as they
 * come (inline_slot_hook), no frame of the page's for them; still for 700 ms, it is laid out as it is again. */
static struct { NodeId el; int n; double first, last; bool on; } g_hot[32];
static int g_hot_n;
static bool g_slots_env = true;
static bool inline_slot_hook(NodeId el, const char *old, const char *now) {
    if (!g_slots_env || !g_comp_layers || !el) return false;
    if (!css_layout_inline_tfop_only(old, now)) return false;
    double t = qpc_ms();
    int h = 0;
    while (h < g_hot_n && g_hot[h].el != el) h++;
    if (h == g_hot_n) {
        if (g_hot_n == 32) return false;
        g_hot_n++;
        g_hot[h].el = el; g_hot[h].n = 0; g_hot[h].first = t; g_hot[h].on = false;
    }
    if (t - g_hot[h].last > 300.0) { g_hot[h].n = 0; g_hot[h].first = t; }
    g_hot[h].n++;
    g_hot[h].last = t;
    if (!g_hot[h].on && g_hot[h].n >= 3) { g_hot[h].on = true; css_layout_inline_slot_set(el, true); return false; }
    LayoutContext *lc = page_comp_layout();
    int k1 = lc ? css_layout_slot_of_el(lc, el) : 0;
    const LayoutSlot *sl;
    int n = lc ? css_layout_slots(lc, &sl) : 0;
    if (!g_sc_on || !k1 || k1 > n || !sl[k1 - 1].inl) return false;
    int bk = (int)(g_frame_no & 1);
    if (g_sc_frame[bk] != g_frame_no || g_sc_hash[bk] != css_layout_slots_hash() || (int)g_sc_n[bk] < k1) return false;
    float v[7];
    if (!css_layout_slot_sample_text(lc, k1 - 1, now, v)) return false;
    EnterCriticalSection(&g_sc_cs);
    SlotCurve *c = &g_sc[bk][k1 - 1];
    for (uint32_t j = 0; j < c->ns; j++) memcpy(c->s[j], v, sizeof(v));
    slots_write(bk, qpc_ms());
    LeaveCriticalSection(&g_sc_cs);
    return true;
}
/* (at a frame: those still for 700 ms laid out as they are again) */
static void inline_slots_expire(void) {
    double t = qpc_ms();
    for (int h = 0; h < g_hot_n;) {
        if (t - g_hot[h].last > 700.0) {
            if (g_hot[h].on) { css_layout_inline_slot_set(g_hot[h].el, false); page_request_layout(); }
            g_hot[h] = g_hot[--g_hot_n];
            continue;
        }
        h++;
    }
}

/* At a frame: each slot's animation sampled into its curve, the table
 * written for now, the thread woken; TG_SLOTS before the frame.  A slot
 * painted in another layer than the page's (fixed, an animation's) can't be
 * drawn from the table: not a slot again, the page laid out anew. */
/* Whether p, the last frame's curve of slot k, is still a's: the same animation, and two of its samples yet
 * to come (one cycle on, for a loop) what sampling them now gives.  CYBER_SLOT_REUSE=0: every frame sampled. */
static int g_keep_why;   /* (CYBER_SLOT_LOG=2: why the last curve was not kept) */
static bool slot_curve_keep(LayoutContext *lc, int k, const LayoutSlot *a, const SlotCurve *p, bool have, double t0) {
    static int on = -1;
    if (on < 0) { const char *e_ = getenv("CYBER_SLOT_REUSE"); on = !(e_ && e_[0] == '0'); }
    g_keep_why = 1;
    if (!on || !have || !p->valid || p->el != a->el || p->ps != a->ps || p->loop != a->loop || p->script != a->script ||
        (a->loop && p->a_span != a->span) || p->ns < 8 || !(p->span > 0.0))
        return false;
    g_keep_why = 2;
    /* (one that ends: the same end, its span from a later start (each layout says it from then) the same curve) */
    if (!a->loop && fabs(p->a_end - (a->t0 + a->span)) > 0.5) return false;
    g_keep_why = 3;
    double el = t0 - p->t_first;
    if (!(el >= 0.0)) return false;
    uint32_t ns = p->ns, js[2];
    double dts[2];
    if (p->loop) {
        double step = p->span / ns, ph = fmod(el, p->span);
        js[0] = ((uint32_t)floor(ph / step) + 1) % ns;
        js[1] = (js[0] + ns / 2) % ns;
        for (int i = 0; i < 2; i++) { dts[i] = js[i] * step - ph; if (dts[i] < 0.0) dts[i] += p->span; }
    } else {
        double step = p->span / (ns - 1);
        double jf = ceil(el / step);
        if (jf > ns - 1) return false;
        js[0] = (uint32_t)jf;
        /* (the second one before the end: at its end the animation is over, no value, and the curve was made
         * again every frame, all its samples) */
        js[1] = js[0] < ns - 2 ? ns - 2 : js[0];
        for (int i = 0; i < 2; i++) dts[i] = p->t_first + js[i] * step - t0;
    }
    for (int i = 0; i < 2; i++) {
        float v[7];
        bool got;
        if (p->script) {
            extern bool page_web_anim_sample(uint32_t el, double t, char *buf, size_t cap);
            char tx[512];
            got = page_web_anim_sample(a->el, t0 + dts[i], tx, sizeof tx) && css_layout_slot_sample_text(lc, k, tx, v);
        } else got = css_layout_slot_sample(lc, k, t0 + dts[i], v);
        if (!got) {
            g_keep_why = 10 + i;
            static int lg2_ = -1;
            if (lg2_ < 0) { const char *e_ = getenv("CYBER_SLOT_LOG"); lg2_ = e_ && e_[0] == '2'; }
            if (lg2_) fprintf(stderr, "[slots]   keep %d: sample %d none (j %u of %u, el %.1f, at +%.1f)\n", k + 1, i, js[i], ns, el, dts[i]);
            return false;
        }
        g_keep_why = 4 + i;
        const float *w = p->s[js[i]];
        for (int q = 0; q < 7; q++)
            if (fabsf(v[q] - w[q]) > (q < 4 ? 1e-4f : q < 6 ? 0.02f : 1e-3f)) {
                static int lg_ = -1;
                if (lg_ < 0) { const char *e_ = getenv("CYBER_SLOT_LOG"); lg_ = e_ && e_[0] == '2'; }
                if (lg_) fprintf(stderr, "[slots]   keep %d: sample %d value %d %g, kept %g (j %u of %u, el %.1f)\n", k + 1, i, q, v[q], w[q], js[i], ns, el);
                return false;
            }
    }
    return true;
}

/* ---- Scrollers the GPU process moves (display_list.h DlScrollSlots) ----
 * Each bank's frame's: its scrollers' slots (from base + 1), where their content was painted (bx, by), how
 * far it was painted past them; a scroll's step moves the slot (scroll_slot_hook), no list built for it. */
static double g_ss_upd;
static bool g_ss_took;      /* (a step moved a slot: flush_scroll's frame not needed for it) */
static bool g_in_wheel;     /* (in flush_scroll's page_wheel: what the hook sees is the wheel's) */
/* (a scroller kept out of slots (some of it in another layer for a while: a reply's fade-in on a chat
 * switch) is tried again at a wheel this long after, longer each time it is kept out again soon after;
 * once for good, every scroll after a Gemini chat switch built the list again at each step) */
static double g_ss_blk_at, g_ss_unblk_at, g_ss_blk_wait = 1500.0;
static double qpc_ms(void);
static void ss_block(uint32_t el) {
    display_list_sslot_block(el);
    double now = qpc_ms();
    if (g_ss_unblk_at && now - g_ss_unblk_at < 3000.0) { g_ss_blk_wait *= 2.0; if (g_ss_blk_wait > 30000.0) g_ss_blk_wait = 30000.0; }
    else g_ss_blk_wait = 1500.0;
    g_ss_blk_at = now;
}
static int g_ss_log = -1;
static bool scroll_slot_hook(NodeId el, float x, float y) {
    if (!g_sc_on || !g_slots_env || !el) return false;
    int bk = (int)(g_frame_no & 1);
    if (g_sc_frame[bk] != g_frame_no) return false;
    int j = -1;
    for (uint32_t k = 0; k < g_ss[bk].n; k++) if (g_ss[bk].el[k] == el) j = (int)k;
    if (j < 0) {
        /* (a wheel moved another scroller: the GPU process moves this one's no more) */
        if (g_in_wheel && g_ss_latch_el) {
            g_ss_latch_el = 0;
            EnterCriticalSection(&g_sc_cs);
            for (int b2 = 0; b2 < 2; b2++) if (g_sc_frame[b2]) slots_write(b2, qpc_ms());
            LeaveCriticalSection(&g_sc_cs);
        }
        return false;
    }
    if (g_in_wheel) g_ss_latch_el = el;
    float tx = g_ss[bk].bx[j] - x, ty = g_ss[bk].by[j] - y, M = g_ss[bk].margin[j];
    /* (past what was painted: a list now; half way there: one at the next turn, the slot moved meanwhile) */
    if (!(M > 0.0f) || fabsf(tx) > M || fabsf(ty) > M) {
        if (g_ss_log > 0) fprintf(stderr, "[sslot] %u past its paint (%.0f, %.0f of %.0f)\n", (unsigned)el, tx, ty, M);
        return false;
    }
    /* (a sticky box in it stuck or come loose: a list now) */
    if (!display_list_sslot_still(el)) {
        if (g_ss_log > 0) fprintf(stderr, "[sslot] %u: a sticky box in it changed\n", (unsigned)el);
        return false;
    }
    if (fabsf(tx) > M * 0.5f || fabsf(ty) > M * 0.5f) g_dom_scrolls.paint = true;
    double now = qpc_ms();
    EnterCriticalSection(&g_sc_cs);
    for (int b2 = 0; b2 < 2; b2++) {
        const SsBank *s2 = &g_ss[b2];
        int j2 = b2 == bk ? j : -1;
        if (b2 != bk) for (uint32_t k = 0; k < s2->n; k++) if (s2->el[k] == el) j2 = (int)k;
        if (j2 < 0 || s2->base + (uint32_t)j2 >= g_sc_n[b2]) continue;
        SlotCurve *c = &g_sc[b2][s2->base + j2];
        float v[7] = { 1, 0, 0, 1, s2->bx[j2] - x, s2->by[j2] - y, 1 };
        memcpy(c->s[0], v, sizeof(v));
        memcpy(c->s[1], v, sizeof(v));
        c->ns = 2;
        c->loop = false;
        c->valid = false;
        c->q0 = now;
        c->span = 300.0;   /* (written on for a while: the GPU process looks at the table while it is) */
        slots_write(b2, now);
    }
    LeaveCriticalSection(&g_sc_cs);
    SetEvent(g_sc_wake);
    /* (the GPU process stopped looking at the table, the slots still: told to again) */
    if (now - g_ss_upd > 200.0) {
        TgSlotsOn so = { g_sc_frame[bk], g_sc_n[bk] };
        gpu_client_send_slots(&so);
    }
    g_ss_upd = now;
    g_ss_took = true;
    if (g_ss_log > 1) fprintf(stderr, "[sslot] %u moved %.0f, %.0f\n", (unsigned)el, tx, ty);
    return true;
}

static void slots_prepare(const DisplayList *dl, unsigned char layers, uint32_t frame) {
    /* (scrollers kept out while some of their content was in an animation's layer: a frame with no such
     * layers lets them in again, the next list theirs) */
    if (!(layers & ~3u) && display_list_sslot_blocked() && qpc_ms() - g_ss_blk_at > 300.0 && qpc_ms() - g_ss_blk_at > g_ss_blk_wait - 1200.0) {
        display_list_sslot_unblock_all();
        g_ss_unblk_at = qpc_ms();
        g_dom_scrolls.paint = true;
        if (g_ss_log > 0) fprintf(stderr, "[sslot] scrollers let in again: no animation layers\n");
    }
    {
        static bool hooked;
        if (!hooked) {
            hooked = true;
            const char *e_ = getenv("CYBER_GPU_SLOTS");
            g_slots_env = !(e_ && e_[0] == '0');
            extern bool (*g_inline_slot_hook)(NodeId el, const char *old, const char *now);
            if (g_slots_env && !getenv("CYBER_INLINE_SLOTS_OFF")) g_inline_slot_hook = inline_slot_hook;
            extern bool (*g_scroll_slot_hook)(NodeId id, float x, float y);
            if (g_slots_env) g_scroll_slot_hook = scroll_slot_hook;
            const char *l_ = getenv("CYBER_SSLOT_LOG");
            g_ss_log = l_ ? atoi(l_) : 0;
        }
    }
    inline_slots_expire();
    LayoutContext *lc = page_comp_layout();
    const LayoutSlot *sl;
    int n = lc ? css_layout_slots(lc, &sl) : 0;
    if (n > TG_SLOT_MAX) n = TG_SLOT_MAX;
    int nss = 0;
    if (lc && g_slots_env && g_dl_sslots.ctx == (const void *)lc && g_dl_sslots.n_anim == n && n + g_dl_sslots.n <= TG_SLOT_MAX) nss = g_dl_sslots.n;
    if (nss > TG_SSLOT_MAX) nss = TG_SSLOT_MAX;
    /* (a list whose scrollers this frame can't have: made again without them) */
    if (lc && !nss && g_dl_sslots.ctx == (const void *)lc && g_dl_sslots.n) {
        for (int j = 0; j < g_dl_sslots.n; j++) ss_block(g_dl_sslots.el[j]);
        g_dom_scrolls.paint = true;
    }
    bool anims_ = false;
    for (int k = 0; k < TG_ANIM_MAX; k++) anims_ = anims_ || (g_ac_next[k].on && g_ac_next[k].pad != 1);
    if (!g_sc_on) {
        if (!n && !nss && !anims_) return;
        InitializeCriticalSection(&g_sc_cs);
        g_sc_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
        HANDLE th = g_sc_wake ? CreateThread(NULL, 0, slot_thread, NULL, 0, NULL) : NULL;
        if (!th) return;
        SetThreadPriority(th, THREAD_PRIORITY_ABOVE_NORMAL);
        CloseHandle(th);
        g_sc_on = true;
    }
    bool bad[TG_SLOT_MAX + 1];
    memset(bad, 0, sizeof(bad));
    if (layers && g_route)
        for (int i = 0; i < dl->count; i++) {
            int k = dl->cmds[i].slot;
            if (k && k <= n + nss && g_route[i] != 1) bad[k] = true;
        }
    static int dbg = -1;
    if (dbg < 0) dbg = getenv("CYBER_SLOT_LOG") ? 1 : 0;
    double tw = qpc_ms();
    EnterCriticalSection(&g_sc_cs);
    double t0 = anim_now(), q0 = qpc_ms();
    int nsamp = 0, nkept = 0, nscript = 0, bk = (int)(frame & 1);
    for (int k = 0; k < n; k++) {
        SlotCurve *c = &g_sc[bk][k];
        const LayoutSlot *a = &sl[k];
        c->loop = a->loop;
        c->span = a->span - (t0 - a->t0);   /* (to its end from now; a cycle stays one) */
        if (c->loop) c->span = a->span;
        c->q0 = q0;
        /* (one svg_render.c couldn't mark, in a group's layer or not a solid color's: as one in a layer) */
        if (css_layout_slot_refused(k + 1)) bad[k + 1] = true;
        bool ok = !bad[k + 1] && c->span >= 1.0;
        c->valid = false;
        /* (the same animation as the last frame's curve: kept, when two of its samples still say the same;
         * each sample a layout's worth of matching, or a call into the page's script, sixty-four a frame) */
        if (ok && !a->inl && slot_curve_keep(lc, k, a, &g_sc[1 - bk][k], k < (int)g_sc_n[1 - bk], t0)) {
            *c = g_sc[1 - bk][k];
            nsamp += 2;
            nkept++;
            continue;
        }
        if (a->script) nscript++;
        if (dbg && getenv("CYBER_SLOT_LOG")[0] == '2' && ok && !a->inl) fprintf(stderr, "[slots]   resampled %d%s: why %d\n", k + 1, a->script ? " (script)" : "", g_keep_why);
        /* (a script's sampled through the script, each a call into it: fewer, the curve between them straight) */
        uint32_t ns = ok ? (a->inl ? 2u : (uint32_t)(c->span / (a->script ? 50.0 : 16.0))) : 2;
        if (!a->inl) ns = ns < 8 ? 8 : ns > (a->script ? 48u : TG_ANIM_SAMPLES) ? (a->script ? 48u : TG_ANIM_SAMPLES) : ns;
        c->ns = ns;
        int first = -1;
        /* (a script's samples asked for together: its animations found once) */
        enum { SM_N = 64, SM_CAP = 512 };
        static char sm_txt[SM_N * SM_CAP];
        bool sm_ok[SM_N];
        bool sm_have = false;
        if (ok && a->script && !a->inl && ns <= SM_N) {
            extern bool page_web_anim_sample_many(uint32_t el, const double *at, int n, char *buf, size_t cap, bool *ok);
            double ats[SM_N];
            for (uint32_t j = 0; j < ns; j++) ats[j] = t0 + (c->loop ? c->span * j / ns : c->span * j / (ns - 1));
            sm_have = page_web_anim_sample_many(a->el, ats, (int)ns, sm_txt, SM_CAP, sm_ok);
        }
        for (uint32_t j = 0; ok && j < ns; j++) {
            double dt = c->loop ? c->span * j / ns : c->span * j / (ns - 1), t = t0 + dt;
            nsamp++;
            bool got;
            if (a->inl) {
                /* (an inline slot's: where its style has it now, held) */
                const char *st_ = dom_get_attr_str(a->el, "style");
                got = css_layout_slot_sample_text(lc, k, st_ ? st_ : "", c->s[j]);
            } else if (a->script) {
                /* (a script's: its values then, from the script) */
                extern bool page_web_anim_sample(uint32_t el, double t, char *buf, size_t cap);
                char tx[512];
                if (sm_have) got = sm_ok[j] && css_layout_slot_sample_text(lc, k, sm_txt + (size_t)j * SM_CAP, c->s[j]);
                else got = page_web_anim_sample(a->el, t, tx, sizeof tx) && css_layout_slot_sample_text(lc, k, tx, c->s[j]);
            } else {
                got = css_layout_slot_sample(lc, k, t, c->s[j]);
            }
            if (got) { if (first < 0) first = (int)j; }
            else if (first >= 0) memcpy(c->s[j], c->s[j - 1], sizeof(c->s[j]));
        }
        if (ok && first > 0) for (int j = 0; j < first; j++) memcpy(c->s[j], c->s[first], sizeof(c->s[j]));
        if (ok && first == 0 && !a->inl) {
            c->valid = true;
            c->script = a->script;
            c->el = a->el;
            c->ps = a->ps;
            c->a_span = a->span;
            c->a_end = a->t0 + a->span;
            c->t_first = t0;
        }
        if (!ok || first < 0) {
            /* (not the table's: at rest, and laid out again without it) */
            for (uint32_t j = 0; j < ns; j++) { float id[7] = { 1, 0, 0, 1, 0, 0, 1 }; memcpy(c->s[j], id, sizeof(id)); }
            c->loop = false;
            css_layout_comp_block(a->el);
            page_request_layout();
            if (dbg) { const char *rc_ = dom_get_attr_str(a->el, "class"); fprintf(stderr, "[slots] slot %d refused (%s) <%.60s> ps %d script %d inl %d\n", k + 1, bad[k + 1] ? "in a layer" : "no values", rc_ ? rc_ : "", a->ps, (int)a->script, (int)a->inl); }
        }
    }
    /* (the scrollers': each moved by its offset's change since its content was painted) */
    g_ss[bk].n = (uint32_t)nss;
    g_ss[bk].base = (uint32_t)n;
    for (int j = 0; j < nss; j++) {
        uint32_t el = g_dl_sslots.el[j];
        float cx = 0.0f, cy = 0.0f;
        dom_scroll_get(el, &cx, &cy);
        g_ss[bk].el[j] = el;
        g_ss[bk].bx[j] = g_dl_sslots.bx[j];
        g_ss[bk].by[j] = g_dl_sslots.by[j];
        memcpy(g_ss[bk].clip[j], g_dl_sslots.clip[j], sizeof(g_ss[bk].clip[j]));
        g_ss[bk].margin[j] = g_dl_sslots.margin[j];
        g_ss[bk].maxy[j] = g_dl_sslots.maxy[j];
        SlotCurve *c = &g_sc[bk][n + j];
        float v[7] = { 1, 0, 0, 1, g_dl_sslots.bx[j] - cx, g_dl_sslots.by[j] - cy, 1 };
        memcpy(c->s[0], v, sizeof(v));
        memcpy(c->s[1], v, sizeof(v));
        c->ns = 2;
        c->loop = false;
        c->valid = false;
        c->q0 = q0;
        c->span = 1.0;
        /* (some of it in another layer: not one again, the list made again without it) */
        if (bad[n + j + 1]) {
            ss_block(el);
            g_dom_scrolls.paint = true;
            if (g_ss_log > 0) fprintf(stderr, "[sslot] %u refused: in another layer\n", (unsigned)el);
        }
    }
    if (dbg && nss) fprintf(stderr, "[slots] frame %u: %d scrollers\n", frame, nss);
    if (g_ss_log > 0 && nss) {
        static uint32_t said_gen;
        if (said_gen != g_dl_sslots.gen) {
            said_gen = g_dl_sslots.gen;
            for (int j = 0; j < nss; j++)
                fprintf(stderr, "[sslot] frame %u slot %d: el %u at %.0f,%.0f clip %.0f,%.0f-%.0f,%.0f margin %.0f\n", frame, n + j + 1, (unsigned)g_ss[bk].el[j],
                        g_ss[bk].bx[j], g_ss[bk].by[j], g_ss[bk].clip[j][0], g_ss[bk].clip[j][1], g_ss[bk].clip[j][2], g_ss[bk].clip[j][3], g_ss[bk].margin[j]);
        }
    }
    g_sc_n[bk] = (uint32_t)(n + nss);
    g_sc_frame[bk] = frame;
    g_sc_hash[bk] = css_layout_slots_hash();
    memcpy(g_ac[bk], g_ac_next, sizeof(g_ac_next));
    if (n || nss || anims_) slots_write(bk, q0);
    LeaveCriticalSection(&g_sc_cs);
    if (dbg && n) fprintf(stderr, "[slots] frame %u: %d slots, %d samples in %.1f ms (kept %d, script %d)\n", frame, n, nsamp, qpc_ms() - tw, nkept, nscript);
    if (dbg > 0 && n)
        for (int k = 0; k < n; k++) {
            const char *cls = dom_get_attr_str(sl[k].el, "class");
            fprintf(stderr, "[slots]   %d <%s.%.40s> %s span %.0f\n", k + 1, dom_tag_name(sl[k].el), cls ? cls : "", sl[k].loop ? "loop" : "ends", sl[k].span);
        }
    if (!n && !nss && !anims_) return;
    SetEvent(g_sc_wake);
    if (!n && !nss) return;
    TgSlotsOn so = { frame, (uint32_t)(n + nss) };
    gpu_client_send_slots(&so);
}

/* (bounds d of rectangle x y w h under affine f) */
static void box_under(float *d, const float *f, float x, float y, float w, float h) {
    float xs[2] = { x, x + w }, ys[2] = { y, y + h };
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 2; j++) {
            float X = f[0] * xs[i] + f[2] * ys[j] + f[4], Y = f[1] * xs[i] + f[3] * ys[j] + f[5];
            if (X < d[0]) d[0] = X;
            if (Y < d[1]) d[1] = Y;
            if (X > d[2]) d[2] = X;
            if (Y > d[3]) d[3] = Y;
        }
}

/* Each animation the compositor runs (layers 1 .. TG_ANIM_MAX - 1, past the
 * fixed one): where its layer lies in the page, the animation sampled over
 * a cycle; what the page paints after it where it goes (and what that in
 * turn has over it) moved to a layer of its own over them (TG_ANIM_MAX, at
 * rest), as Chrome gives content over an animated layer one of its own.  One
 * that can't be (sampled, or what is over it in a mask) not by the
 * compositor from the next frame on.  Prepared before the page's layer is
 * cut from the list (what goes over is not in it), sent before the frame. */
#define ABOVE_LAYER TG_ANIM_MAX
static Shifted g_anim_layer;
static struct {
    bool ok;
    TgAnim ta;
    float s[TG_ANIM_SAMPLES][7];
    float draw_x, draw_y;       /* (where its list is cut from the page's: a sticky group's where it is now, not ta's place) */
} g_al[TG_ANIM_MAX + 1];

/* A sticky group's layer that can't be (bounds, what's over it): its
 * commands back where they went before, the fixed layer's while it is stuck
 * there, else the page's. */
static void sticky_back(const DisplayList *dl, int k, unsigned char *layers) {
    const DisplayListSticky *g = &dl->stk[k - g_nca_now - 1];
    bool stuck = display_list_sticky_at(g, dl->stk_s0 + 1.0f) - display_list_sticky_at(g, dl->stk_s0) > 0.5f && g_fixed_layers;
    unsigned char bit = (unsigned char)(4u << (k - 1)), to = stuck ? 2 : 1;
    for (int i = 0; i < dl->count; i++)
        if (g_route[i] != 0xFF && (g_route[i] & bit)) g_route[i] = (unsigned char)((g_route[i] & ~bit) | to);
    if (stuck) *layers |= 2;
    g_al[k].ok = false;
}

static bool rect_meets(const float *a, const float *b) {
    return a[0] < b[2] && a[2] > b[0] && a[1] < b[3] && a[3] > b[1];
}

/* (each animation layer's last samples: its animation, place and the times sampled (page clock t0a, performance
 * counter q0); kept the next frame when two samples now, one cycle on where they fall, are what it has: the
 * same curve, its first sample where it was.  CYBER_ANIM_LAYER_KEEP=0: sampled every frame) */
static struct { uint32_t el; int ps; double cycle, t0a, q0; uint32_t n; int32_t x0, y0; uint32_t w, h; float reach[4]; bool valid; } g_alk[TG_ANIM_MAX + 1];
static bool anim_layer_keep(LayoutContext *lc, int k, const LayoutCompAnim *a, uint32_t n, int32_t x0, int32_t y0, uint32_t w, uint32_t h, double t0) {
    static int on = -1;
    if (on < 0) { const char *e_ = getenv("CYBER_ANIM_LAYER_KEEP"); on = !(e_ && e_[0] == '0'); }
    const typeof(g_alk[0]) *m = &g_alk[k];
    if (!on || !m->valid || m->el != a->el || m->ps != a->ps || m->cycle != a->cycle || m->n != n || m->x0 != x0 || m->y0 != y0 ||
        m->w != w || m->h != h || !(a->cycle > 0.0) || n < 8)
        return false;
    double el = t0 - m->t0a;
    if (!(el >= 0.0)) return false;
    double step = a->cycle / n, ph = fmod(el, a->cycle);
    uint32_t js[2];
    js[0] = ((uint32_t)floor(ph / step) + 1) % n;
    js[1] = (js[0] + n / 2) % n;
    for (int i = 0; i < 2; i++) {
        double dt = js[i] * step - ph;
        if (dt < 0.0) dt += a->cycle;
        float v[7];
        if (!css_layout_comp_sample(lc, k - 1, t0 + dt, v)) return false;
        const float *w_ = g_al[k].s[js[i]];
        for (int q = 0; q < 7; q++)
            if (fabsf(v[q] - w_[q]) > (q < 4 ? 1e-4f : q < 6 ? 0.02f : 1e-3f)) return false;
    }
    return true;
}

static void prepare_anim_layers(const DisplayList *dl, unsigned char *layers) {
    for (int k = 0; k <= TG_ANIM_MAX; k++) g_al[k].ok = false;
    LayoutContext *lc = page_comp_layout();
    const LayoutCompAnim *ca;
    int nca = lc ? css_layout_comp_anims(lc, &ca) : 0;
    float above[4] = { 1e30f, 1e30f, -1e30f, -1e30f };
    bool any_above = false;
    /* (and the sticky groups, numbered on from the animations: display_list.h) */
    if (nca < 0) nca = 0;
    int nstk = dl->stk_n > 0 && nca == g_nca_now ? dl->stk_n : 0;
    if (nca + nstk >= ABOVE_LAYER) nstk = ABOVE_LAYER - 1 - nca;
    if (nstk < 0) nstk = 0;
    /* (layers past those: none to send, their commands the page's) */
    for (int k = (nca > 0 ? nca : 0) + nstk + 1; k < ABOVE_LAYER; k++) {
        unsigned char bit = (unsigned char)(4u << (k - 1));
        if (!(*layers & bit)) continue;
        for (int i = 0; i < dl->count; i++)
            if (g_route[i] != 0xFF && (g_route[i] & bit)) g_route[i] = (unsigned char)((g_route[i] & ~bit) | 1);
        *layers &= (unsigned char)~bit;
    }
    for (int k = 1; k < ABOVE_LAYER && k <= nca + nstk; k++) {
        unsigned char bit = (unsigned char)(4u << (k - 1));
        if (!(*layers & bit)) continue;
        bool sticky = k > nca;
        /* (where it paints, and the first of it in paint order) */
        float d[4] = { 1e30f, 1e30f, -1e30f, -1e30f }, xf[6] = { 1, 0, 0, 1, 0, 0 };
        int first = -1;
        for (int i = 0; i < dl->count; i++) {
            const DisplayListCmd *c = &dl->cmds[i];
            if (c->type == DL_XFORM) { memcpy(xf, c->u.xf, sizeof(xf)); continue; }
            if (!(g_route[i] & bit) || g_route[i] == 0xFF || c->type == DL_MASK_BEGIN || c->type == DL_MASK_END) continue;
            if (first < 0) first = i;
            float g = c->type == DL_SHADOW ? 24.0f : 1.0f;
            box_under(d, xf, c->x - g, c->y - g, c->w + 2 * g, c->h + 2 * g);
        }
        const LayoutCompAnim *a = sticky ? NULL : &ca[k - 1];
        bool ok = first >= 0 && d[2] > d[0] && d[3] > d[1] && d[2] - d[0] <= 4096.0f && d[3] - d[1] <= 4096.0f;
        if (!ok) trace("anim layer bounds bad", (unsigned)first);
        int32_t x0 = (int32_t)floorf(d[0]) - 2, y0 = (int32_t)floorf(d[1]) - 2;
        uint32_t w = ok ? (uint32_t)(ceilf(d[2]) + 2 - x0) : 0, h = ok ? (uint32_t)(ceilf(d[3]) + 2 - y0) : 0;
        if (sticky) {
            /* (a sticky group: placed where it is unpushed, with its shift by
             * the viewport's scroll as its samples, the GPU process moving it
             * as far as the scroll it shows pushes it: so its place and list
             * stay the same as the page scrolls, and are kept) */
            if (!ok) { sticky_back(dl, k, layers); continue; }
            const DisplayListSticky *g = &dl->stk[k - nca - 1];
            float d0 = display_list_sticky_at(g, dl->stk_s0), ds = g->d[0];
            if (layer_debug()) {
                fprintf(stderr, "[sticky] k %d s0 %.0f box %.0f,%.0f-%.0f,%.0f y0 %d d0 %.1f pts", k, dl->stk_s0, g->box[0], g->box[1],
                        g->box[2], g->box[3], y0, d0);
                for (int j = 0; j < g->n; j++) fprintf(stderr, " (%.0f,%.1f)", g->s[j], g->d[j]);
                fputc('\n', stderr);
                float tx[6] = { 1, 0, 0, 1, 0, 0 };
                int shown = 0;
                for (int i = 0; i < dl->count && shown < 6; i++) {
                    const DisplayListCmd *c = &dl->cmds[i];
                    if (c->type == DL_XFORM) { memcpy(tx, c->u.xf, sizeof(tx)); continue; }
                    if (!(g_route[i] & bit) || g_route[i] == 0xFF) continue;
                    float yy = tx[1] * c->x + tx[3] * c->y + tx[5];
                    if (yy < g->box[1] - 30.0f) {
                        fprintf(stderr, "[sticky]   cmd %d type %d x %.0f y %.0f w %.0f h %.0f xf (%.2f %.2f %.2f %.2f %.0f %.0f)\n", i, c->type,
                                c->x, c->y, c->w, c->h, tx[0], tx[1], tx[2], tx[3], tx[4], tx[5]);
                        shown++;
                    }
                }
            }
            double at = (double)y0 - d0 + ds;
            int32_t ty = (int32_t)floor(at);
            float frac = (float)(at - ty);
            g_alk[k].valid = false;   /* (its samples a sticky group's now) */
            for (int j = 0; j < g->n; j++) {
                float row[7] = { g->s[j], g->d[j] - ds + frac, 0, 0, 0, 0, 1 };
                memcpy(g_al[k].s[j], row, sizeof(row));
            }
            /* (how far it can move before the tab's next frame: within the
             * page's layer the GPU process has, four viewports back, ten on) */
            float s_lo = dl->stk_s0 - 4.0f * (float)g_height, s_hi = dl->stk_s0 + 10.0f * (float)g_height;
            if (s_lo < 0.0f) s_lo = 0.0f;
            float lo = 0.0f, hi = 0.0f;
            {
                float e[2 + DL_STK_PTS];
                int ne = 0;
                e[ne++] = s_lo;
                e[ne++] = s_hi;
                for (int j = 0; j < g->n; j++) if (g->s[j] > s_lo && g->s[j] < s_hi) e[ne++] = g->s[j];
                for (int j = 0; j < ne; j++) {
                    float v = display_list_sticky_at(g, e[j]) - d0;
                    if (v < lo) lo = v;
                    if (v > hi) hi = v;
                }
            }
            /* (what the page paints after it where its box can go: over it, in
             * the layer above; undone, and it back, if that can't be; its box,
             * not all it paints, which can reach far: a part of it placed in
             * the title bar spread over the article) */
            float r[4] = { g->box[0] - 2.0f, g->box[1] - 2.0f + lo, g->box[2] + 2.0f, g->box[3] + 2.0f + hi };
            const unsigned char ab = (unsigned char)(4u << (ABOVE_LAYER - 1));
            float mine[4] = { above[0], above[1], above[2], above[3] };
            int moved_n = 0;
            static int *moved;
            static int moved_cap;
            if (moved_cap < dl->count) {
                int *nm = (int *)realloc(moved, (size_t)dl->count * sizeof(int));
                if (nm) { moved = nm; moved_cap = dl->count; }
            }
            bool any_mine = false;
            for (int pass = 0; ok && pass < 8; pass++) {
                bool grew = false;
                int open[64], depth = 0, lost = 0;
                memcpy(xf, (float[6]){ 1, 0, 0, 1, 0, 0 }, sizeof(xf));
                for (int i = 0; ok && i < dl->count; i++) {
                    const DisplayListCmd *c = &dl->cmds[i];
                    if (c->type == DL_XFORM) { memcpy(xf, c->u.xf, sizeof(xf)); continue; }
                    if (c->type == DL_MASK_BEGIN && (g_route[i] & 1)) { if (depth < 64) open[depth++] = i; else lost++; continue; }
                    if (c->type == DL_MASK_END && (g_route[i] & 1)) {
                        if (lost) lost--;
                        else if (depth) { int b_ = open[--depth]; if ((g_route[b_] & ab) && !(g_route[i] & ab)) { g_route[i] |= ab; if (moved_n < moved_cap) moved[moved_n++] = -1 - i; } }
                        continue;
                    }
                    if (i <= first || g_route[i] != 1 || c->w <= 0.0f || c->h <= 0.0f || (c->a <= 0.0f && c->type != DL_IMAGE)) continue;   /* (an image's a unused, 0: it goes over too, or its box's background in the layer covers it) */
                    float b[4] = { 1e30f, 1e30f, -1e30f, -1e30f };
                    box_under(b, xf, c->x, c->y, c->w, c->h);
                    if (!rect_meets(b, r)) continue;
                    if (lost || xf[0] != 1.0f || xf[1] != 0.0f || xf[2] != 0.0f || xf[3] != 1.0f || moved_n >= moved_cap) { ok = false; break; }
                    g_route[i] = ab;
                    moved[moved_n++] = i;
                    for (int q = 0; q < depth; q++)
                        if (!(g_route[open[q]] & ab)) { g_route[open[q]] |= ab; if (moved_n < moved_cap) moved[moved_n++] = -1 - open[q]; }
                    any_mine = true;
                    for (int q = 0; q < 4; q++)
                        if (q < 2 ? b[q] < mine[q] : b[q] > mine[q]) { mine[q] = b[q]; grew = true; }
                }
                if (!grew) break;
            }
            if (ok && any_mine && (mine[2] - mine[0] > 4096.0f || mine[3] - mine[1] > 4096.0f)) ok = false;
            if (!ok) {
                /* (what it moved over it: back in the page's) */
                for (int q = 0; q < moved_n; q++) {
                    int i = moved[q];
                    if (i >= 0) g_route[i] = 1;
                    else g_route[-1 - i] &= (unsigned char)~ab;
                }
                trace("sticky layer refused", (unsigned)k);
                sticky_back(dl, k, layers);
                continue;
            }
            if (any_mine) {
                any_above = true;
                memcpy(above, mine, sizeof(above));
            }
            TgAnim *ta = &g_al[k].ta;
            memset(ta, 0, sizeof(*ta));
            ta->id = (uint32_t)k;
            ta->n = (uint32_t)g->n;
            ta->x = x0;
            ta->y = ty;
            ta->w = w;
            ta->h = h;
            ta->pad = 1;   /* (moved by the scroll, not the clock: proto.h) */
            ta->cycle_ms = 1000.0;
            ta->t0 = qpc_ms();
            g_al[k].draw_x = (float)x0;
            g_al[k].draw_y = (float)y0;
            g_al[k].ok = true;
            continue;
        }
        /* (sampled over one cycle from now, on the page's clock; sample 0 now on the performance counter) */
        uint32_t n = (uint32_t)(a->cycle / 16.0);
        n = n < 16 ? 16 : n > TG_ANIM_SAMPLES ? TG_ANIM_SAMPLES : n;
        double t0 = anim_now(), q0 = qpc_ms();
        float reach[4] = { 1e30f, 1e30f, -1e30f, -1e30f };
        if (ok && anim_layer_keep(lc, k, a, n, x0, y0, w, h, t0)) {
            memcpy(reach, g_alk[k].reach, sizeof(reach));
            q0 = g_alk[k].q0;
        } else {
            g_alk[k].valid = false;
            for (uint32_t j = 0; ok && j < n; j++) {
                ok = css_layout_comp_sample(lc, k - 1, t0 + a->cycle * j / n, g_al[k].s[j]);
                if (!ok) trace("anim sample failed", j);
                if (ok) box_under(reach, g_al[k].s[j], (float)x0, (float)y0, (float)w, (float)h);
            }
            if (ok) {
                g_alk[k].el = a->el; g_alk[k].ps = a->ps; g_alk[k].cycle = a->cycle; g_alk[k].n = n;
                g_alk[k].x0 = x0; g_alk[k].y0 = y0; g_alk[k].w = w; g_alk[k].h = h;
                g_alk[k].t0a = t0; g_alk[k].q0 = q0;
                memcpy(g_alk[k].reach, reach, sizeof(reach));
                g_alk[k].valid = true;
            }
        }
        /* (what the page paints after it where it goes, and what is over
         * that in turn: over it, in the layer above; none of it in a mask of
         * the page's, which that layer could not carry) */
        float r[4] = { reach[0], reach[1], reach[2], reach[3] };
        for (int pass = 0; ok && pass < 8; pass++) {
            bool grew = false;
            /* (the page's masks open there: the layer over takes their brackets too) */
            const unsigned char ab = (unsigned char)(4u << (ABOVE_LAYER - 1));
            int open[64], depth = 0, lost = 0;
            memcpy(xf, (float[6]){ 1, 0, 0, 1, 0, 0 }, sizeof(xf));
            for (int i = 0; ok && i < dl->count; i++) {
                const DisplayListCmd *c = &dl->cmds[i];
                if (c->type == DL_XFORM) { memcpy(xf, c->u.xf, sizeof(xf)); continue; }
                if (c->type == DL_MASK_BEGIN && (g_route[i] & 1)) { if (depth < 64) open[depth++] = i; else lost++; continue; }
                if (c->type == DL_MASK_END && (g_route[i] & 1)) {
                    if (lost) lost--;
                    else if (depth) { int b_ = open[--depth]; if (g_route[b_] & ab) g_route[i] |= ab; }
                    continue;
                }
                if (i <= first || g_route[i] != 1 || c->w <= 0.0f || c->h <= 0.0f || (c->a <= 0.0f && c->type != DL_IMAGE)) continue;   /* (an image's a unused, 0: it goes over too, or its box's background in the layer covers it) */
                float b[4] = { 1e30f, 1e30f, -1e30f, -1e30f };
                box_under(b, xf, c->x, c->y, c->w, c->h);
                if (!rect_meets(b, r)) continue;
                if (lost || xf[0] != 1.0f || xf[1] != 0.0f || xf[2] != 0.0f || xf[3] != 1.0f) { trace(lost ? "anim over: masks too deep" : "anim over: transformed", (unsigned)i); ok = false; break; }
                g_route[i] = ab;
                for (int q = 0; q < depth; q++) g_route[open[q]] |= ab;
                any_above = true;
                for (int q = 0; q < 4; q++) {
                    if (q < 2 ? b[q] < r[q] : b[q] > r[q]) { r[q] = b[q]; grew = true; }
                    if (q < 2 ? b[q] < above[q] : b[q] > above[q]) above[q] = b[q];
                }
            }
            if (!grew) break;
        }
        if (!ok) {
            css_layout_layer_block(a->el);
            page_request_layout();
            trace("anim layer refused", (unsigned)k);
            continue;
        }
        TgAnim *ta = &g_al[k].ta;
        memset(ta, 0, sizeof(*ta));
        ta->id = (uint32_t)k;
        ta->n = n;
        ta->x = x0;
        ta->y = y0;
        ta->w = w;
        ta->h = h;
        ta->cycle_ms = a->cycle;
        ta->t0 = q0;
        g_al[k].draw_x = (float)x0;
        g_al[k].draw_y = (float)y0;
        g_al[k].ok = true;
    }
    if (any_above && above[2] - above[0] <= 4096.0f && above[3] - above[1] <= 4096.0f) {
        /* (the layer over them: at rest, two samples of no change) */
        TgAnim *ta = &g_al[ABOVE_LAYER].ta;
        memset(ta, 0, sizeof(*ta));
        ta->id = ABOVE_LAYER;
        ta->n = 2;
        ta->x = (int32_t)floorf(above[0]) - 1;
        ta->y = (int32_t)floorf(above[1]) - 1;
        ta->w = (uint32_t)(ceilf(above[2]) + 1 - ta->x);
        ta->h = (uint32_t)(ceilf(above[3]) + 1 - ta->y);
        ta->cycle_ms = 1000.0;
        ta->t0 = qpc_ms();
        ta->pad = 2;   /* (at rest: proto.h) */
        for (int j = 0; j < 2; j++) {
            float id[7] = { 1, 0, 0, 1, 0, 0, 1 };
            memcpy(g_al[ABOVE_LAYER].s[j], id, sizeof(id));
        }
        g_al[ABOVE_LAYER].draw_x = (float)ta->x;
        g_al[ABOVE_LAYER].draw_y = (float)ta->y;
        g_al[ABOVE_LAYER].ok = true;
        *layers |= (unsigned char)(4u << (ABOVE_LAYER - 1));
    } else if (any_above) {
        /* (too large a layer over them: back in the page's, and the animations with it) */
        for (int i = 0; i < dl->count; i++)
            if (g_route[i] == (unsigned char)(4u << (ABOVE_LAYER - 1))) g_route[i] = 1;
        for (int k = 1; k < ABOVE_LAYER && k <= nca + nstk; k++)
            if (g_al[k].ok) {
                if (k > nca) { sticky_back(dl, k, layers); continue; }
                css_layout_layer_block(ca[k - 1].el); g_al[k].ok = false; page_request_layout();
            }
    }
}

/* (what was last sent of each: its place and cycle, and its list) */
static ListCopy g_anim_sent[TG_ANIM_MAX + 1];
static TgAnim g_anim_sent_ta[TG_ANIM_MAX + 1];
static float g_anim_sent_s[TG_ANIM_MAX + 1][TG_ANIM_SAMPLES][7];
static bool g_anim_sent_on[TG_ANIM_MAX + 1];
static Shifted g_anim_lists[TG_ANIM_MAX + 1];

/* TG_KEEP_ANIMS when they are all as last sent (the GPU process keeps them,
 * each still where its cycle has it), else 0, all sent. */
static uint32_t send_anim_layers(const DisplayList *dl, unsigned char layers, const GpuFrame *hdr) {
    bool same = !g_resend_layers;
    for (int k = 1; k <= TG_ANIM_MAX; k++) {
        unsigned char bit = (unsigned char)(4u << (k - 1));
        bool on = (layers & bit) && g_al[k].ok;
        g_al[k].ta.fixed = on && g_anim_fix[k];
        g_al[k].ta.fix_scroll = g_al[k].ta.fixed ? g_scroll : 0;
        if (on) shift_frame(&g_anim_lists[k], dl, g_al[k].draw_x, g_al[k].draw_y, g_al[k].ta.h, bit);
        bool list_same = on ? same_list(&g_anim_sent[k], &g_anim_lists[k].dl) : true;
        const TgAnim *a = &g_al[k].ta, *b = &g_anim_sent_ta[k];
        if (on != g_anim_sent_on[k] || (on && (!list_same || a->x != b->x || a->y != b->y || a->w != b->w || a->h != b->h ||
                                                a->n != b->n || a->cycle_ms != b->cycle_ms || a->pad != b->pad ||
                                                a->fixed != b->fixed || a->fix_scroll != b->fix_scroll ||
                                                (a->pad == 1 && memcmp(g_al[k].s, g_anim_sent_s[k], (size_t)a->n * sizeof(g_al[k].s[0]))))))
            same = false;
        if (!on) g_anim_sent[k].ok = false;
    }
    if (same) return TG_KEEP_ANIMS;
    for (int k = 1; k <= TG_ANIM_MAX; k++) {
        unsigned char bit = (unsigned char)(4u << (k - 1));
        g_anim_sent_on[k] = (layers & bit) && g_al[k].ok;
        if (!g_anim_sent_on[k]) continue;
        TgAnim *ta = &g_al[k].ta;
        ta->frame = hdr->frame;
        g_anim_sent_ta[k] = *ta;
        memcpy(g_anim_sent_s[k], g_al[k].s, (size_t)ta->n * sizeof(g_al[k].s[0]));
        /* (in a fixed box: its samples are about where the box is in the viewport, its layer where it is in
         * the page, fix_scroll further down: each sample taken there, T(0,s) M T(0,-s)) */
        if (ta->fixed && ta->fix_scroll && ta->pad == 0)
            for (uint32_t j = 0; j < ta->n && j < TG_ANIM_SAMPLES; j++) {
                float *m = g_anim_sent_s[k][j], s = (float)ta->fix_scroll;
                m[4] -= m[2] * s;
                m[5] += s - m[3] * s;
            }
        GpuFrame lh = { hdr->frame, ta->w, ta->h, 0, 0, (uint32_t)(ta->y < 0 ? 0 : ta->y), ta->h, 0, g_scroll_seq, g_content_height };
        gpu_client_send_anim(ta, (const float (*)[7])g_anim_sent_s[k], &g_anim_lists[k].dl, &lh);
        trace("anim layer", (unsigned)g_anim_lists[k].dl.count);
        if (layer_debug())
            for (uint32_t j = 0; j < ta->n; j += ta->n / 4 ? ta->n / 4 : 1)
                fprintf(stderr, "[anim] k %d pad %u at %d,%d %ux%u cycle %.0f s[%u] %.2f %.2f %.2f %.2f %.1f %.1f a %.2f\n", k, ta->pad, ta->x, ta->y,
                        ta->w, ta->h, ta->cycle_ms, j, g_al[k].s[j][0], g_al[k].s[j][1], g_al[k].s[j][2], g_al[k].s[j][3], g_al[k].s[j][4],
                        g_al[k].s[j][5], g_al[k].s[j][6]);
    }
    return 0;
}

/* The compositor's layers this frame has (as last sent: TG_KEEP_ANIMS keeps them), for its bank of the table. */
static void anims_table_note(void) {
    for (int k = 0; k < TG_ANIM_MAX; k++) {
        AnimCurve *a = &g_ac_next[k];
        a->on = g_comp_layers && g_anim_sent_on[k + 1];
        if (!a->on) continue;
        const TgAnim *ta = &g_anim_sent_ta[k + 1];
        a->pad = ta->pad;
        a->n = ta->n > TG_ANIM_SAMPLES ? TG_ANIM_SAMPLES : ta->n;
        a->x = ta->x;
        a->y = ta->y;
        a->cycle = ta->cycle_ms;
        a->t0 = ta->t0;
        memcpy(a->s, g_anim_sent_s[k + 1], (size_t)a->n * sizeof(a->s[0]));
    }
}

/* Where a wheel is a box's, when that's changed. */
static TuScrollBoxes g_boxes_sent;   /* (the UI's: a wheel elsewhere it moves the page by in the GPU process too) */
static void send_scroll_boxes(void) {
    static TuScrollBoxes now;
    memset(&now, 0, sizeof(now));
    now.n = page_wheel_boxes(now.box, PROTO_SCROLL_BOXES);
    if (memcmp(&now, &g_boxes_sent, sizeof(now)) == 0) return;
    if (chan_send(&g_chan, TU_SCROLL_BOXES, &now, sizeof(now), 1000)) g_boxes_sent = now;
}

/* Whether the UI took a wheel at (x, y) of the content as a box's (ui_main.c scroll_at): else the GPU
 * process moved the page for it, and only a frame says the page didn't move. */
static bool wheel_over_box(int32_t x, int32_t y) {
    int64_t py = (int64_t)y + g_scroll;
    for (uint32_t i = 0; i < g_boxes_sent.n && i < PROTO_SCROLL_BOXES; i++) {
        const int32_t *b = g_boxes_sent.box[i];
        if (x >= b[0] && x < b[2] && py >= b[1] && py < b[3]) return true;
    }
    return false;
}

static void send_title(void) {
    /* (the address too: a page that changed it in place, history.pushState, tells the URL bar) */
    const char *u = page_url();
    size_t ul = u ? strlen(u) : 0;
    if (ul && ul <= PROTO_URL_MAX && strcmp(u, g_url_sent) && (!strncmp(u, "https://", 8) || !strncmp(u, "http://", 7))) {
        memcpy(g_url_sent, u, ul + 1);
        chan_send(&g_chan, TU_URL, g_url_sent, (uint32_t)ul, 1000);
    }
    const char *s = page_title();
    if (!s || strncmp(s, g_title, sizeof(g_title) - 1) == 0) return;
    snprintf(g_title, sizeof(g_title), "%s", s);
    chan_send(&g_chan, TU_TITLE, g_title, (uint32_t)strlen(g_title), 1000);
}

/* While the page loads (page_set_load_progress): every 100 ms, what is
 * parsed so far goes to the screen, as browsers paint a page before it has
 * all arrived.  The UI's input is taken too, between the page's tasks
 * (page_load_input_ok), once something is on the screen: as browsers do, not
 * held for the load event (a page whose images never came never took a
 * click; Wikipedia's took 3 s). */
static bool g_loading;
static bool drain(void);
/* (main thread: the document is still streaming in.  No frame then: one
 * comes when its parts stop coming a while (load_stall_ms), or between its
 * scripts; on github.com a frame of the first 170 KB took 180 ms while the
 * rest of the page, 30 ms behind, sat waiting, and the hero's reveal waited
 * behind it) */
static bool g_doc_more;
/* (a frame held back so: given once the response stops coming, before the
 *  parser goes on to the load event - a small page's only chance of a frame
 *  before it, which its transitions and the rest start from) */
static bool g_load_held;
/* (how long the document's parts must stop coming before a frame: 50 ms,
 *  CYBER_LOAD_STALL_MS for others) */
static ULONGLONG load_stall_ms(void) {
    static long v = -1;
    if (v < 0) { const char *e = getenv("CYBER_LOAD_STALL_MS"); v = e ? atol(e) : 50; if (v < 0) v = 0; }
    return (ULONGLONG)v;
}

/* While the page loads (waiting on the network, never in a script), a frame
 * of what is there so far, as a browser's rendering opportunities give one:
 * not before the <body> has something to show (browsers hold the first
 * paint), only when the DOM changed since the last one, and spaced so that
 * these frames take at most about two fifths of the load (the next waits
 * one and a half times as long as the last took, 33 ms at least: a frame
 * of what streams in every few tens of milliseconds, as Chrome paints at
 * its rendering opportunities, now that one costs tens of milliseconds, not
 * hundreds).  CYBER_LOAD_PAINT_GAP=min,factor for others (100,3 the old). */
static unsigned long long load_start_tick(void);
/* (milliseconds, finely: GetTickCount64 moves in 16 ms steps, as coarse as the gap) */
static ULONGLONG load_ms(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (ULONGLONG)(c.QuadPart * 1000 / f.QuadPart);
}
static void load_progress(void) {
    static ULONGLONG last, gap = 100;
    static uint64_t painted;            /* the DOM version of the last frame */
    static bool busy, any;              /* (its layout may itself wait on the network) */
    static int why_log = -1;
    if (why_log < 0) why_log = getenv("CYBER_LOAD_PAINT_LOG") != NULL;
    if (why_log) {
        static ULONGLONG wl;
        ULONGLONG t = load_ms();
        if (t - wl >= 100) {
            wl = t;
            fprintf(stderr, "[load-paint] %llu: loading %d busy %d ready %d in_flight %d hidden %d version %llu\n",
                    t - load_start_tick(), g_loading, busy, page_first_paint_ready(), g_in_flight, g_hidden,
                    (unsigned long long)page_dom_version());
        }
    }
    if (!g_loading || busy || !page_first_paint_ready()) return;
    { extern bool layout_api_shared_busy(void); if (layout_api_shared_busy()) return; }   /* (a forced layout of the page's layout under way) */
    static int more_wait = -1;         /* (CYBER_LOAD_PAINT_MORE=1: a frame between parts already here, as before) */
    if (more_wait < 0) more_wait = getenv("CYBER_LOAD_PAINT_MORE") == NULL;
    bool input = false;
    if (page_load_input_ok() && any) {
        busy = true;
        input = drain();
        busy = false;
        if (g_next_url[0]) return;      /* (another page asked for: the rest of this one's load is moot) */
    }
    ULONGLONG now = load_ms();
    if (g_hidden) return;
    /* (held at most CYBER_LOAD_HOLD_MAX_MS, 250: a document whose parts are all here while its scripts run for
     * seconds -- Google Docs' model chunks, drawn 0.8 s in and on the screen at 2 s -- gets frames between them) */
    static ULONGLONG held_from;
    /* (and after the first frame CYBER_LOAD_HOLD_NEXT_MS, 50: the cost the hold saves is the first frame's, whole;
     * later ones are spaced by what they cost anyway) */
    static long hold_max = -1, hold_next = -1;
    if (hold_max < 0) { const char *e = getenv("CYBER_LOAD_HOLD_MAX_MS"); hold_max = e ? atol(e) : 250; if (hold_max < 0) hold_max = 0; }
    if (hold_next < 0) { const char *e = getenv("CYBER_LOAD_HOLD_NEXT_MS"); hold_next = e ? atol(e) : 50; if (hold_next < 0) hold_next = 0; }
    if (more_wait && g_doc_more && !(input && g_need_paint)) {
        if (!held_from) held_from = now;
        if (now - held_from < (ULONGLONG)(any ? hold_next : hold_max)) { g_load_held = true; return; }
    }
    g_load_held = false;
    /* (what canvases drew counts as a change: Google Docs draws its text into canvases already laid out) */
    extern uint64_t canvas2d_changes(void);
    uint64_t version = page_dom_version() + canvas2d_changes();
    bool changed = !any || version != painted;
    /* (what the input moved, at once; what the page parsed, spaced) */
    if (!(input && g_need_paint) && !(changed && now - last >= gap)) return;
    busy = true;
    uint32_t done;
    int g;
    static uint32_t last_done;
    while ((g = gpu_client_poll(&done)) > 0) {
        if (done == g_frame_no) g_in_flight = false;
        if (done > last_done) last_done = done;
    }
    if (g < 0) g_in_flight = false;
    if (g_in_flight && why_log) fprintf(stderr, "[load-paint] frame %u in flight %llu ms\n", g_frame_no, GetTickCount64() - g_in_flight_at);
    /* While loading, a second frame may follow one the GPU process is still on (its images ahead of it in
     * the queue held Google Docs' first text ~300 ms behind a script): frames are copied messages, taken in
     * order.  Two outstanding at most.  CYBER_LOAD_PIPE=0: one. */
    static int pipe_on = -1;
    if (pipe_on < 0) { const char *e = getenv("CYBER_LOAD_PIPE"); pipe_on = !(e && e[0] == '0'); }
    bool pipe_ok = pipe_on && g_in_flight && g_frame_no == last_done + 2 - 1 && changed;
    if (!g_in_flight || pipe_ok) {
        if (changed) page_request_layout();
        PageTurn t;
        extern double page_load_trace_clock(void);
        double lf0 = page_load_trace_clock();   /* (CYBER_LOAD_TRACE: each frame while loading) */
        page_turn(false, false, (int)g_width, (int)g_height, &t);
        double lf1 = page_load_trace_clock();
        if (t.new_frame) {
            g_content_height = frame_extent(&page_frame()->dl);
            clamp_scroll();
            paint();
            send_title();
        } else if (g_need_paint) {
            paint();
        }
        held_from = now;   /* (the next hold counted from this frame: from the next check, the text Docs drew right after waited out a 190 ms script) */
        if (lf0 > 0.0) fprintf(stderr, "[load-trace] %.1f load frame: turn %.1f ms, paint %.1f ms (new %d)\n", lf0, lf1 - lf0, page_load_trace_clock() - lf1, (int)t.new_frame);
        if (changed) {
            ULONGLONG end = load_ms();
            static double gmin = -1.0, gfac = 1.5;
            if (gmin < 0.0) {
                gmin = 33.0;
                const char *e = getenv("CYBER_LOAD_PAINT_GAP");
                if (e) { double a = 0, b = 0; if (sscanf(e, "%lf,%lf", &a, &b) == 2 && a >= 0 && b > 0) { gmin = a; gfac = b; } }
            }
            double g = gfac * (double)(end - now);
            gap = (ULONGLONG)(g > gmin ? g : gmin);
            last = end;
            painted = version;
            any = true;
        }
    }
    busy = false;
}

/* ---- input ------------------------------------------------------------- */

/* The user's input, as a browser gives it to the page: through the input
 * layer (dom_events.js __cyberInput) that sends the events (pointer, mouse,
 * click, keys), moves the focus and hover, and does what they do (a link
 * followed: __cyberTabNavigate; one to a new tab: __cyberTabOpen, kept here
 * for the UI, which allows one for a click it gave).  "new:<url>" for that. */
static const char INPUT_JS[] =
    "globalThis.__cyberTabOpen = function (u) { globalThis.__cyber_tab_open_url = String(u); return true; };"
    "globalThis.__cyberTabMenu = function (u) { globalThis.__cyber_tab_menu_url = String(u); };"
    "globalThis.__cyber_tab_input = function (kind, x, y, button) {"
    "  var I = globalThis.__cyberInput;"
    "  if (!I) return '';"
    "  globalThis.__cyber_tab_open_url = '';"
    "  globalThis.__cyber_tab_menu_url = '';"
    "  if (kind === 0) I.move(x, y);"
    "  else if (kind === 1) { I.move(x, y); I.down(x, y, button); }"
    "  else if (kind === 2) { I.move(x, y); I.up(x, y, button); }"
    "  else if (kind === 3) { I.move(x, y); I.down(x, y, 0); I.up(x, y, 0); }"
    "  var u = globalThis.__cyber_tab_open_url, mu = globalThis.__cyber_tab_menu_url;"
    "  globalThis.__cyber_tab_open_url = globalThis.__cyber_tab_menu_url = '';"
    "  return u ? 'new:' + u : mu ? 'menu:' + mu : '';"
    "};"
    "globalThis.__cyber_tab_key = function (kind, k, noScroll) {"
    "  var I = globalThis.__cyberInput;"
    "  if (!I) return '';"
    "  globalThis.__cyber_tab_open_url = '';"
    "  globalThis.__cyberKeyNoScroll = !!noScroll;"
    "  try {"
    "    if (kind === 0) I.keyDown(k);"
    "    else if (kind === 1) I.keyUp(k);"
    "    else { I.keyDown(k); I.keyUp(k); }"
    "  } finally { globalThis.__cyberKeyNoScroll = false; }"
    "  var u = globalThis.__cyber_tab_open_url;"
    "  globalThis.__cyber_tab_open_url = '';"
    "  return u ? 'new:' + u : '';"
    "};";

/* A scroll from the UI, waiting for those right behind it (drain). */
static bool g_scroll_pending;
static UtScroll g_scroll_pend;
static void flush_scroll(void) {
    if (!g_scroll_pending) return;
    g_scroll_pending = false;
    UtScroll sc = g_scroll_pend;
    if (sc.dy) g_scroll_up = sc.dy < 0;
    /* (at a place: the page's to act on, scrolling itself as it goes) */
    if (sc.x >= 0) {
        g_scroll_seq = sc.seq;
        g_scroll_seq_taken = sc.seq;
        g_ss_took = false;
        bool painted_ = g_dom_scrolls.paint;
        uint32_t was_y_ = g_scroll;
        if (display_list_sslot_blocked() && qpc_ms() - g_ss_blk_at > g_ss_blk_wait) {
            display_list_sslot_unblock_all();
            g_ss_unblk_at = qpc_ms();
            g_dom_scrolls.paint = true;   /* (the next list picks them again) */
            if (g_ss_log > 0) fprintf(stderr, "[sslot] scrollers let in again (waited %.0f ms)\n", g_ss_blk_wait);
        }
        g_in_wheel = true;
        page_wheel((double)sc.x, (double)sc.y, sc.dy);
        g_in_wheel = false;
        /* (none moved a scroller, the GPU process still showing its steps for one: the table says they're taken) */
        if (!g_ss_took && g_ss_latch_el) {
            EnterCriticalSection(&g_sc_cs);
            for (int b2 = 0; b2 < 2; b2++) if (g_sc_frame[b2]) slots_write(b2, qpc_ms());
            LeaveCriticalSection(&g_sc_cs);
        }
        /* (all of it a scroller's the GPU process moves: no frame for it) */
        if (g_ss_took && !g_dom_scrolls.paint && !painted_ && page_viewport_scroll() == was_y_ && wheel_over_box(sc.x, sc.y)) return;
        /* (where the page's scroll is now, in the next frame with this seq: the
         * GPU process takes the frame as having the steps up to it) */
        uint32_t page_y = page_viewport_scroll();
        if (page_y != g_scroll) {
            g_scroll = page_y;
            clamp_scroll();
            if (g_scroll != page_y) page_viewport_scroll_to(g_scroll);
        }
        g_need_paint = true;
        return;
    }
    int64_t y = (int64_t)g_scroll + sc.dy;
    g_scroll = y < 0 ? 0 : (uint32_t)(y > 100000000 ? 100000000 : y);
    clamp_scroll();
    page_viewport_scroll_to(g_scroll);
    g_scroll_seq = sc.seq;
    g_scroll_seq_taken = sc.seq;
    g_need_paint = true;
}

/* What an input call returned: a link to open in a new tab, to the UI. */
static void input_result(JSContextHandle ctx, GCValue r) {
    if (JS_IsException(r)) {
        /* (said: an input step that threw leaves the rest of it undone, a press without its click) */
        GCValue exc = JS_GetException(ctx);
        const char *es = JS_ToCString(ctx, exc);
        GCValue st = JS_IsObject(exc) ? JS_GetPropertyStr(ctx, exc, "stack") : JS_UNDEFINED;
        const char *ss = JS_IsString(st) ? JS_ToCString(ctx, st) : NULL;
        fprintf(stderr, "[input] exception: %s\n%s\n", es ? es : "?", ss ? ss : "");
        return;
    }
    const char *s = JS_ToCString(ctx, r);
    /* ("menu:<url>": a right-click on a link the page didn't take, its menu the UI's to show) */
    int menu_ = s && strncmp(s, "menu:", 5) == 0;
    if (s && (strncmp(s, "new:", 4) == 0 || menu_) && strlen(s + 4 + menu_) >= 1 && strlen(s + 4 + menu_) <= PROTO_URL_MAX) {
        static uint8_t msg[sizeof(TuNavigate) + PROTO_URL_MAX];
        TuNavigate nav = { menu_ ? 2u : 1u };
        memcpy(msg, &nav, sizeof(nav));
        size_t n = strlen(s + 4 + menu_);
        memcpy(msg + sizeof(nav), s + 4 + menu_, n);
        chan_send(&g_chan, TU_NAVIGATE, msg, (uint32_t)(sizeof(nav) + n), 1000);
    }
    { extern void timer_microtask_checkpoint(JSContextHandle ctx); timer_microtask_checkpoint(ctx); }
}

/* kind: 0 move, 1 down, 2 up, 3 a click (a press and release there). */
static void mouse_input(int kind, int32_t x, int32_t y, uint32_t button) {
    JSContextHandle ctx = page_engine_context();
    GCValue fn = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyber_tab_input");
    if (!JS_IsFunction(ctx, fn)) return;
    GCValue args[4] = { JS_NewInt32(ctx, kind), JS_NewInt32(ctx, x), JS_NewInt32(ctx, y), JS_NewInt32(ctx, (int32_t)button) };
    input_result(ctx, JS_Call(ctx, fn, JS_UNDEFINED, 4, args));
    g_need_paint = true;
}

static void click(int32_t x, int32_t y) { mouse_input(3, x, y, 0); }

/* A move waits for what comes after it: the last of a run of them is the
 * one the page sees (the UI sends one per mouse message; a busy page would
 * get them all at once). */
/* (the last of each 60th of a second the moves came in, up to MOVE_Q of them, the page given each in turn: as
 * Chrome gives one a frame at 60 Hz, though a busy page's frames here come slower.  github.com's grid trail
 * puts a cell where each pointermove is: one a 30 ms frame left half its cells out.  CYBER_MOVE_BUCKETS=0: the
 * last alone, as before) */
enum { MOVE_Q = 8 };
static bool g_move_pending;
static int32_t g_mq_x[MOVE_Q], g_mq_y[MOVE_Q];
static double g_mq_t[MOVE_Q];
static int g_mq_n;
static void queue_move(int32_t x, int32_t y, double t) {
    static int on_ = -1;
    if (on_ < 0) { const char *e = getenv("CYBER_MOVE_BUCKETS"); on_ = !(e && e[0] == '0'); }
    if (!(t > 0.0)) t = qpc_ms();
    if (g_mq_n && (!on_ || t - g_mq_t[g_mq_n - 1] < 1000.0 / 60.0)) { g_mq_x[g_mq_n - 1] = x; g_mq_y[g_mq_n - 1] = y; }
    else {
        if (g_mq_n == MOVE_Q) {
            memmove(g_mq_x, g_mq_x + 1, (MOVE_Q - 1) * sizeof g_mq_x[0]);
            memmove(g_mq_y, g_mq_y + 1, (MOVE_Q - 1) * sizeof g_mq_y[0]);
            memmove(g_mq_t, g_mq_t + 1, (MOVE_Q - 1) * sizeof g_mq_t[0]);
            g_mq_n--;
        }
        g_mq_x[g_mq_n] = x; g_mq_y[g_mq_n] = y; g_mq_t[g_mq_n] = t;
        g_mq_n++;
    }
    g_move_pending = true;
}
static void flush_move(void) {
    if (!g_move_pending) return;
    /* (not while the document is still parsing: the page sees the last one once it has, as browsers send hover
     * at a frame, not between parser chunks.  Each hit test laid out a half-parsed document anew, and the hover
     * recheck that the first move starts kept doing so: on github.com 570 ms of forced layouts before
     * DOMContentLoaded, delaying its hero.  A press goes at once, moving the pointer there itself) */
    if (g_loading && !page_parsed()) { if (g_mq_n > 1) { g_mq_x[0] = g_mq_x[g_mq_n - 1]; g_mq_y[0] = g_mq_y[g_mq_n - 1]; g_mq_t[0] = g_mq_t[g_mq_n - 1]; g_mq_n = 1; } return; }
    g_move_pending = false;
    int n = g_mq_n;
    g_mq_n = 0;
    /* (as many as a frame's time holds, by what a move has cost the page lately, the last always: a page whose
     * moves are slow sees the last alone, as Chrome gives one a frame.  Each given in turn, YouTube's scrubber
     * at ~30 ms a move: the queue never emptied, 4-6 frames a second while dragging) */
    static double cost_ms;   /* (a move's cost, smoothed) */
    int from = 0;
    if (n > 1 && cost_ms > 0.0) {
        int fit = (int)(12.0 / cost_ms);
        if (fit < 1) fit = 1;
        if (fit < n) from = n - fit;
    }
    double t0 = qpc_ms();
    for (int i = from; i < n; i++) mouse_input(0, g_mq_x[i], g_mq_y[i], 0);
    double each = (qpc_ms() - t0) / (double)(n - from);
    cost_ms = cost_ms > 0.0 ? cost_ms * 0.7 + each * 0.3 : each;
}

/* ---- the browser's own UI page (PROTO_UI_PAGE_URL) ------------------------------- */

/* A window's UI (tabs, address bar, window buttons) is this built-in page,
 * drawn by the engine like any other: an opaque tab started at
 * PROTO_UI_PAGE_URL loads it as its about:blank (as its first page: a second
 * engine setup in one process broke the page's script).  Its script talks to the UI process through
 * __cyberUi(command) (TU_UI_CMD) and hears the window's state through
 * __cyberUiState(json) (UT_UI_STATE). */
#include "ui_page_html.inc"
static bool g_ui_page;

static GCValue js_ui_cmd(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val;
    if (!g_ui_page || argc < 1) return JS_UNDEFINED;
    size_t n = 0;
    const char *s = JS_ToCStringLen(ctx, &n, argv[0]);
    if (s && n > 0 && n <= 4096) chan_send(&g_chan, TU_UI_CMD, s, (uint32_t)n, 1000);
    /* (the string is the collector's: nothing to free) */
    return JS_UNDEFINED;
}

static void ui_state_input(const uint8_t *json, uint32_t len) {
    if (!g_ui_page) return;
    JSContextHandle ctx = page_engine_context();
    GCValue fn = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberUiState");
    if (!JS_IsFunction(ctx, fn)) return;
    GCValue arg = JS_NewStringLen(ctx, (const char *)json, len);
    input_result(ctx, JS_Call(ctx, fn, JS_UNDEFINED, 1, &arg));
    g_need_paint = true;
}

static void key_input(const UtKey *k) {
    JSContextHandle ctx = page_engine_context();
    GCValue fn = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyber_tab_key");
    if (!JS_IsFunction(ctx, fn)) return;
    char key[sizeof(k->key) + 1];
    memcpy(key, k->key, sizeof(k->key));
    key[sizeof(k->key)] = 0;
    if (!key[0]) return;
    GCValue args[3] = { JS_NewInt32(ctx, (int32_t)k->kind), JS_NewString(ctx, key), JS_NewBool(ctx, (k->flags & UT_KEY_NO_SCROLL) != 0) };
    input_result(ctx, JS_Call(ctx, fn, JS_UNDEFINED, 3, args));
    g_need_paint = true;
}

/* Whether the keys that scroll would scroll the viewport now (nothing
 * focused or pressed that takes them): the UI then scrolls for them. */
static bool keys_scroll_viewport(void) {
    JSContextHandle ctx = page_engine_context();
    if (!SAFE_VALID(ctx)) return false;
    /* (sent with every frame, and asking lays the page out, its scroll
     * extents read: at most every 300 ms, the last answer between; it only
     * matters when a key comes) */
    static ULONGLONG at;
    static bool last;
    ULONGLONG now = GetTickCount64();
    if (at && now - at < 300) return last;
    /* (what it reads -- the focused element, the one last pressed, the scrollers above it -- changes with input: without
     * any since the last answer, every 2 s.  Asked every 300 ms it read each ancestor's style during YouTube's video
     * switch, ~20 ms of the page thread and the layouts those reads forced) */
    extern unsigned long long page_ms_since_input(void);
    if (at && now - at < 2000 && page_ms_since_input() >= now - at) return last;
    at = now;
    GCValue fn = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberKeyScrollsViewport");
    if (!JS_IsFunction(ctx, fn)) return false;
    GCValue r = JS_Call(ctx, fn, JS_UNDEFINED, 0, NULL);
    if (JS_IsException(r)) { JS_GetException(ctx); return last = false; }
    return last = JS_ToBool(ctx, r) > 0;
}

/* A form's POST the page navigates by: to the UI (TU_NAV_POST), which has the
 * process loading its URL fetch it so (UT_NAV_POST). */
extern void (*g_tab_navigate_post_hook)(const char *url, const char *type, const char *origin, const char *ref,
                                        const uint8_t *body, size_t body_len);
static void tab_navigate(const char *s);
static void tab_navigate_post(const char *url, const char *type, const char *origin, const char *ref,
                              const uint8_t *body, size_t body_len) {
    static uint8_t msg[CHAN_MSG_MAX];
    TuNavPost np = { (uint32_t)strlen(url), (uint32_t)strlen(type), (uint32_t)strlen(origin), (uint32_t)strlen(ref), (uint32_t)body_len };
    uint64_t total = (uint64_t)sizeof(np) + np.url_len + np.type_len + np.origin_len + np.ref_len + np.body_len;
    if (total > sizeof(msg) || np.url_len > PROTO_URL_MAX) {
        /* (too big for one message: by URL, as before) */
        fprintf(stderr, "[tab %u] a form's POST of %zu bytes is too big to send: going to %s without it\n", g_tab, body_len, url);
        tab_navigate(url);
        return;
    }
    uint8_t *p = msg;
    memcpy(p, &np, sizeof(np)); p += sizeof(np);
    memcpy(p, url, np.url_len); p += np.url_len;
    memcpy(p, type, np.type_len); p += np.type_len;
    memcpy(p, origin, np.origin_len); p += np.origin_len;
    memcpy(p, ref, np.ref_len); p += np.ref_len;
    if (body_len) memcpy(p, body, body_len);
    trace("navigate post sent", (unsigned)body_len);
    chan_send(&g_chan, TU_NAV_POST, msg, (uint32_t)total, 1000);
}

/* The page's own script sends it elsewhere (location, a form, a link clicked
 * by script): as a click on a link would. */
extern void (*g_tab_navigate_hook)(const char *url);
static void tab_navigate(const char *s) {
    trace("navigate sent", 0);
    if (s && strlen(s) <= PROTO_URL_MAX) {
        static uint8_t msg[sizeof(TuNavigate) + PROTO_URL_MAX];
        TuNavigate nav = { 0 };
        memcpy(msg, &nav, sizeof(nav));
        size_t n = strlen(s);
        memcpy(msg + sizeof(nav), s, n);
        chan_send(&g_chan, TU_NAVIGATE, msg, (uint32_t)(sizeof(nav) + n), 1000);
    }
}

/* Popups in tabs of their own (frame_api.c remote_popup_open): asked of the
 * UI, posted to through it; what comes back goes to the page's
 * __cyberRemoteMessage / __cyberRemoteGone (platform_api.js). */
extern uint32_t (*g_tab_popup_hook)(uint32_t key, const char *url);
extern void (*g_tab_post_hook)(uint32_t key, const char *target, const char *source, const char *json, size_t json_len);
extern void (*g_tab_popup_close_hook)(uint32_t key);
extern bool g_tab_has_opener;
extern void frame_api_remote_gone(uint32_t key);

static uint32_t tab_popup_open(uint32_t key, const char *url) {
    size_t n = strlen(url);
    if (!key || !n || n > PROTO_URL_MAX) return 0;
    static uint8_t msg[sizeof(TuPopup) + PROTO_URL_MAX];
    TuPopup p = { key };
    memcpy(msg, &p, sizeof(p));
    memcpy(msg + sizeof(p), url, n);
    return chan_send(&g_chan, TU_OPEN_POPUP, msg, (uint32_t)(sizeof(p) + n), 1000) ? key : 0;
}

static void tab_post(uint32_t key, const char *target, const char *source, const char *json, size_t jn) {
    size_t tn = strlen(target), sn = strlen(source);
    if (tn + sn + jn > PROTO_POST_MAX) return;
    static uint8_t msg[sizeof(TuPost) + PROTO_POST_MAX];
    TuPost h = { key, (uint32_t)tn, (uint32_t)sn };
    memcpy(msg, &h, sizeof(h));
    memcpy(msg + sizeof(h), target, tn);
    memcpy(msg + sizeof(h) + tn, source, sn);
    memcpy(msg + sizeof(h) + tn + sn, json, jn);
    chan_send(&g_chan, TU_POST, msg, (uint32_t)(sizeof(h) + tn + sn + jn), 1000);
}

static void tab_popup_close(uint32_t key) {
    TuPopup p = { key };
    chan_send(&g_chan, TU_POPUP_CLOSE, &p, sizeof(p), 1000);
}

static void remote_input(const ChanMsg *m) {
    JSContextHandle ctx = page_engine_context();
    if (!ctx) return;
    GCValue g = JS_GetGlobalObject(ctx);
    if (m->type == UT_POPUP_GONE) {
        if (m->len != sizeof(TuPopup)) return;
        TuPopup p;
        memcpy(&p, m->data, sizeof(p));
        frame_api_remote_gone(p.key);
        GCValue fn = JS_GetPropertyStr(ctx, g, "__cyberRemoteGone");
        if (!JS_IsFunction(ctx, fn)) return;
        GCValue a = JS_NewInt32(ctx, (int32_t)p.key);
        input_result(ctx, JS_Call(ctx, fn, JS_UNDEFINED, 1, &a));
        return;
    }
    if (m->len < sizeof(TuPost)) return;
    TuPost h;
    memcpy(&h, m->data, sizeof(h));
    uint32_t rest = m->len - (uint32_t)sizeof(h);
    if (h.target_len > rest || h.source_len > rest - h.target_len) return;
    const char *b = (const char *)m->data + sizeof(h);
    GCValue fn = JS_GetPropertyStr(ctx, g, "__cyberRemoteMessage");
    if (!JS_IsFunction(ctx, fn)) return;
    GCValue a[4] = { JS_NewInt32(ctx, (int32_t)h.key),
                     JS_NewStringLen(ctx, b + h.target_len + h.source_len, rest - h.target_len - h.source_len),
                     JS_NewStringLen(ctx, b, h.target_len), JS_NewStringLen(ctx, b + h.target_len, h.source_len) };
    input_result(ctx, JS_Call(ctx, fn, JS_UNDEFINED, 4, a));
    g_need_paint = true;
}

static void handle(const ChanMsg *m) {
    if (m->type != UT_SCROLL) flush_scroll();
    switch (m->type) {
    case UT_RESIZE: {
        if (m->len != sizeof(UtSize)) return;
        UtSize sz;
        memcpy(&sz, m->data, sizeof(sz));
        if (sz.width == 0 || sz.height == 0 || sz.width > SURFACE_MAX_W || sz.height > SURFACE_MAX_H) return;
        if (sz.width != g_width || sz.height != g_height) {
            g_width = sz.width;
            g_height = sz.height;
            page_set_viewport((int)g_width, (int)g_height);
            page_request_layout();
        }
        return;
    }
    case UT_SCROLL: {
        if (m->len != sizeof(UtScroll)) return;
        page_note_input();
        UtScroll sc;
        memcpy(&sc, m->data, sizeof(sc));
        trace("scroll in", (unsigned)sc.dy);
        /* (one after another at the same place, as a smooth scroll's steps come: one scroll by their sum) */
        if (g_scroll_pending && (sc.x < 0) == (g_scroll_pend.x < 0) && (sc.x < 0 || (abs(sc.x - g_scroll_pend.x) < 8 && abs(sc.y - g_scroll_pend.y) < 8))) {
            int64_t sum = (int64_t)g_scroll_pend.dy + sc.dy;
            g_scroll_pend.dy = (int32_t)(sum > 100000000 ? 100000000 : sum < -100000000 ? -100000000 : sum);
            g_scroll_pend.seq = sc.seq;
            return;
        }
        flush_scroll();
        g_scroll_pend = sc;
        g_scroll_pending = true;
        return;
    }
    case UT_VISIBLE: {
        if (m->len != sizeof(UtVisible)) return;
        UtVisible v;
        memcpy(&v, m->data, sizeof(v));
        bool hidden = !v.visible;
        if (hidden != g_hidden) {
            g_hidden = hidden;
            page_set_rendering(!hidden);
            if (!hidden) { page_request_layout(); g_need_paint = true; }
        }
        return;
    }
    case UT_NAVIGATE:
        navigate_request(m->data, m->len);
        return;
    case UT_NAV_POST:
        page_set_navigation_post(m->data, m->len);
        return;
    case UT_CLICK: {
        if (m->len != sizeof(UtPoint)) return;
        UtPoint p;
        memcpy(&p, m->data, sizeof(p));
        if (p.x < 0 || p.y < 0 || p.x >= (int32_t)g_width || p.y >= (int32_t)g_height) return;
        flush_move();
        trace("click in", (unsigned)p.y);
        click(p.x, p.y);
        trace("click out", (unsigned)p.y);
        cyber_sampler_mark("@@clickout");   /* (CYBER_SAMPLE_FROM=@@clickout: what comes after a click) */
        return;
    }
    case UT_MOUSE: {
        if (m->len != sizeof(UtMouse)) return;
        UtMouse mm;
        memcpy(&mm, m->data, sizeof(mm));
        if (mm.kind > UT_MOUSE_UP || mm.button > 2) return;
        if (mm.kind != UT_MOUSE_MOVE) page_note_input();
        /* (a press held: its moves and release can be outside the viewport) */
        if (mm.x < -100000 || mm.y < -100000 || mm.x > 100000 || mm.y > 100000) return;
        if (mm.kind == UT_MOUSE_MOVE) {
            queue_move(mm.x, mm.y, mm.t_ms);
            return;
        }
        g_move_pending = false;
        g_mq_n = 0;
        trace(mm.kind == UT_MOUSE_DOWN ? "mouse down in" : "mouse up in", (unsigned)mm.y);
        mouse_input((int)mm.kind, mm.x, mm.y + shown_offset(), mm.button);
        return;
    }
    case UT_KEY: {
        if (m->len != sizeof(UtKey)) return;
        page_note_input();
        UtKey k;
        memcpy(&k, m->data, sizeof(k));
        if (k.kind > UT_KEY_CHAR) return;
        flush_move();
        key_input(&k);
        return;
    }
    case UT_UI_STATE:
        if (m->len > 0) ui_state_input(m->data, m->len);
        return;
    case UT_OPENER:
        g_tab_has_opener = true;
        return;
    case UT_POST:
    case UT_POPUP_GONE:
        remote_input(m);
        return;
    }
}

/* From the coordinator: a new GPU process (CT_GPU), or the answer to a
 * request for the web-GPU process (CT_WEBGPU, CT_WEBGPU_FAILED). */
static int g_webgpu_answer;             /* 0 waiting, 1 granted, -1 refused or ended */
static Chan g_webgpu;                   /* side 0: the tab */

static void ctl_message(const ChanMsg *m) {
    if ((m->type == CT_GPU || m->type == CT_WEBGPU) && m->len == sizeof(CtGpu)) {
        CtGpu g;
        memcpy(&g, m->data, sizeof(g));
        HANDLE s = (HANDLE)(uintptr_t)g.chan_section, e0 = (HANDLE)(uintptr_t)g.chan_ev0,
               e1 = (HANDLE)(uintptr_t)g.chan_ev1;
        if (m->type == CT_WEBGPU) {
            if (g_webgpu_answer == 0) g_webgpu_answer = chan_attach(&g_webgpu, s, e0, e1, 0) ? 1 : -1;
            return;
        }
        /* A new GPU process: everything goes again, and a frame now. */
        if (gpu_client_attach(s, e0, e1)) {
            fprintf(stderr, "[tab %u] drawing with a new GPU process\n", g_tab);
            g_resend_layers = true;
            g_in_flight = false;
            g_need_paint = true;
        }
    } else if (m->type == CT_WEBGPU_FAILED) {
        if (g_webgpu_answer > 0) fprintf(stderr, "[tab %u] the web-GPU process ended\n", g_tab);
        g_webgpu_answer = -1;
    }
}

/* ---- the site's web-GPU process (browser/webgpu_bridge.h) ----------------------- */

/* (asked for already, its answer not yet waited for: webgpu_prewarm) */
static bool g_webgpu_asked;

/* The page has a canvas (the preload scanner saw one): the web-GPU process asked for now, not waited for, so that
 * it has started and made its WebGL device (~200 ms) by the time a script asks for a context.  github.com's hero
 * asked for one 2 s into its load and waited 200-270 ms, before its heading could animate in.
 * CYBER_WEBGPU_PREWARM=0: asked for at the first context. */
static void webgpu_prewarm(void) {
    static int off_ = -1;
    if (off_ < 0) { const char *e = getenv("CYBER_WEBGPU_PREWARM"); off_ = e && e[0] == '0'; }
    if (off_ || g_webgpu_asked || g_webgpu_answer != 0 || !g_have_ctl) return;
    g_webgpu_asked = chan_send(&g_chan, TU_WANT_WEBGPU, NULL, 0, 1000);
}

/* Asked of the coordinator (through the UI) once; its answer waited for. */
static bool webgpu_connect(void) {
    /* (asked again after the one it had ended: its channel let go, a new answer waited for) */
    if (g_webgpu_answer < 0) { chan_close(&g_webgpu); g_webgpu_answer = 0; g_webgpu_asked = false; }
    if (g_webgpu_answer > 0) return true;           /* (granted already: asked for early) */
    if (!g_have_ctl || (!g_webgpu_asked && !chan_send(&g_chan, TU_WANT_WEBGPU, NULL, 0, 1000))) return false;
    g_webgpu_asked = false;
    static ChanMsg m;
    unsigned long long until = GetTickCount64() + 15000;
    while (g_webgpu_answer == 0 && GetTickCount64() < until) {
        int r = chan_recv(&g_ctl, &m);
        if (r < 0) return false;
        if (r > 0) { ctl_message(&m); continue; }
        chan_wait(&g_ctl, 100);
    }
    fprintf(stderr, "[tab %u] web-GPU process: %s\n", g_tab, g_webgpu_answer > 0 ? "granted" : "none");
    return g_webgpu_answer > 0;
}

static bool webgpu_send(uint16_t type, const void *a, uint32_t alen, const void *b, uint32_t blen) {
    return big_send(&g_webgpu, type, a, alen, b, blen, NULL, 0, 10000);
}

/* Shaders compile and work finishes while the page waits: allow it 30 s,
 * unless the coordinator says the process ended. */
static bool webgpu_recv(uint16_t *type, const uint8_t **body, uint32_t *len) {
    static BigRx rx;
    static ChanMsg m;
    unsigned long long until = GetTickCount64() + 30000;
    for (;;) {
        while (g_have_ctl && chan_recv(&g_ctl, &m) > 0) ctl_message(&m);
        if (g_webgpu_answer < 0) return false;
        int r = big_recv(&g_webgpu, &rx);
        if (r < 0) return false;
        if (r > 0) {
            *type = rx.type;
            *body = rx.buf;
            *len = rx.total;
            return true;
        }
        if (GetTickCount64() >= until) return false;
        chan_wait(&g_webgpu, 100);
    }
}

static const WebgpuBridge g_webgpu_bridge = { webgpu_connect, webgpu_send, webgpu_recv };

/* (a canvas's present the size of the last, to the GPU process with no page frame: where the main layer last
 * sent draws it (a fixed or animated layer's isn't redrawn so); CYBER_CANVAS_PAGE_FRAMES=1: page frames as before.
 * With rAF at the display's refresh github.com's WebGPU canvas made a page frame every turn, the main thread
 * building them and the GPU process drawing each, 190 a second, under a scroll) */
static bool canvas_sink(ImageCache *cache, int handle, int w, int h, const uint8_t *px) {
    static int off_ = -1;
    if (off_ < 0) { const char *e = getenv("CYBER_CANVAS_PAGE_FRAMES"); off_ = e && e[0] == '1'; }
    if (off_ || g_hidden || !g_prev_ok) return false;
    const DisplayList *dl = &g_main_layer.dl;
    bool shown = false;
    for (int i = 0; i < dl->count && !shown; i++)
        shown = dl->cmds[i].type == DL_IMAGE && dl->cmds[i].u.image.image_handle == handle;
    return shown && gpu_client_canvas_frame(cache, handle, w, h, px);
}

static bool drain(void) {
    static ChanMsg m;
    bool any = false;
    int r;
    /* (a bounded pass: messages coming as fast as they are handled, a smooth
     * scroll's steps, don't keep the page from its frames) */
    int taken = 0;
    while (taken < 256 && (r = chan_recv(&g_chan, &m)) > 0) {
        handle(&m);
        any = true;
        taken++;
    }
    if (taken == 256) r = 0;
    flush_scroll();
    flush_move();
    if (r < 0) { fflush(stderr); ExitProcess(2); }          /* the UI broke the channel */
    while (g_have_ctl && (r = chan_recv(&g_ctl, &m)) > 0) {
        ctl_message(&m);
        any = true;
    }
    if (webgpu_canvas_dirty_take()) {
        g_need_paint = true;
        any = true;
    }
    uint32_t done;
    int g;
    while ((g = gpu_client_poll(&done)) > 0) {
        if (done == g_frame_no) g_in_flight = false;
        trace("frame done", done);
        any = true;
    }
    if (g < 0) g_in_flight = false;     /* no GPU process: nothing to wait for */
    return any;
}

/* Sleep until the UI or the GPU process sends something, at most ms. */
static void wait_input(DWORD ms) {
    bool ready = !chan_arm(&g_chan) | !gpu_client_arm();
    if (g_have_ctl && !chan_arm(&g_ctl)) ready = true;
    extern HANDLE worker_thread_wake_event(void);
    extern int worker_thread_running(void);
    HANDLE w[4] = { chan_event(&g_chan), gpu_client_event(), NULL, NULL };
    int nw = 2;
    if (g_have_ctl) w[nw++] = chan_event(&g_ctl);
    if (worker_thread_running()) w[nw++] = worker_thread_wake_event();   /* (a worker on its own thread sent something) */
    /* (the log out before sleeping: buffered, it is written a batch at a time, and nothing waits in it while idle) */
    if (!ready) {
        fflush(stderr);
        extern double page_load_trace_clock(void);
        double iw0_ = page_load_trace_clock();
        DWORD wr_ = WaitForMultipleObjects((DWORD)nw, w, FALSE, ms);
        double iw1_ = iw0_ > 0.0 ? page_load_trace_clock() : 0.0;
        if (iw0_ > 0.0 && iw1_ - iw0_ >= 2.0)
            fprintf(stderr, "[load-trace] %.1f idle %.1f ms (asked %ld, woke by %ld)\n", iw0_, iw1_ - iw0_, ms == INFINITE ? -1L : (long)ms, (long)wr_);
    }
    chan_disarm(&g_chan);
    gpu_client_disarm();
    if (g_have_ctl) chan_disarm(&g_ctl);
}

/* ---- the network process ------------------------------------------------- */

/* Requests come from several threads (the JS thread, script and image
 * fetchers).  Each sends its request whole under g_net_send, then waits for
 * its response, which the receiver thread files by id. */
typedef struct Pending {
    uint32_t id;
    bool done;
    uint8_t *msg;                       /* the NT_RESPONSE, whole */
    uint32_t len;
    struct Pending *next;
    struct Part *parts, **parts_end;    /* NT_PARTs not yet observed */
} Pending;

/* A piece of a document's body (NT_PART), for its request's observer. */
typedef struct Part {
    struct Part *next;
    char url[PROTO_URL_MAX + 1];        /* where it came from, after redirects */
    char type[128];                     /* its content type */
    char *heads;                        /* (the first piece's: the response's header block) */
    uint32_t len;
    char data[];
} Part;

static DWORD g_main_thread;
static unsigned long long g_net_idle_ms;    /* the main thread waiting on the network process */
static unsigned long long g_start_tick;     /* when the process started (load timing in the log) */
static unsigned long long load_start_tick(void) { return g_start_tick; }
static void load_progress(void);

static Chan g_net;                      /* side 0: the tab */
static CRITICAL_SECTION g_net_send, g_net_lock;
static CONDITION_VARIABLE g_net_cv;
static Pending *g_pending;
static volatile LONG g_net_id;
static volatile bool g_net_broken;
static char g_elsewhere[PROTO_URL_MAX + 1];     /* our document went to another site: there */

/* ---- WebSockets (the network process's, net_main.c): events queued by the receiver, taken by the page's poll ---- */
typedef struct WsEv { uint32_t id; int kind, code, clean; uint8_t *data; size_t n; struct WsEv *next; } WsEv;
static CRITICAL_SECTION g_ws_lock;
static WsEv *g_ws_head, **g_ws_tail = &g_ws_head;
static volatile LONG g_ws_next;
static volatile LONG g_ws_arrived;      /* (events came since the loop last delivered them) */
static uint32_t ws_open_(const char *url, const char *protocols, const char *origin) {
    uint32_t id = (uint32_t)InterlockedIncrement(&g_ws_next);
    size_t ul = strlen(url) + 1, pl = strlen(protocols) + 1, ol = strlen(origin) + 1;
    char *m = (char *)malloc(ul + pl + ol);
    if (!m) return 0;
    memcpy(m, url, ul); memcpy(m + ul, protocols, pl); memcpy(m + ul + pl, origin, ol);
    EnterCriticalSection(&g_net_send);
    bool sent = !g_net_broken && big_send(&g_net, TN_WS_OPEN, &id, 4, m, (uint32_t)(ul + pl + ol), NULL, 0, 30000);
    LeaveCriticalSection(&g_net_send);
    free(m);
    return sent ? id : 0;
}
static void ws_send_(uint32_t id, int opcode, const void *data, size_t n) {
    uint32_t h[2] = { id, (uint32_t)opcode };
    EnterCriticalSection(&g_net_send);
    if (!g_net_broken) big_send(&g_net, TN_WS_SEND, h, 8, data, (uint32_t)n, NULL, 0, 30000);
    LeaveCriticalSection(&g_net_send);
}
static void ws_close_(uint32_t id, int code, const char *reason, size_t n) {
    int32_t h[2] = { (int32_t)id, code };
    EnterCriticalSection(&g_net_send);
    if (!g_net_broken) big_send(&g_net, TN_WS_CLOSE, h, 8, reason, (uint32_t)n, NULL, 0, 30000);
    LeaveCriticalSection(&g_net_send);
}
static bool ws_poll_(uint32_t id, int *kind, int *code, int *clean, uint8_t **data, size_t *n) {
    EnterCriticalSection(&g_ws_lock);
    WsEv **pp = &g_ws_head, *e = NULL;
    for (; *pp; pp = &(*pp)->next) if ((*pp)->id == id) { e = *pp; *pp = e->next; if (g_ws_tail == &e->next) g_ws_tail = pp; break; }
    LeaveCriticalSection(&g_ws_lock);
    if (!e) return false;
    *kind = e->kind; *code = e->code; *clean = e->clean; *data = e->data; *n = e->n;
    free(e);
    return true;
}
static const HttpWsRemote g_ws_remote = { ws_open_, ws_send_, ws_close_, ws_poll_ };

static DWORD WINAPI net_receiver(void *arg) {
    (void)arg;
    BigRx rx = { 0 };
    for (;;) {
        int r = big_recv(&g_net, &rx);
        if (r < 0) break;
        if (r == 0) { chan_wait(&g_net, 1000); continue; }
        if (rx.type == NT_WS_EVENT && rx.total >= 16) {
            WsEv *e = (WsEv *)calloc(1, sizeof *e);
            if (!e) continue;
            uint32_t kind, clean; int32_t code;
            memcpy(&e->id, rx.buf, 4); memcpy(&kind, rx.buf + 4, 4); memcpy(&code, rx.buf + 8, 4); memcpy(&clean, rx.buf + 12, 4);
            e->kind = (int)kind; e->code = code; e->clean = (int)clean;
            e->n = rx.total - 16;
            e->data = (uint8_t *)malloc(e->n + 1);
            if (!e->data) { free(e); continue; }
            memcpy(e->data, rx.buf + 16, e->n);
            e->data[e->n] = 0;
            EnterCriticalSection(&g_ws_lock);
            *g_ws_tail = e;
            g_ws_tail = &e->next;
            LeaveCriticalSection(&g_ws_lock);
            InterlockedExchange(&g_ws_arrived, 1);
            http_ws_touch();
            continue;
        }
        if (rx.type == NT_PART && rx.total > 12) {
            uint32_t id, ulen, tlen;
            memcpy(&id, rx.buf, 4);
            memcpy(&ulen, rx.buf + 4, 4);
            if (ulen > PROTO_URL_MAX || ulen + 12 > rx.total) continue;
            memcpy(&tlen, rx.buf + 8 + ulen, 4);
            if (tlen > 40000 || 12 + ulen + tlen > rx.total) continue;
            uint32_t head = 12 + ulen + tlen;
            Part *part = (Part *)malloc(sizeof(Part) + rx.total - head);
            if (!part) continue;
            part->next = NULL;
            memcpy(part->url, rx.buf + 8, ulen);
            part->url[ulen] = 0;
            {
                const char *tp = (const char *)rx.buf + 12 + ulen;
                const char *nlp = memchr(tp, '\n', tlen);
                uint32_t t0 = nlp ? (uint32_t)(nlp - tp) : tlen;
                if (t0 >= sizeof part->type) t0 = sizeof part->type - 1;
                memcpy(part->type, tp, t0);
                part->type[t0] = 0;
                part->heads = NULL;
                if (nlp) {
                    size_t hn = tlen - (uint32_t)(nlp - tp) - 1;
                    if ((part->heads = (char *)malloc(hn + 1))) { memcpy(part->heads, nlp + 1, hn); part->heads[hn] = 0; }
                }
            }
            part->len = rx.total - head;
            memcpy(part->data, rx.buf + head, part->len);
            EnterCriticalSection(&g_net_lock);
            Pending *p = g_pending;
            while (p && (p->id != id || p->done)) p = p->next;
            if (p) {
                *p->parts_end = part;
                p->parts_end = &part->next;
                WakeAllConditionVariable(&g_net_cv);
            }
            LeaveCriticalSection(&g_net_lock);
            if (!p) { free(part->heads); free(part); }
            continue;
        }
        if (rx.type != NT_RESPONSE || rx.total < sizeof(NetResponse)) continue;
        uint32_t id;
        memcpy(&id, rx.buf, 4);
        EnterCriticalSection(&g_net_lock);
        for (Pending *p = g_pending; p; p = p->next) {
            if (p->id != id || p->done) continue;
            p->msg = rx.buf;            /* taken over */
            p->len = rx.total;
            p->done = true;
            rx.buf = NULL;
            rx.cap = 0;
            break;
        }
        WakeAllConditionVariable(&g_net_cv);
        LeaveCriticalSection(&g_net_lock);
    }
    fprintf(stderr, "[tab %u] the network channel broke\n", g_tab);
    EnterCriticalSection(&g_net_lock);
    g_net_broken = true;
    WakeAllConditionVariable(&g_net_cv);
    LeaveCriticalSection(&g_net_lock);
    return 0;
}

/* How long the main thread waits for a resource that holds up script (a
 * stylesheet, say) before going on without it, in ms; 0: as long as it takes.
 * (What holds it up might be waiting on this very page's script.) */
static unsigned g_net_main_limit;

/* (the early document request kept the main thread waiting: the work its network waits do, as below) */
static void early_idle(unsigned waited_ms)
{
    extern void css_layout_warm_sheets(void);
    extern void css_layout_warm_viewport(double vw, double vh);
    css_layout_warm_viewport((double)g_width, (double)g_height);
    css_layout_warm_sheets();
    if (waited_ms >= 30) {
        extern void frame_spare_realms_warm(void);
        frame_spare_realms_warm();
    }
}

static unsigned net_main_limit(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("CYBER_SYNC_NET_LIMIT_MS");
        v = e ? atoi(e) : 30000;
    }
    return (unsigned)v;
}

/* Send a message that expects a response, and wait for it (malloc'd). */
static uint8_t *net_call(uint16_t type, uint32_t id, const void *a, uint32_t alen, const void *b, uint32_t blen,
                         const void *c, uint32_t clen, uint32_t *len) {
    Pending p = { id, false, NULL, 0, NULL, NULL, NULL };
    p.parts_end = &p.parts;
    EnterCriticalSection(&g_net_lock);
    p.next = g_pending;
    g_pending = &p;
    LeaveCriticalSection(&g_net_lock);
    EnterCriticalSection(&g_net_send);
    bool sent = !g_net_broken && big_send(&g_net, type, a, alen, b, blen, c, clen, 30000);
    LeaveCriticalSection(&g_net_send);
    /* While it waits: the parts of a document go to this thread's observer
     * (the parser) as they come, and on the main thread during the load,
     * what is there is painted (load_progress), even while a script holds
     * the parser. */
    bool main = GetCurrentThreadId() == g_main_thread;
    ULONGLONG wait_start = GetTickCount64();
    unsigned limit = main ? g_net_main_limit : 0;
    ULONGLONG last_part = 0;            /* (when parts last came: a frame waits for a stall) */
    bool reply_waited = false;
    /* (only the document's own parts hold a frame back: a subresource's, a
     *  style sheet's or a script's, are what a frame waits on) */
    bool doc_stream = main && http_body_observing();
    extern double page_load_trace_clock(void);
    double nw0_ = main ? page_load_trace_clock() : 0.0;
    uint64_t idle0_ = g_net_idle_ms;
    EnterCriticalSection(&g_net_lock);
    while (sent && !g_net_broken) {
        Part *parts = p.parts;
        p.parts = NULL;
        p.parts_end = &p.parts;
        if (parts) {
            LeaveCriticalSection(&g_net_lock);
            for (Part *q = parts, *n; q; q = n) {
                n = q->next;
                /* (The document's URL: page_observe takes it from here.) */
                if (q->url[0]) http_set_last_url(q->url);
                http_set_last_content_type(q->type);
                if (q->heads) {
                    extern void http_set_last_headers(const char *h, size_t n);
                    http_set_last_headers(q->heads, strlen(q->heads));
                    free(q->heads);
                }
                bool more_was = g_doc_more;
                if (doc_stream) g_doc_more = true;
                http_body_observe(q->data, q->len);
                g_doc_more = more_was;
                free(q);
            }
            if (doc_stream) last_part = load_ms();
            EnterCriticalSection(&g_net_lock);
            continue;
        }
        if (p.done) break;
        if (limit && GetTickCount64() - wait_start > limit) break;
        DWORD sleep_ms = main ? 100 : INFINITE;
        /* (a reply the network process has at hand, a cookie or a cached
         *  module: waited for a moment first, no frame painted inside the
         *  script that asked.  CYBER_NET_PAINT_AFTER=<ms>) */
        if (main && !reply_waited) {
            reply_waited = true;
            static long rw = -1;
            if (rw < 0) { const char *e = getenv("CYBER_NET_PAINT_AFTER"); rw = e ? atol(e) : 0; if (rw < 0) rw = 0; }
            /* (document.cookie and the Cookie Store's list: the network process has them at hand, so 20 ms
             * for the reply first; a load frame painted inside the read made each 12-19 ms on YouTube's watch page) */
            long rw_ = rw > 0 ? rw : type == TN_COOKIE_GET ? 20 : 0;
            if (rw_ > 0) { SleepConditionVariableCS(&g_net_cv, &g_net_lock, (DWORD)rw_); continue; }
        }
        if (main) {
            LeaveCriticalSection(&g_net_lock);
            /* (a frame of what is there once the network has kept it waiting
             *  a while: not in the gaps of a page streaming in) */
            ULONGLONG since = last_part ? load_ms() - last_part : ~0ULL;
            bool more_was = g_doc_more;
            g_doc_more = since < load_stall_ms();
            if (g_doc_more) sleep_ms = (DWORD)(load_stall_ms() - since) + 1;
            /* (the frame's own requests, an @import its layout fetches, are
             *  not the document's body: the observer set aside meanwhile) */
            void *ofn, *ous;
            http_body_observer_pause(&ofn, &ous);
            /* (and what they fetch is a subresource's: inside the document's own request this thread's
             *  context says navigate, which made a style sheet of another site's (Google Fonts', on
             *  electrek.co) "another site's document", refused) */
            HttpRequestContext rcw_;
            http_request_context_get(&rcw_);
            if (rcw_.mode == HTTP_MODE_NAVIGATE) http_request_context_set(HTTP_MODE_NO_CORS, "");
            /* (the document's own wait: its sheets that came made ready for its first layout) */
            if (doc_stream) {
                extern void css_layout_warm_sheets(void);
                extern void css_layout_warm_viewport(double vw, double vh);
                css_layout_warm_viewport((double)g_width, (double)g_height);   /* (its frames' size) */
                css_layout_warm_sheets();
                /* (and, kept waiting a while, the realms of frames its scripts may make, frame_api.c) */
                if (GetTickCount64() - wait_start >= 30) {
                    extern void frame_spare_realms_warm(void);
                    frame_spare_realms_warm();
                }
            }
            load_progress();
            http_request_context_set(rcw_.mode, rcw_.initiator);
            http_body_observer_resume(ofn, ous);
            g_doc_more = more_was;
            EnterCriticalSection(&g_net_lock);
            if (p.done || p.parts) continue;
        }
        ULONGLONG slept = main ? GetTickCount64() : 0;
        SleepConditionVariableCS(&g_net_cv, &g_net_lock, sleep_ms);
        if (main) g_net_idle_ms += GetTickCount64() - slept;
    }
    if (nw0_ > 0.0 && g_net_idle_ms - idle0_ >= 3) {
        char what_[96];
        size_t wl_ = alen < sizeof what_ - 1 ? alen : sizeof what_ - 1;
        for (size_t i = 0; i < wl_; i++) { char ch = a ? ((const char *)a)[i] : 0; what_[i] = ch >= 32 && ch < 127 ? ch : '.'; }
        what_[wl_] = 0;
        fprintf(stderr, "[load-trace] %.1f net wait type %u: idle %llu ms of %.1f: %s\n", nw0_, (unsigned)type,
                (unsigned long long)(g_net_idle_ms - idle0_), page_load_trace_clock() - nw0_, what_);
    }
    for (Pending **pp = &g_pending; *pp; pp = &(*pp)->next)
        if (*pp == &p) { *pp = p.next; break; }
    for (Part *q = p.parts, *n; q; q = n) {
        n = q->next;
        free(q->heads);
        free(q);
    }
    LeaveCriticalSection(&g_net_lock);
    if (main && g_load_held) {
        bool more_was = g_doc_more;
        g_doc_more = false;
        void *ofn, *ous;
        http_body_observer_pause(&ofn, &ous);
        HttpRequestContext rcw_;   /* (a subresource's, as in the wait above) */
        http_request_context_get(&rcw_);
        if (rcw_.mode == HTTP_MODE_NAVIGATE) http_request_context_set(HTTP_MODE_NO_CORS, "");
        load_progress();
        http_request_context_set(rcw_.mode, rcw_.initiator);
        http_body_observer_resume(ofn, ous);
        g_doc_more = more_was;
    }
    *len = p.len;
    return p.msg;
}

/* CYBER_NET_LOG=1: each request's start (from the tab's start), time and size. */
static bool net_log(void) {
    static int on = -1;
    if (on < 0) on = getenv("CYBER_NET_LOG") ? 1 : 0;
    return on;
}

static bool net_request(const char *url, const char *method, const char *body, size_t body_len,
                        const char **headers, size_t nheaders, HttpBuffer *out, int *status,
                        char *err, size_t err_len) {
    memset(out, 0, sizeof(*out));
    trace(method[0] == 'P' ? "request POST" : "request", (unsigned)body_len);
    if (body_len > BIG_MAX / 2) { snprintf(err, err_len, "request body too large"); return false; }
    /* method, url, headers: NUL-terminated, after the fixed part */
    size_t hlen = 0;
    for (size_t i = 0; i < nheaders; i++) hlen += strlen(headers[i]) + 1;
    size_t mlen = strlen(method) + 1, ulen = strlen(url) + 1;
    HttpRequestContext rc;
    http_request_context_get(&rc);
    /* (a subresource with no initiator of its own: the page's, so the network process judges it by origin (ORB), not by site) */
    { extern const char *http_page_origin(void); if (!rc.initiator[0] && rc.mode == HTTP_MODE_NO_CORS && http_page_origin()[0]) snprintf(rc.initiator, sizeof rc.initiator, "%s", http_page_origin()); }
    size_t ilen = strlen(rc.initiator) + 1;
    char *strs = (char *)malloc(mlen + ulen + hlen + ilen);
    if (!strs) return false;
    memcpy(strs, method, mlen);
    memcpy(strs + mlen, url, ulen);
    size_t o = mlen + ulen;
    for (size_t i = 0; i < nheaders; i++) {
        size_t n = strlen(headers[i]) + 1;
        memcpy(strs + o, headers[i], n);
        o += n;
    }
    memcpy(strs + o, rc.initiator, ilen);
    o += ilen;
    NetRequest q = { (uint32_t)InterlockedIncrement(&g_net_id), (uint32_t)mlen, (uint32_t)ulen, (uint32_t)hlen,
                     (uint32_t)nheaders, (uint32_t)body_len, (uint32_t)rc.mode, (uint32_t)ilen };
    uint32_t len = 0;
    ULONGLONG t0 = load_ms();
    g_net_main_limit = rc.mode == HTTP_MODE_NAVIGATE ? 0 : net_main_limit();
    uint8_t *m = net_call(TN_REQUEST, q.id, &q, sizeof(q), strs, (uint32_t)o, body, (uint32_t)body_len, &len);
    g_net_main_limit = 0;
    free(strs);
    trace(method[0] == 'P' ? "response POST" : "response", len);
    if (net_log())
        fprintf(stderr, "[net] %llu ms +%llu ms %s %u bytes %s %.120s\n", t0 - g_start_tick, load_ms() - t0,
                GetCurrentThreadId() == g_main_thread ? "main" : "pool", len, method, url);
    NetResponse r;
    if (!m || len < sizeof(r)) {
        free(m);
        snprintf(err, err_len, "no response from the network process");
        return false;
    }
    memcpy(&r, m, sizeof(r));
    if ((uint64_t)sizeof(r) + r.url_len + r.headers_len + r.error_len + r.body_len != len) {
        free(m);
        snprintf(err, err_len, "malformed response from the network process");
        return false;
    }
    const char *final_url = (const char *)m + sizeof(r);
    const uint8_t *p = m + sizeof(r) + r.url_len;
    if (status) *status = r.status;
    if (r.ok == NET_ELSEWHERE && rc.mode == HTTP_MODE_NAVIGATE && r.url_len && r.url_len <= PROTO_URL_MAX) {
        /* Our document is another site's (a redirect went there): the UI
         * navigates there, in a tab of that site (main). */
        snprintf(g_elsewhere, sizeof(g_elsewhere), "%.*s", (int)r.url_len, final_url);
        snprintf(err, err_len, "another site's document: %s", g_elsewhere);
        free(m);
        return false;
    }
    if (r.ok != NET_OK) {
        snprintf(err, err_len, "%.*s", (int)r.error_len, (const char *)p + r.headers_len);
        free(m);
        return false;
    }
    /* Where it ended, after redirects: the document's URL (http_last_url). */
    if (r.url_len) {
        char *u = (char *)malloc((size_t)r.url_len + 1);
        if (u) {
            memcpy(u, final_url, r.url_len);
            u[r.url_len] = 0;
            http_set_last_url(u);
            free(u);
        }
    }
    out->headers = (char *)malloc((size_t)r.headers_len + 1);
    out->data = (char *)malloc((size_t)r.body_len + 1);
    if (!out->headers || !out->data) {
        free(out->headers); free(out->data); free(m);
        memset(out, 0, sizeof(*out));
        return false;
    }
    memcpy(out->headers, p, r.headers_len);
    out->headers[r.headers_len] = 0;
    out->headers_size = r.headers_len;
    memcpy(out->data, p + r.headers_len + r.error_len, r.body_len);
    out->data[r.body_len] = 0;
    out->size = r.body_len;
    free(m);
    return true;
}

static char *net_cookie_get(const char *url) {
    NetCookieGet g = { (uint32_t)InterlockedIncrement(&g_net_id) };
    uint32_t len = 0;
    ULONGLONG ck_t0 = load_ms();
    uint8_t *m = net_call(TN_COOKIE_GET, g.id, &g, sizeof(g), url, (uint32_t)strlen(url), NULL, 0, &len);
    if (getenv("CYBER_COOKIE_LOG")) fprintf(stderr, "[cookie] get %llu ms +%llu ms %.80s\n", ck_t0 - g_start_tick, load_ms() - ck_t0, url);
    NetResponse r;
    char *s = NULL;
    if (m && len >= sizeof(r)) {
        memcpy(&r, m, sizeof(r));
        if (r.ok == NET_OK && (uint64_t)sizeof(r) + r.url_len + r.headers_len + r.error_len + r.body_len == len) {
            s = (char *)malloc((size_t)r.body_len + 1);
            if (s) {
                memcpy(s, m + sizeof(r) + r.url_len + r.headers_len + r.error_len, r.body_len);
                s[r.body_len] = 0;
            }
        }
    }
    free(m);
    return s;
}

static void net_cookie_set(const char *url, const char *line) {
    EnterCriticalSection(&g_net_send);
    if (!g_net_broken)
        big_send(&g_net, TN_COOKIE_SET, url, (uint32_t)strlen(url) + 1, line, (uint32_t)strlen(line), NULL, 0, 30000);
    LeaveCriticalSection(&g_net_send);
}

static const HttpRemote g_remote = { net_request, net_cookie_get, net_cookie_set };

/* ---- the storage service (the JS thread only) ---------------------------------- */

static Chan g_store;                    /* side 0: the tab */
static bool g_have_store;
static BigRx g_store_rx;
static uint32_t g_store_id;
static char g_site[SITE_MAX];            /* the page's site: its frames from others are partitioned */

/* UT_NAVIGATE: a page of this process's site, loaded here next; another
 * site's is refused (this process is its site's alone: SANDBOX_DESIGN.md). */
/* The page's time origin (performance.timeOrigin) and the load's start: when the UI asked for it (at, performance-counter
 * ms), else, for the process's first page, when the process was made (the UI made it for that page). */
static void nav_origin(double at) {
    extern void performance_set_time_origin(double qpc_ms);
    if (!(at > 0.0)) {
        FILETIME c, e, k, u, now;
        if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return;
        GetSystemTimePreciseAsFileTime(&now);
        ULARGE_INTEGER ci = { .LowPart = c.dwLowDateTime, .HighPart = c.dwHighDateTime }, ni = { .LowPart = now.dwLowDateTime, .HighPart = now.dwHighDateTime };
        LARGE_INTEGER f, q;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&q);
        double since = ni.QuadPart > ci.QuadPart ? (double)(ni.QuadPart - ci.QuadPart) / 1e4 : 0.0;
        if (since > 5000.0) return;   /* (a process long made: its first page not what it was made for) */
        at = (double)q.QuadPart * 1000.0 / (double)f.QuadPart - since;
    }
    performance_set_time_origin(at);
    ULONGLONG now_ = load_ms();
    if (at < (double)now_) g_start_tick = (ULONGLONG)at;
}
static double g_next_nav_ms;   /* (when the UI asked for g_next_url, performance counter ms; 0: not said) */
static void navigate_request(const uint8_t *url, uint32_t len) {
    char scheme[8], host[SITE_HOST_MAX + 1], site[SITE_MAX];
    uint32_t ulen = (uint32_t)strnlen((const char *)url, len);
    double at = 0.0;
    if (len >= ulen + 1 + sizeof(double)) memcpy(&at, url + ulen + 1, sizeof at);
    len = ulen;
    if (len == 0 || len > PROTO_URL_MAX || !g_site[0] ||
        !site_url_host(url, len, scheme, sizeof(scheme), host, sizeof(host)) || !site_of(scheme, host, site) ||
        strcmp(site, g_site) != 0) {
        fprintf(stderr, "[tab %u] not loading another site's page here\n", g_tab);
        return;
    }
    memcpy(g_next_url, url, len);
    g_next_url[len] = 0;
    g_next_nav_ms = at;
    trace("navigate", len);
}

/* (one call at a time: the fetch workers read code cache entries ahead, code_cache.c) */
static SRWLOCK g_store_call_lock = SRWLOCK_INIT;
static bool store_call_(uint16_t type, const char *path, const void *data, uint32_t dlen, char **out, size_t *out_len);
static bool store_call(uint16_t type, const char *path, const void *data, uint32_t dlen,
                       char **out, size_t *out_len) {
    AcquireSRWLockExclusive(&g_store_call_lock);
    bool r = store_call_(type, path, data, dlen, out, out_len);
    ReleaseSRWLockExclusive(&g_store_call_lock);
    return r;
}
static bool store_call_(uint16_t type, const char *path, const void *data, uint32_t dlen,
                        char **out, size_t *out_len) {
    if (!g_have_store) return false;
    /* The service would refuse it (its quota), and a message past the quota
     * is past its channel's limit: it would drop the channel instead. */
    if (dlen > STORE_QUOTA_BYTES) return false;
    StoreRequest r = { ++g_store_id, 0, (uint32_t)strlen(path), dlen };
    if (!big_send(&g_store, type, &r, sizeof(r), path, r.path_len, data, dlen, 5000)) return false;
    for (;;) {
        int got = big_recv(&g_store, &g_store_rx);
        if (got < 0) { g_have_store = false; return false; }
        if (got == 0) { if (!chan_wait(&g_store, 10000)) return false; continue; }
        StoreResult res;
        if (g_store_rx.type != ST_RESULT || g_store_rx.total < sizeof(res)) continue;
        memcpy(&res, g_store_rx.buf, sizeof(res));
        if (res.id != r.id) continue;
        if (res.data_len != g_store_rx.total - sizeof(res)) return false;
        if (out && res.ok && g_store_rx.cap > (1u << 20) && g_store_rx.cap > res.data_len) {
            /* A big result takes the receive buffer itself: kept, YouTube's 16 MB code cache read stayed
             * allocated for the life of the tab, next to its copy. */
            memmove(g_store_rx.buf, g_store_rx.buf + sizeof(res), res.data_len);
            /* (its capacity doubled as parts came: down to the data) */
            uint8_t *fit = (uint8_t *)realloc(g_store_rx.buf, (size_t)res.data_len + 1);
            if (fit) g_store_rx.buf = fit;
            *out = (char *)g_store_rx.buf;
            *out_len = res.data_len;
            g_store_rx.buf = NULL;
            g_store_rx.cap = 0;
            g_store_rx.busy = false;
            return true;
        }
        if (out && res.ok) {
            *out = (char *)malloc((size_t)res.data_len + 1);
            if (!*out) return false;
            memcpy(*out, g_store_rx.buf + sizeof(res), res.data_len);
            *out_len = res.data_len;
        }
        return res.ok != 0;
    }
}

/* A name as a path component: itself if it is one ([a-z0-9_.-], at most
 * 64), else h<a 64-bit hash>. */
static void component(const char *name, char *out, size_t cap) {
    bool ok = strlen(name) <= 64 && name[0] && name[0] != '.';
    for (const char *p = name; ok && *p; p++)
        ok = (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '.' || *p == '-';
    if (ok) {
        snprintf(out, cap, "%s", name);
        return;
    }
    uint64_t h = 1469598103934665603ull;
    for (const char *p = name; *p; p++) h = (h ^ (uint8_t)*p) * 1099511628211ull;
    snprintf(out, cap, "h%016llx", (unsigned long long)h);
}

/* An origin's localStorage file: local_storage/<scheme>_<host>_<port>,
 * under partitions/<its site> when its site isn't the page's (a frame from
 * another site keeps its storage under the page's site: section 9). */
static bool local_storage_path(const char *origin, char *out, size_t cap) {
    char scheme[8], host[SITE_HOST_MAX + 1], site[SITE_MAX];
    if (!site_url_host((const uint8_t *)origin, (uint32_t)strlen(origin), scheme, sizeof(scheme), host,
                       sizeof(host)) || !site_of(scheme, host, site))
        return false;
    int port = !strcmp(scheme, "https") ? 443 : 80;
    const char *a = strstr(origin, "://") + 3, *end = a + strcspn(a, "/?#");
    for (const char *p = end; p > a; p--)
        if (p[-1] == ':') { port = atoi(p); break; } else if (p[-1] < '0' || p[-1] > '9') break;
    char name[SITE_HOST_MAX + 32], file[80], part[80];
    snprintf(name, sizeof(name), "%s_%s_%d", scheme, host, port);
    component(name, file, sizeof(file));
    if (!strcmp(site, g_site)) {
        snprintf(out, cap, "local_storage/%s", file);
        return true;
    }
    for (char *p = site; *p; p++) if (*p == '+') *p = '_';          /* not in a path component */
    component(site, part, sizeof(part));
    snprintf(out, cap, "partitions/%s/local_storage/%s", part, file);
    return true;
}

static bool local_storage_load_(const char *origin, char **data, size_t *len) {
    char path[256];
    return local_storage_path(origin, path, sizeof(path)) && store_call(TS_READ, path, NULL, 0, data, len);
}

/* The page origin's localStorage read as its navigation starts, on a thread of its own: the page's first use
 * waited on the storage service for it (Google Docs: 237 KB, ~9 ms of its load).  Taken once, by the first load of
 * that origin; CYBER_LS_PREFETCH=0: read when first used. */
static struct { char *origin; char *data; size_t len; bool ok; HANDLE th; } g_lsp;
static DWORD WINAPI ls_prefetch_thread(LPVOID arg) {
    (void)arg;
    g_lsp.ok = local_storage_load_(g_lsp.origin, &g_lsp.data, &g_lsp.len);
    return 0;
}
static void local_storage_prefetch(const char *url) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("CYBER_LS_PREFETCH"); on = !(e && e[0] == 0x30); }
    if (!on || !g_have_store || !g_site[0] || g_lsp.th || g_lsp.origin) return;
    WUrl u;
    if (wurl_parse(url, strlen(url), NULL, &u) != 0) return;
    char *o = wurl_origin(&u);
    wurl_free(&u);
    if (!o || !strcmp(o, "null") || strncmp(o, "http", 4)) { free(o); return; }
    g_lsp.origin = o;
    g_lsp.th = CreateThread(NULL, 0, ls_prefetch_thread, NULL, 0, NULL);
    if (!g_lsp.th) { free(g_lsp.origin); g_lsp.origin = NULL; }
}
static bool local_storage_load(const char *origin, char **data, size_t *len) {
    if (g_lsp.th && g_lsp.origin && !strcmp(origin, g_lsp.origin)) {
        WaitForSingleObject(g_lsp.th, INFINITE);
        CloseHandle(g_lsp.th);
        g_lsp.th = NULL;
        bool ok = g_lsp.ok;
        *data = g_lsp.data;
        *len = g_lsp.len;
        g_lsp.data = NULL;
        if (ok) return true;
        free(*data);
        *data = NULL;
    }
    return local_storage_load_(origin, data, len);
}

static const StorageBackend g_storage = { local_storage_load };

/* The bytecode cache (code_cache.h) in the site's folder: cache/code/<key>,
 * which the storage service keeps within the site's cache budget. */
static bool code_cache_load(const char *key, uint8_t **data, size_t *len) {
    char path[64];
    snprintf(path, sizeof(path), "cache/code/%s", key);
    char *d = NULL;
    if (!store_call(TS_READ, path, NULL, 0, &d, len)) return false;
    *data = (uint8_t *)d;
    return true;
}

static void code_cache_save(const char *key, const uint8_t *data, size_t len) {
    char path[64];
    snprintf(path, sizeof(path), "cache/code/%s", key);
    if (len <= 0xffffffffu) store_call(TS_WRITE, path, data, (uint32_t)len, NULL, NULL);
}

static const CodeCacheStore g_code_cache = { code_cache_load, code_cache_save };

static DWORD WINAPI font_index_thread(void *fn) {
    ((void (*)(void))fn)();
    return 0;
}

static void save_local_storage(void) {
    static ULONGLONG last;
    if (!g_have_store || GetTickCount64() - last < 500) return;
    last = GetTickCount64();
    char *origin, *data, path[256];
    size_t len;
    while (storage_local_take_changes(&origin, &data, &len)) {
        if (local_storage_path(origin, path, sizeof(path)) &&
            !store_call(TS_WRITE, path, data, (uint32_t)len, NULL, NULL))
            fprintf(stderr, "[tab %u] could not save localStorage of %s\n", g_tab, origin);
        free(origin);
        free(data);
    }
}

/* ---- main --------------------------------------------------------------- */

static char *unhex(const char *s) {
    size_t n = strlen(s) / 2;
    char *out = (char *)malloc(n + 1);
    for (size_t i = 0; i < n; i++) {
        unsigned v = 0;
        sscanf(s + 2 * i, "%2x", &v);
        out[i] = (char)v;
    }
    out[n] = 0;
    return out;
}

/* The CPU time the main thread and the whole process have used, in ms. */
static void cpu_ms(double *thread_ms, double *process_ms) {
    FILETIME c, e, k, u;
    *thread_ms = *process_ms = 0;
    if (GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u))
        *thread_ms = (double)((((unsigned long long)k.dwHighDateTime << 32) | k.dwLowDateTime) +
                              (((unsigned long long)u.dwHighDateTime << 32) | u.dwLowDateTime)) / 1e4;
    if (GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u))
        *process_ms = (double)((((unsigned long long)k.dwHighDateTime << 32) | k.dwLowDateTime) +
                               (((unsigned long long)u.dwHighDateTime << 32) | u.dwLowDateTime)) / 1e4;
}

/* The system timer at 1 ms while this tab runs, as a browser's renderer
 * asks: a page's 2 ms setTimeout, and the waits for it, otherwise come
 * every 15.6 ms.  (ntdll's call: winmm's timeBeginPeriod would load user32,
 * which can't start in a process without win32k.) */
/* (Windows 11 lets a process whose windows aren't seen keep its 1 ms timer only
 * when it says power throttling of timer resolution is off) */
static void keep_fine_timer(void) {
    PROCESS_POWER_THROTTLING_STATE st;
    memset(&st, 0, sizeof st);
    st.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    st.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION | PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    st.StateMask = 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &st, sizeof st);
}
static void fine_timer(void) {
    keep_fine_timer();
    typedef LONG(NTAPI * SetRes)(ULONG, BOOLEAN, PULONG);
    SetRes set = (SetRes)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetTimerResolution");
    ULONG actual = 0;
    if (set) set(10000, TRUE, &actual);   /* (100 ns units) */
}

/* A crash, in the tab's log: where, the module's base (addr2line takes the
 * address less the base plus the image base) and the stack. */
static LONG WINAPI tab_crash_filter(EXCEPTION_POINTERS *ep) {
    fprintf(stderr, "[tab %u] crashed: exception 0x%08lX at %p (module base %p)\n", g_tab,
            (unsigned long)ep->ExceptionRecord->ExceptionCode, ep->ExceptionRecord->ExceptionAddress,
            (void *)GetModuleHandleA(NULL));
    /* (an access violation: what it read or wrote, and where) */
    if (ep->ExceptionRecord->ExceptionCode == 0xC0000005 && ep->ExceptionRecord->NumberParameters >= 2)
        fprintf(stderr, "[tab %u] %s %p\n", g_tab, ep->ExceptionRecord->ExceptionInformation[0] == 1 ? "writing" :
                ep->ExceptionRecord->ExceptionInformation[0] == 8 ? "executing" : "reading",
                (void *)ep->ExceptionRecord->ExceptionInformation[1]);
    void *frames[32];
    USHORT n = RtlCaptureStackBackTrace(0, 32, frames, NULL);
    for (USHORT i = 0; i < n; i++) fprintf(stderr, "  #%2d %p\n", (int)i, frames[i]);
    fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
}

/* An abort (an assert, a smashed stack's check, heap damage the heap manager found): the log's
 * buffered lines and the stack, which a fast fail ends the process before the filter above sees --
 * Google Docs' home page ended its tab so with nothing in the log */
static void tab_abort_report(const char *what) {
    fprintf(stderr, "[tab %u] %s (module base %p)\n", g_tab, what, (void *)GetModuleHandleA(NULL));
    void *frames[48];
    USHORT n = RtlCaptureStackBackTrace(1, 48, frames, NULL);
    for (USHORT i = 0; i < n; i++) fprintf(stderr, "  #%2d %p\n", (int)i, frames[i]);
    fflush(stderr);
}
static void tab_on_abort(int sig) { (void)sig; tab_abort_report("aborted"); }
static LONG CALLBACK tab_heap_veh(EXCEPTION_POINTERS *ep) {
    if (ep->ExceptionRecord->ExceptionCode == 0xC0000374) tab_abort_report("heap corruption");
    return EXCEPTION_CONTINUE_SEARCH;
}

int cb_tab_main(int argc, char **argv) {
    g_tab_navigate_hook = tab_navigate;
    g_tab_navigate_post_hook = tab_navigate_post;
    g_tab_popup_hook = tab_popup_open;
    g_tab_post_hook = tab_post;
    g_tab_popup_close_hook = tab_popup_close;
    SetUnhandledExceptionFilter(tab_crash_filter);
    signal(SIGABRT, tab_on_abort);
    AddVectoredExceptionHandler(0, tab_heap_veh);
    /* (stderr buffered: unbuffered, each piece of a formatted line was its own write; flushed at each wait for input and on a crash) */
    setvbuf(stderr, NULL, _IOFBF, 1 << 16);
    g_start_tick = load_ms();
    fine_timer();
    det_clock_set_js_thread();
    HANDLE sec = NULL, e0 = NULL, e1 = NULL;
    HANDLE net[3] = { 0 }, store[3] = { 0 }, gpu[3] = { 0 }, ctl[3] = { 0 };
    const char *url_hex = NULL;
    bool spare = false;   /* (--spare: the engine set up, then the page the UI sends, UT_NAVIGATE) */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--chan") && i + 3 < argc) {
            sec = spawn_handle_from_arg(argv[++i]);
            e0 = spawn_handle_from_arg(argv[++i]);
            e1 = spawn_handle_from_arg(argv[++i]);
        } else if ((!strcmp(argv[i], "--net") || !strcmp(argv[i], "--store") || !strcmp(argv[i], "--gpu") ||
                    !strcmp(argv[i], "--ctl")) && i + 3 < argc) {
            HANDLE *h = argv[i][2] == 'n' ? net : argv[i][2] == 's' ? store : argv[i][2] == 'g' ? gpu : ctl;
            for (int k = 0; k < 3; k++) h[k] = spawn_handle_from_arg(argv[++i]);
        } else if (!strcmp(argv[i], "--size") && i + 2 < argc) {
            g_width = (uint32_t)atoi(argv[++i]);
            g_height = (uint32_t)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--tab") && i + 1 < argc) {
            g_tab = (uint32_t)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--url") && i + 1 < argc) {
            url_hex = argv[++i];
        } else if (!strcmp(argv[i], "--spare")) {
            spare = true;
        }
    }
    if (!sec || !net[0] || !gpu[0] || !url_hex || g_width == 0 || g_height == 0 ||
        g_width > SURFACE_MAX_W || g_height > SURFACE_MAX_H) {
        fprintf(stderr, "cb_tab: bad arguments\n");
        return 1;
    }
    if (!chan_attach(&g_chan, sec, e0, e1, 1)) { fprintf(stderr, "cb_tab: no channel\n"); return 1; }
    g_have_ctl = ctl[0] && chan_attach(&g_ctl, ctl[0], ctl[1], ctl[2], 1);
    if (!gpu_client_attach(gpu[0], gpu[1], gpu[2])) { fprintf(stderr, "cb_tab: no GPU channel\n"); return 1; }
    image_cache_set_reader(tab_read_image);   /* (pixels of the images the GPU draws, read back on this thread) */
    canvas2d_set_flusher(gpu_client_send_canvas);   /* (what canvases draw: to the GPU process) */
    if (!chan_attach(&g_net, net[0], net[1], net[2], 0)) { fprintf(stderr, "cb_tab: no network channel\n"); return 1; }
    g_have_store = store[0] && chan_attach(&g_store, store[0], store[1], store[2], 0);
    InitializeCriticalSection(&g_net_send);
    InitializeCriticalSection(&g_net_lock);
    InitializeConditionVariable(&g_net_cv);
    CloseHandle(CreateThread(NULL, 0, net_receiver, NULL, 0, NULL));
    /* No network or files of our own. */
    http_set_remote(&g_remote);
    InitializeCriticalSection(&g_ws_lock);
    http_set_ws_remote(&g_ws_remote);
    image_cache_allow_local_files(false);
    const char *url = unhex(url_hex);
    {
        char scheme[8], host[SITE_HOST_MAX + 1];
        if (!site_url_host((const uint8_t *)url, (uint32_t)strlen(url), scheme, sizeof(scheme), host, sizeof(host)) ||
            !site_of(scheme, host, g_site))
            g_site[0] = 0;
    }
    if (g_have_store && g_site[0]) storage_set_backend(&g_storage);
    if (!spare) local_storage_prefetch(url);
    if (!spare) nav_origin(0.0);
    if (g_have_store && g_site[0]) code_cache_set_store(&g_code_cache);
    if (g_have_ctl && g_site[0]) webgpu_bridge_set(&g_webgpu_bridge);
    fprintf(stderr, "[tab %u] %s (%ux%u)\n", g_tab, url, g_width, g_height);
    memory_report("at start");
    /* (the document's connections opened while the engine starts: TN_PRECONNECT) */
    if (!strncmp(url, "https://", 8) && strlen(url) < PROTO_URL_MAX) {
        EnterCriticalSection(&g_net_send);
        if (!g_net_broken) big_send(&g_net, TN_PRECONNECT, url, (uint32_t)strlen(url) + 1, NULL, 0, NULL, 0, 30000);
        LeaveCriticalSection(&g_net_send);
    }

    /* (the system's fonts indexed meanwhile: they open every file in the
     * Fonts folder, which needs nothing of the engine the main thread sets
     * up; page_engine_load_fonts then finds them done, or waits for them) */
    {
        extern void font_registry_init(void);
        HANDLE fh = CreateThread(NULL, 0, font_index_thread, (void *)font_registry_init, 0, NULL);
        if (fh) CloseHandle(fh);
        /* (and ICU's date data, browser/icu_api.c) */
        extern void icu_prewarm(void);
        HANDLE ih = CreateThread(NULL, 0, font_index_thread, (void *)icu_prewarm, 0, NULL);
        if (ih) CloseHandle(ih);
    }
    /* (the document itself requested now, its answer kept for the load: page_engine.c) */
    if (!spare) { page_early_idle = early_idle; page_prefetch_document(url); }
    send_state(TAB_LOADING);
    /* (CYBER_SAMPLE: this load's main thread; needs CYBER_NO_SANDBOX to write it) */
    cyber_sampler_start();
    /* No platform_init: it only starts Winsock, which the sandbox refuses. */
    if (!page_engine_init(NULL)) {
        send_state(TAB_LOAD_FAILED);
        return 1;
    }
    page_engine_load_fonts();
    /* (images arriving later lay out again; CYBER_FRAME_IMAGE_WAIT=1, for
     * reftests: a frame waits for its images, as cb_harness's do, so the one
     * a page says it is ready after has them) */
    page_set_frame_image_wait(getenv("CYBER_FRAME_IMAGE_WAIT") != NULL);
    { extern bool g_io_per_frame; g_io_per_frame = !(getenv("CYBER_IO_PER_FRAME") && getenv("CYBER_IO_PER_FRAME")[0] == '0'); }   /* (intersection observers once a frame, misc_api.c) */
    { extern bool (*g_video_sink)(ImageCache *, const char *, int, int, const uint8_t *); g_video_sink = gpu_client_video_frame; }
    { extern AudioRing *(*g_audio_ring)(void); g_audio_ring = gpu_client_audio_ring; }
    { extern bool (*g_webgpu_canvas_sink)(ImageCache *, int, int, int, const uint8_t *); g_webgpu_canvas_sink = canvas_sink; }
    { extern void (*g_preload_canvas_hook)(void); g_preload_canvas_hook = webgpu_prewarm; }
    { extern bool (*g_video_sink_yuv)(ImageCache *, const char *, const struct MediaYuv *); g_video_sink_yuv = gpu_client_video_frame_yuv; }   /* (playing videos' frames from a thread, media_source_api.c) */
    /* (a browser's tab, not a test run's: CYBER_NO_ANIM_THROTTLE=1 keeps every animation frame) */
    page_set_anim_throttle(!page_clock_virtual() && !getenv("CYBER_REFTEST_HOOKS") && !getenv("CYBER_NO_ANIM_THROTTLE"));
    g_fixed_layers = !page_clock_virtual() && !getenv("CYBER_REFTEST_HOOKS") && !getenv("CYBER_NO_FIXED_LAYER");
    g_comp_layers = !page_clock_virtual() && !getenv("CYBER_REFTEST_HOOKS") && !getenv("CYBER_NO_COMP_ANIMS");
    display_list_set_sticky_layers(g_comp_layers && g_fixed_layers && !getenv("CYBER_NO_STICKY_LAYERS"));
    page_set_comp_anims(g_comp_layers);
    memory_report("engine ready");
    bool reused = false;
    sampler_start();
    if (spare) {
        /* A spare (UC_OPEN_SPARE): ready for its site's next page, which the
         * UI sends when one of its tabs goes there (the URL it started on
         * only names the site).  That page is this engine's first: no
         * reset, nothing to tear down. */
        trace("spare ready", 0);
        /* (the realms of the frames its page will make, made now, while nothing waits on it: Google Docs makes five,
         * ~27 ms each, one before its load event.  CYBER_SPARE_IDLE_REALMS=0: made while the page loads, as before) */
        {
            const char *e_ = getenv("CYBER_SPARE_IDLE_REALMS");
            if (!(e_ && e_[0] == 0x30)) {
                extern void frame_spare_realms_warm(void);
                for (int i = 0; i < 8; i++) { drain(); if (g_next_url[0]) break; frame_spare_realms_warm(); }
            }
        }
        for (;;) {
            drain();
            if (g_next_url[0]) break;
            wait_input(INFINITE);   /* (the coordinator ends it when the UI has no use for it) */
        }
        static char first_url[PROTO_URL_MAX + 1];
        memcpy(first_url, g_next_url, sizeof(first_url));
        g_next_url[0] = 0;
        url = first_url;
        g_start_tick = load_ms();
        nav_origin(g_next_nav_ms);
        /* (its document fetched on a thread of its own, as a new process's is: its bytes read as they come while
         * scripts run, and Navigation Timing's response times its own.  CYBER_SPARE_EARLY_DOC=0: on the main thread) */
        {
            extern bool page_has_navigation_post(void);
            const char *e_ = getenv("CYBER_SPARE_EARLY_DOC");
            if (!(e_ && e_[0] == 0x30) && !page_has_navigation_post()) { page_early_idle = early_idle; page_prefetch_document(url); }
        }
        local_storage_prefetch(url);
        fprintf(stderr, "[tab %u] %s, in a spare process\n", g_tab, url);
        /* (the connections opened as it started may have closed while it waited) */
        if (!strncmp(url, "https://", 8) && strlen(url) < PROTO_URL_MAX) {
            EnterCriticalSection(&g_net_send);
            if (!g_net_broken) big_send(&g_net, TN_PRECONNECT, url, (uint32_t)strlen(url) + 1, NULL, 0, NULL, 0, 30000);
            LeaveCriticalSection(&g_net_send);
        }
        send_state(TAB_LOADING);
    }
    if (!strcmp(url, PROTO_UI_PAGE_URL) && !g_site[0]) {
        extern void page_set_builtin_page(const char *html);
        g_ui_page = true;
        /* (CYBER_UI_PAGE_FILE: the page from a file, to try changes to it without a build; with
         * CYBER_NO_SANDBOX=1, the tab being let read it) */
        const char *uf_ = getenv("CYBER_UI_PAGE_FILE");
        char *ub_ = NULL;
        FILE *fp_ = uf_ ? fopen(uf_, "rb") : NULL;
        if (fp_) {
            fseek(fp_, 0, SEEK_END);
            long n_ = ftell(fp_);
            fseek(fp_, 0, SEEK_SET);
            ub_ = n_ > 0 ? malloc((size_t)n_ + 1) : NULL;
            if (ub_) { ub_[fread(ub_, 1, (size_t)n_, fp_)] = 0; }
            fclose(fp_);
        }
        page_set_builtin_page(ub_ ? ub_ : UI_PAGE_HTML);
        url = "about:blank";
        fprintf(stderr, "[tab %u] the window's UI\n", g_tab);
    }
load:
    if (reused) fprintf(stderr, "[tab %u] %s, in the same process\n", g_tab, url);
    page_prepare(url);
    page_set_viewport((int)g_width, (int)g_height);
    JSContextHandle ctx = page_engine_context();
    JS_Eval(ctx, INPUT_JS, sizeof(INPUT_JS) - 1, "<tab-input>", JS_EVAL_TYPE_GLOBAL);
    if (getenv("CYBER_REFTEST_HOOKS"))
        JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberFramePending",
                                  JS_NewCFunction(ctx, js_frame_pending, "__cyberFramePending", 0), JS_PROP_CONFIGURABLE);
    if (g_ui_page)
        JS_DefinePropertyValueStr(ctx, JS_GetGlobalObject(ctx), "__cyberUi", JS_NewCFunction(ctx, js_ui_cmd, "__cyberUi", 1),
                                  JS_PROP_CONFIGURABLE);
    bool blank = strcmp(url, "about:blank") == 0 && !g_ui_page;
    g_main_thread = GetCurrentThreadId();
    page_set_load_progress(load_progress);
    g_loading = true;
    trace("load start", 0);
    bool loaded = blank || page_load();
    trace("load done", loaded);
    g_loading = false;
    page_set_load_progress(NULL);
    if (blank) {
        page_request_layout();
    } else if (!loaded && g_elsewhere[0]) {
        /* Another site's document (SANDBOX_DESIGN.md P10): not ours to run.
         * The UI navigates there, which ends this process. */
        fprintf(stderr, "[tab %u] the document is at %s, another site's: navigating there\n", g_tab, g_elsewhere);
        static uint8_t msg[sizeof(TuNavigate) + PROTO_URL_MAX];
        TuNavigate nav = { 0 };
        size_t n = strlen(g_elsewhere);
        memcpy(msg, &nav, sizeof(nav));
        memcpy(msg + sizeof(nav), g_elsewhere, n);
        chan_send(&g_chan, TU_NAVIGATE, msg, (uint32_t)(sizeof(nav) + n), 1000);
        for (;;) { drain(); if (g_next_url[0]) goto next; wait_input(INFINITE); }
    } else if (!loaded) {
        send_state(TAB_LOAD_FAILED);
        snprintf(g_title, sizeof(g_title), "Failed to load");
        chan_send(&g_chan, TU_TITLE, g_title, (uint32_t)strlen(g_title), 1000);
        for (;;) { drain(); if (g_next_url[0]) goto next; wait_input(INFINITE); }
    }
    send_state(TAB_LOADED);

    bool reported = false, settled = false;
    unsigned long long loaded_at = load_ms();
    /* (the load event's end, as performance.timing's loadEventEnd: not the due work page_load ran after it) */
    { extern unsigned long long page_load_end_tick(void); unsigned long long le = page_load_end_tick();
      if (!blank && le && le >= g_start_tick && le <= loaded_at) loaded_at = le; }
    /* When the page's content last changed (a rebuilt frame; a playing
     * video's new image is not one): logged once it has not for 3 s, as the
     * time the load visibly settled. */
    unsigned long long content_at = loaded_at;
    unsigned rebuilds = 0;
    double content_cpu = 0;
    /* A watch page has loaded when its video starts playing: its first
     * frame shown (logged once). */
    bool video_started = false;
    double cpu_t, cpu_p;
    cpu_ms(&cpu_t, &cpu_p);
    unsigned frames;
    double frames_wall, frames_cpu;
    page_frame_stats(&frames, &frames_wall, &frames_cpu);
    /* (CYBER_SAMPLE_ALL: on past it, over every page this process loads, to CYBER_SAMPLE_MAX_MS) */
    if (!getenv("CYBER_SAMPLE_ALL")) cyber_sampler_stop();
    { extern void gc_load_done(void); gc_load_done(); }
    fprintf(stderr, "[tab %u] load event at %llu ms (cpu: main thread %.0f ms, process %.0f ms; "
            "%u frames built, %.0f ms, %.0f ms cpu)\n",
            g_tab, loaded_at - g_start_tick, cpu_t, cpu_p, frames, frames_wall, frames_cpu);
    { extern double page_load_trace_clock(void); double c_ = page_load_trace_clock();
      if (c_ > 0.0) fprintf(stderr, "[load-trace] %.1f load event (navigation at %.1f)\n", c_, c_ - (double)(loaded_at - g_start_tick)); }
    { extern void cyber_pgo_dump_load(void); cyber_pgo_dump_load(); }
    memory_report("at the load event");
    {
        DomFetchStats fs;
        dom_fetch_stats(&fs);
        fprintf(stderr, "[tab %u] script fetches: %llu prefetched, %llu waited for (%.0f ms), %llu fetched inline; "
                "main thread waited %llu ms on the network\n", g_tab,
                (unsigned long long)fs.queued, (unsigned long long)fs.waits, fs.wait_ms, (unsigned long long)fs.sync_fetches,
                g_net_idle_ms);
    }
    for (;;) {
        bool input = drain();
        if (g_next_url[0]) goto next;
        /* Animation frame callbacks run when a frame can follow them: not
         * while one is with the GPU process (nor while hidden), as a
         * browser's run when its compositor asks for the next frame.  So
         * what a page did before one is in the frame drawn after it.
         * One ahead, as Chrome's main thread runs the next frame while the
         * compositor draws the last: callbacks run while a frame is with the
         * GPU process, and wait only when the one they made waits too
         * (g_need_paint).  CYBER_RAF_PIPELINE=0: none while one is in flight. */
        static int pipe_ = -1;
        if (pipe_ < 0) { const char *e = getenv("CYBER_RAF_PIPELINE"); pipe_ = !(e && e[0] == '0'); }
        timer_set_raf_paused(g_hidden || (g_in_flight && (!pipe_ || g_need_paint)));
        PageTurn t;
        page_turn(true, false, (int)g_width, (int)g_height, &t);
        if (t.new_frame) trace("turn built", 0);
        if (t.new_frame) {
            content_at = load_ms();
            cpu_ms(&content_cpu, &cpu_p);
            rebuilds++;
            g_content_height = frame_extent(&page_frame()->dl);
            clamp_scroll();
            g_need_paint = true;
            send_title();
            send_scroll_boxes();
        }
        /* The page's scroll: what a script set, as far as the content goes. */
        if (!g_hidden) {
            uint32_t page_y = page_viewport_scroll();
            if (page_y != g_scroll) {
                g_scroll = page_y;
                clamp_scroll();
                page_viewport_scroll_to(g_scroll);
                g_need_paint = true;
            }
        }
        /* A playing video's new frame: the same display list, its image anew. */
        bool video = !g_hidden && page_refresh_videos();
        if (video) g_need_paint = true;
        if (video && !video_started) {
            cpu_ms(&cpu_t, &cpu_p);
            fprintf(stderr, "[tab %u] video playing at %llu ms (cpu: main thread %.0f ms, process %.0f ms)\n",
                    g_tab, load_ms() - g_start_tick, cpu_t, cpu_p);
            video_started = true;
        }
        bool virtual_time = page_clock_virtual();
        /* (WebSocket events the receiver queued: to the page's sockets, platform_api.js __cyberWsDeliver) */
        if (InterlockedExchange(&g_ws_arrived, 0)) {
            JSContextHandle wctx = page_engine_context();
            if (SAFE_VALID(wctx)) {
                GCValue gl = JS_GetGlobalObject(wctx);
                GCValue fn = JS_GetPropertyStr(wctx, gl, "__cyberWsDeliver");
                if (JS_IsFunction(wctx, fn)) {
                    GCValue r = JS_Call(wctx, fn, gl, 0, NULL);
                    if (JS_IsException(r)) JS_GetException(wctx);
                    { extern void timer_microtask_checkpoint(JSContextHandle ctx); timer_microtask_checkpoint(wctx); }
                }
            }
        }
        if (g_need_paint && !g_in_flight && !g_hidden) paint();
        if (!settled && load_ms() - content_at > 3000) {
            page_frame_stats(&frames, &frames_wall, &frames_cpu);
            fprintf(stderr, "[tab %u] content settled at %llu ms (%u rebuilt frames after the load event; "
                    "%u frames built in all, %.0f ms, %.0f ms cpu; main thread cpu by then %.0f ms)\n",
                    g_tab, content_at - g_start_tick, rebuilds, frames, frames_wall, frames_cpu, content_cpu);
            settled = true;
            sampler_report(url);   /* (a page loaded in a process of its own reports here: no next page) */
        }
        /* The function bodies compiled ahead and not called by now: dropped,
         * 2 s after the load event and every 10 s after (CYBER_LQ_TRIM=0: kept), never within 3 s of input
         * or a same-document navigation (a YouTube playlist click's work ran beside a trim's ~10-30 ms of frees;
         * CYBER_LQ_TRIM_INPUT=0: any time) */
        {
            static unsigned long long next_trim;
            static int trim_on = -1, trim_input = -1;
            if (trim_on < 0) { const char *e = cyber_getenv("CYBER_LQ_TRIM"); trim_on = !(e && e[0] == '0'); }
            if (trim_input < 0) { const char *e = cyber_getenv("CYBER_LQ_TRIM_INPUT"); trim_input = !(e && e[0] == '0'); }
            extern unsigned long long page_ms_since_input(void), page_ms_since_nav(void);
            unsigned long long now_t = GetTickCount64();
            if (trim_on && now_t - loaded_at > 2000 && now_t >= next_trim &&
                (!trim_input || (page_ms_since_input() >= 3000 && page_ms_since_nav() >= 3000))) {
                extern int js_lazy_units_trim(void);
                int n = js_lazy_units_trim();
                heaps_release();
                if (n && cyber_getenv("CYBER_LOAD_TRACE"))
                    fprintf(stderr, "[tab %u] dropped %d unused precompiled function bodies and stale script stencils (%.1f ms)\n", g_tab, n,
                            (double)(GetTickCount64() - now_t));
                next_trim = now_t + 10000;
            }
        }
        {
            static bool reported8;
            if (!reported8 && GetTickCount64() - loaded_at > 8000) {
                reported8 = true;
                memory_report("8 s after load");
            }
        }
        if (!reported && GetTickCount64() - loaded_at > 3000) {
            memory_report("3 s after load");
            CodeCacheStats cs;
            code_cache_stats(&cs);
            if (cs.hits || cs.misses)
                fprintf(stderr, "[tab %u] bytecode cache: %d hits, %d misses, %d rejected, %d saved (reading %.0f ms)\n",
                        g_tab, cs.hits, cs.misses, cs.rejected, cs.saved, cs.read_ms + cs.hash_ms);
            reported = true;
        }
        save_local_storage();
        fflush(stdout);
        fflush(stderr);
        /* (CYBER_VIRTUAL_TIME: a frame with nothing else going on is an animation
         * running; its time needn't be waited for either) */
        /* (virtual time: a turn takes a moment, or a chain of 0 ms timers waiting
         * for time to pass never would see it) */
        if (virtual_time && t.had_timers) page_time_advance(1);
        static ULONGLONG waiting_since;
        /* Idle a while after the load, no input lately: a frame realm made again for the page's next frames */
        {
            extern bool frame_spare_realms_refill(void);
            extern unsigned long long page_load_end_tick(void);
            extern unsigned long long page_ms_since_input(void);
            static ULONGLONG last_try_;
            ULONGLONG nw_ = GetTickCount64();
            if (page_load_end_tick() && page_ms_since_input() >= 3000 && nw_ - last_try_ >= 200 && (last_try_ = nw_) &&
                !input && frame_spare_realms_refill())
                continue;
        }
        if (input || t.had_timers || t.had_images) { waiting_since = 0; continue; }
        if ((t.new_frame || page_needs_layout()) && !virtual_time) continue;
        /* Idle: a script this page compiled goes into the bytecode cache
         * (one a turn: each is a full compile).  Not while the user is at it: a big
         * one (Google Docs') takes the thread for 100-300 ms, a scroll's next frames
         * behind it; after a second and a half without input (CYBER_CC_QUIET_MS) */
        {
            extern unsigned long long page_ms_since_input(void);
            static long long quiet_ = -1;
            if (quiet_ < 0) { const char *e_ = getenv("CYBER_CC_QUIET_MS"); quiet_ = e_ ? atoll(e_) : 1500; }
            if (page_ms_since_input() >= (unsigned long long)quiet_ && code_cache_flush(page_engine_context(), 1)) continue;
        }
        /* Idle: sleep until input, the next timer, or (with a fetch or an
         * image in flight) a short while. */
        DWORD ms = 50;
        unsigned long long next = timer_next_due_ms(), now = page_time_ms();
        /* CYBER_VIRTUAL_TIME (a test run's): only a timer left to wait for, and
         * nothing it could overtake: its time comes now.  Timers, Date,
         * animations all go by the same clock, so the page sees the wait.
         * (A frame's worth at most: what a turn looks at by the clock, with no
         * timer behind it, observers say, gets its turns.) */
        if (virtual_time && !g_in_flight && !g_need_paint && page_virtual_time_idle() &&
            !image_cache_has_pending(page_image_cache()) && !page_video_playing()) {
            if (next != (unsigned long long)-1) {
                if (next > now) page_time_advance(next - now < 16 ? next - now : 16);
                continue;
            }
            if (t.new_frame || page_needs_layout()) {
                page_time_advance(16);
                continue;
            }
        }
        if (t.new_frame || page_needs_layout()) continue;
        if (next != (unsigned long long)-1) ms = next > now ? (DWORD)(next - now < 50 ? next - now : 50) : 0;
        if (js_quickjs_network_pending() > 0 || image_cache_has_pending(page_image_cache())) ms = ms < 5 ? ms : 5;
        if (page_video_playing()) ms = ms < 8 ? ms : 8;         /* (its next frame) */
        { extern bool media_video_frame_owed(void); if (media_video_frame_owed()) ms = ms < 8 ? ms : 8; }   /* (a paused seek's frame, decoding) */
        if (ms) {
            unsigned long long begun = page_clock_wait_begin();
            wait_input(ms);
            page_clock_wait_end(begun);
            /* (a virtual clock waits for what is out, but not for long: nothing has
             * come for seconds, so a time limit of the page's own can come sooner) */
            ULONGLONG real = GetTickCount64();
            if (!waiting_since) waiting_since = real;
            if (virtual_time && real - waiting_since > 3000) page_time_advance(250);
        }
    }

next:
    /* The next document (UT_NAVIGATE), in this process: what this one keeps
     * is saved, the engine made ready for another, and it loads. */
    save_local_storage();
    {
        static char next_url[PROTO_URL_MAX + 1];
        memcpy(next_url, g_next_url, sizeof(next_url));
        g_next_url[0] = 0;
        url = next_url;
    }
    sampler_report(url);
    page_engine_set_next_url(url);
    if (!page_engine_reset()) {
        send_state(TAB_LOAD_FAILED);
        return 1;
    }
    g_scroll = 0;
    g_content_height = 0;
    g_elsewhere[0] = 0;
    g_title[0] = 0;
    g_url_sent[0] = 0;
    g_start_tick = load_ms();
    nav_origin(g_next_nav_ms);
    reused = true;
    send_state(TAB_LOADING);
    goto load;
}
