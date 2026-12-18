#ifndef PROTO_H
#define PROTO_H

/* Messages between the processes of the multi-process browser (M1 of
 * SANDBOX_DESIGN.md): the coordinator, the UI, and tabs.  Every payload is
 * a fixed struct, sometimes followed by UTF-8 text (its length is the rest of
 * the message, not NUL-terminated).  Receivers check the length of each
 * message before using it. */

#include <stdint.h>

#define PROTO_URL_MAX 16384
#define PROTO_TITLE_MAX 512
/* The start URL the UI gives a window's UI tab (an opaque tab's process, which then shows the
 * built-in UI page as its about:blank).  The UI never starts another tab at it. */
#define PROTO_UI_PAGE_URL "about:cyberui"

/* ---- UI -> coordinator ------------------------------------------------- */
enum {
    UC_OPEN_TAB = 1,    /* UcOpenTab + URL: start a tab process */
    UC_CLOSE_TAB,       /* UcTab: end it */
    UC_QUIT,            /* (empty): end everything */
    UC_WEBGPU,          /* UcTab: that tab asks for a channel to its site's web-GPU process */
    UC_OPEN_SPARE,      /* UcOpenTab + URL: start a tab process for the URL's site that loads nothing yet: the
                         * UI's next same-site navigation goes to it (UT_NAVIGATE), its engine already set up */
};

typedef struct UcOpenTab {
    uint32_t tab;       /* the UI's id for it, unique for the session */
    uint32_t width, height;
} UcOpenTab;

typedef struct UcTab {
    uint32_t tab;
} UcTab;

/* ---- coordinator -> UI ------------------------------------------------- */
enum {
    CU_TAB_STARTED = 1, /* CuTabStarted: its channel, as handles in the UI */
    CU_TAB_EXITED,      /* CuTabExited */
    CU_TAB_FAILED,      /* UcTab: it could not be started */
    CU_GPU,             /* CuGpu: the UI's channel to the GPU process (again, if it restarted) */
};

typedef struct CuTabStarted {
    uint32_t tab;
    uint64_t chan_section, chan_ev0, chan_ev1;   /* HANDLE values, valid in the UI */
} CuTabStarted;

typedef struct CuGpu {
    uint64_t chan_section, chan_ev0, chan_ev1;   /* HANDLE values, valid in the UI */
} CuGpu;

typedef struct CuTabExited {
    uint32_t tab;
    uint32_t exit_code;
} CuTabExited;

/* The largest viewport: a tab's content is drawn by the GPU process (the
 * tab <-> GPU process messages below). */
#define SURFACE_MAX_W 2560
#define SURFACE_MAX_H 1600

/* ---- tab -> UI ---------------------------------------------------------- */
enum {
    TU_FRAME = 1,       /* TuFrame: frame `frame` went to the GPU process */
    TU_TITLE,           /* UTF-8 title */
    TU_NAVIGATE,        /* TuNavigate + URL: the user followed a link */
    TU_STATE,           /* TuState */
    TU_WANT_WEBGPU,     /* (empty): it needs its site's web-GPU process (passed on as UC_WEBGPU) */
    TU_SCROLL_BOXES,    /* TuScrollBoxes: where a wheel isn't the viewport's to move at once */
    TU_UI_CMD,          /* UTF-8 command from the browser's own UI page (PROTO_UI_PAGE_URL): heeded from a window's UI tab only */
    TU_OPEN_POPUP,      /* TuPopup + URL: window.open: a popup tab, its opener this one (key: the opener's name for it) */
    TU_POST,            /* TuPost + its strings: postMessage to popup `key` (0: to this one's opener) */
    TU_POPUP_CLOSE,     /* TuPopup: close popup `key` (0: this one, a popup closing itself) */
    TU_NAV_POST,        /* TuNavPost + its strings and body: the page submitted a form by POST, this tab goes there */
    TU_URL,             /* URL: the page's address now, changed without a new document (history.pushState, a fragment, a
                         * redirect it loaded through); the UI shows it if it is of the tab's site */
};

/* A navigation by a form's POST (TU_NAV_POST, then UT_NAV_POST to the process that loads it, just before its
 * UT_NAVIGATE): url_len bytes of URL, then the body's Content-Type, the submitting document's origin, the Referer
 * ("" none), then body_len bytes of body.  All of it under CHAN_MSG_MAX. */
typedef struct TuNavPost {
    uint32_t url_len, type_len, origin_len, ref_len, body_len;
} TuNavPost;

/* Popups in tab processes of their own: their openers name them by key
 * (1, 2, ...), the opener itself is key 0 to them; what they post goes
 * through the UI, which checks the sender's origin is of its site. */
typedef struct TuPopup {
    uint32_t key;
} TuPopup;

#define PROTO_POST_MAX 15000     /* (the strings of a post, all three: under CHAN_MSG_MAX) */
typedef struct TuPost {
    uint32_t key;               /* TU_POST: to whom; UT_POST: from whom */
    uint32_t target_len;        /* then target_len bytes: the target origin ("*" any) */
    uint32_t source_len;        /* then source_len bytes: the sender's origin; the rest the message, as JSON */
} TuPost;

#define PROTO_SCROLL_BOXES 16
typedef struct TuScrollBoxes {
    uint32_t n;                                 /* at most PROTO_SCROLL_BOXES */
    int32_t box[PROTO_SCROLL_BOXES][4];         /* x0, y0, x1, y1 in the page */
} TuScrollBoxes;

#define TU_FRAME_KEYS_SCROLL 1u     /* (flags) the keys that scroll scroll the viewport: nothing focused takes them */
typedef struct TuFrame {
    uint32_t frame, flags;
    uint32_t width, height;
    uint32_t scroll_y, content_height;
    uint32_t scroll_seq;        /* the last of the UI's scrolls it has (UtScroll.seq) */
} TuFrame;

typedef struct TuNavigate {
    uint32_t new_tab;   /* 0 here; 1 target=_blank: open in a new tab; 2 the link a right-click was on: its menu */
} TuNavigate;

enum { TAB_LOADING = 1, TAB_LOADED, TAB_LOAD_FAILED };
typedef struct TuState {
    uint32_t state;
} TuState;

/* ---- coordinator -> tab ------------------------------------------------- */
/* One way: the coordinator never reads from a tab. */
enum {
    CT_GPU = 1,         /* CtGpu: a new GPU process; draw on this channel from now on */
    CT_WEBGPU,          /* CtGpu: its channel to its site's web-GPU process (WebGL, WebGPU) */
    CT_WEBGPU_FAILED,   /* (empty): none can be had (no site, a blocked driver, ...), or the one given ended */
};

typedef struct CtGpu {
    uint64_t chan_section, chan_ev0, chan_ev1;   /* HANDLE values, valid in the tab */
} CtGpu;

/* ---- UI -> tab ---------------------------------------------------------- */
enum {
    UT_RESIZE = 1,      /* UtSize */
    UT_SCROLL,          /* UtScroll */
    UT_CLICK,           /* UtPoint */
    UT_VISIBLE,         /* UtVisible: whether the tab is shown (hidden tabs do not render) */
    UT_NAVIGATE,        /* URL: load it in this process, in place of the page (its own site only) */
    UT_MOUSE,           /* UtMouse: the mouse moved, or a button went down or up, over the content */
    UT_KEY,             /* UtKey: a key went down or up, or a character was typed */
    UT_UI_STATE,        /* UTF-8 JSON: the window's tabs and state, for the UI page's __cyberUiState */
    UT_OPENER,          /* (empty): this tab is a popup with an opener (sent before its first UT_NAVIGATE) */
    UT_POST,            /* TuPost + strings: a message from popup `key` (0: from this one's opener) */
    UT_POPUP_GONE,      /* TuPopup: popup `key` closed (or was never opened) */
    UT_NAV_POST,        /* TuNavPost + strings and body: the next UT_NAVIGATE to its URL is that POST */
};

enum { UT_MOUSE_MOVE = 0, UT_MOUSE_DOWN, UT_MOUSE_UP };
typedef struct UtMouse {
    uint32_t kind;      /* UT_MOUSE_* */
    int32_t x, y;       /* in the viewport */
    uint32_t button;    /* 0 left, 1 middle, 2 right */
    double t_ms;        /* (when the UI had it, its QueryPerformanceCounter in ms: moves the tab takes in a burst put back
                         * in the 60ths of a second they came in) */
} UtMouse;

enum { UT_KEY_DOWN = 0, UT_KEY_UP, UT_KEY_CHAR };
#define UT_KEY_NO_SCROLL 1u         /* (flags) the UI scrolls for this key: the page's default scroll not done */
typedef struct UtKey {
    uint32_t kind;      /* UT_KEY_* */
    uint32_t flags;
    char key[28];       /* the key's name (KeyboardEvent.key), or the character, UTF-8, NUL-terminated */
} UtKey;

typedef struct UtVisible {
    uint32_t visible;   /* 1 shown, 0 hidden */
} UtVisible;

typedef struct UtSize {
    uint32_t width, height;
} UtSize;

typedef struct UtScroll {
    int32_t dy;
    uint32_t seq;       /* the UI's count of scrolls to this tab: the GPU process gets the same (UG_SCROLL) */
    int32_t x, y;       /* the wheel's place in the viewport; x < 0: no place, the viewport's */
} UtScroll;

typedef struct UtPoint {
    int32_t x, y;       /* in the viewport */
} UtPoint;

/* ---- coordinator -> network process and storage service ------------------ */
/* Each server gets a control channel from the coordinator.  A grant hands it
 * the server end of a channel to a client, with the client's badge: the
 * coordinator's label for it, never the client's own word. */
#define PROTO_SITE_MAX 128          /* = SITE_MAX */

enum {
    CS_GRANT = 1,       /* CsGrant */
    CS_REVOKE,          /* CsRevoke: stop serving that client, close its channel */
    CS_QUIT,            /* (empty): save what is pending and exit */
};

enum {
    GRANT_TAB = 1,      /* a tab, badged with its site ("" = opaque) */
    GRANT_NET,          /* at the storage service or the loopback relay: the network process */
    GRANT_STORE,        /* at the network process: its channel to the storage service */
    GRANT_LOOP,         /* at the network process: its channel to the loopback relay */
    GRANT_UI,           /* at the GPU process: the UI's channel */
};

typedef struct CsGrant {
    uint32_t client;    /* the tab's id (0 for GRANT_NET and GRANT_STORE) */
    uint32_t kind;
    uint64_t chan_section, chan_ev0, chan_ev1;   /* HANDLE values in the server */
    char site[PROTO_SITE_MAX];
} CsGrant;

typedef struct CsRevoke {
    uint32_t client;
} CsRevoke;

/* ---- tab <-> network process (bigmsg.h messages) -------------------------- */
enum {
    TN_REQUEST = 1,     /* NetRequest + method, url, headers, initiator (each NUL-terminated) + body */
    TN_COOKIE_GET,      /* NetCookieGet + url: document.cookie */
    TN_COOKIE_SET,      /* url, NUL, cookie line: document.cookie = ... */
    NT_RESPONSE,        /* NetResponse + url + headers + error + body */
    NT_PART,            /* u32 id, u32 url length, url (where it came from, after redirects) + bytes: a
                         * navigation's body as it arrives, decoded, before its NT_RESPONSE (which
                         * still has it whole) */
    TN_WS_OPEN,         /* u32 id + url, protocols (comma-separated), origin (each NUL-terminated): a WebSocket */
    TN_WS_SEND,         /* u32 id, u32 opcode (1 text, 2 binary) + the bytes */
    TN_WS_CLOSE,        /* u32 id, i32 code (-1: none) + the reason's bytes */
    NT_WS_EVENT,        /* u32 id, u32 kind (NET_WS_*), i32 code, u32 clean + bytes (open: protocol NUL extensions; a message's;
                         * close: the reason) */
    TN_PRECONNECT,      /* url, NUL: the document the tab is about to ask for (connections opened ahead) */
};
enum { NET_WS_OPEN = 1, NET_WS_TEXT = 2, NET_WS_BINARY = 3, NET_WS_CLOSE = 4, NET_WS_ERROR = 5,
       NET_WS_SENT = 6 /* (code: the bytes of a message the server now has, of what send() gave) */ };

typedef struct NetRequest {
    uint32_t id;
    uint32_t method_len, url_len, headers_len;  /* each counts its NUL */
    uint32_t nheaders;
    uint32_t body_len;
    uint32_t mode;              /* HTTP_MODE_* (http_download.h): what it is for, the tab's word */
    uint32_t initiator_len;     /* the requesting document's origin, counting its NUL ("": the page's) */
} NetRequest;

typedef struct NetCookieGet {
    uint32_t id;
} NetCookieGet;

/* NetResponse.ok */
enum {
    NET_FAILED = 0,     /* error: why */
    NET_OK = 1,         /* url: where it ended, after redirects */
    NET_ELSEWHERE = 2,  /* the page's document is another site's (SANDBOX_DESIGN.md P10): url is where
                           it went, for the UI to navigate to in a tab of that site */
};

typedef struct NetResponse {
    uint32_t id;
    uint32_t ok;                /* NET_* */
    int32_t status;
    uint32_t headers_len, error_len, body_len;
    uint32_t url_len;           /* (no NUL) */
} NetResponse;

/* ---- clients <-> storage service (bigmsg.h messages) --------------------- */
/* A path is relative to the client's site folder (store_core.h); only the
 * network process names a site (for a site's cookies file). */
enum {
    TS_READ = 1,        /* StoreRequest + site + path */
    TS_WRITE,           /* StoreRequest + site + path + data: replace the file */
    TS_DELETE,          /* StoreRequest + site + path */
    ST_RESULT,          /* StoreResult + data (TS_READ) */
};

typedef struct StoreRequest {
    uint32_t id;
    uint32_t site_len, path_len, data_len;
} StoreRequest;

typedef struct StoreResult {
    uint32_t id;
    uint32_t ok;
    uint32_t data_len;
} StoreResult;

/* ---- network process <-> loopback relay (chan.h messages) ----------------- */
/* Connections to 127.0.0.1 and ::1 (loop_core.h).  Every message starts with
 * the connection's id, which the network process picks. */
#define LOOP_DATA_MAX 16380         /* bytes in one NL_DATA or LN_DATA: a channel message less the id */

enum { LOOP_V4 = 4, LOOP_V6 = 6 };  /* 127.0.0.1, ::1 */

enum {
    NL_CONNECT = 1,     /* NlConnect */
    NL_DATA,            /* id + 1..LOOP_DATA_MAX bytes; the next only after LN_SENT */
    NL_CREDIT,          /* NlCredit: it consumed that many bytes of LN_DATA */
    NL_CLOSE,           /* id */
    LN_CONNECTED,       /* LnConnected */
    LN_DATA,            /* id + 1..LOOP_DATA_MAX bytes */
    LN_SENT,            /* id: the last NL_DATA is written to the socket */
    LN_CLOSED,          /* id: the socket ended */
};

typedef struct NlConnect {
    uint32_t id;
    uint32_t family;    /* LOOP_V4 or LOOP_V6 */
    uint32_t port;
} NlConnect;

typedef struct NlCredit {
    uint32_t id;
    uint32_t bytes;
} NlCredit;

typedef struct LnConnected {
    uint32_t id;
    uint32_t ok;
} LnConnected;

/* ---- tab <-> GPU process (bigmsg.h messages, the tab's draw channel) ------- */
/* A tab sends what it draws as a display list (gpu_wire.h), and before it
 * the resources the list names that the GPU process doesn't have yet: bands
 * of its font slots' glyph atlases and decoded images.  Ids are the tab's
 * own: the GPU process keeps each tab's apart (gpu_decode.h). */
enum {
    TG_FRAME = 1,       /* GpuFrame + WireCmd[ncmds] + WireMask[nmasks] */
    TG_ATLAS,           /* TgAtlas + rows * width bytes: rows y0.. of a font slot's atlas */
    TG_IMAGE,           /* TgImage + width * height * 4 bytes (RGBA): an image, new or replaced */
    GT_FRAME_DONE,      /* GtFrameDone: drawn; the tab may send the next frame */
    TG_LAYER,           /* as TG_FRAME: just before the frame of its number, what in it stays put as the
                         * viewport scrolls (fixed boxes, sticky ones stuck), a viewport's size: shown over the
                         * frame's layer at the viewport's top, however far it is scrolled ahead (Chrome's
                         * composited fixed layers); none sent: the frame has none */
    TG_ANIM,            /* TgAnim + float[n][7]: an animation the compositor runs (above) */
    TG_ANIM_LIST,       /* as TG_FRAME: that animation's layer */
    TG_KEEP,            /* TgKeep: the frame's layers that are the last's (not sent again) */
    TG_DAMAGE,          /* TgDamage: just before the frame of its number, the part of its layer that differs
                         * from the last frame's (the same layer's place and size): only that drawn again */
    TG_IMAGE_DL,        /* TgImage + a TG_FRAME's bytes: an image, new or replaced, that the GPU process draws
                         * from that list (over transparency, width x height of it, its top left at 0, 0);
                         * the list may name the tab's other images, not this one */
    TG_IMAGE_FX,        /* TgImage + TgFx + TgFxOp[nops] + float[ntab]: an image, new or replaced, that the GPU
                         * process makes from the tab's images through a filter's primitives (below) */
    TG_IMAGE_VEC,       /* TgImage + TgVec + uint32_t[nlayers][2] + TgVecOp[nops] + float[ntab]: an image, new
                         * or replaced, that the GPU process draws from vector paths (an SVG's, below) */
    TG_READ,            /* TgRead: one of the tab's images' pixels, wanted back (GT_PIXELS) */
    GT_PIXELS,          /* GtPixels + width * height * 4 bytes (RGBA, straight): an image's pixels (TG_READ's
                         * request), width 0 when the GPU process has none of it */
    TG_CANVAS,          /* TgCanvas + TgCanOp[nops] + float[ntab] + uint8_t[nbytes]: canvases drawn (below) */
    TG_IMAGE_SHM,       /* TgImageShm: an image, new or replaced, its pixels in the channel's arena (below) */
    TG_REDRAW_IMAGE,    /* TgRedraw: draw again, from the last list, where it shows this image (a video's new frame) */
    TG_SLOTS,           /* TgSlotsOn: just before the frame of its number, which has slots (below) */
    TG_IMAGE_YUV,       /* TgImageYuv: a video's frame, new or replaced, its YUV planes in the channel's arena (below) */
};
/* Animations the tab drives (as HarmonyOS's render service takes property
 * changes of the nodes it keeps, not new display lists): the frame's list
 * marks what each slot's element paints, at rest (a WIRE_SLOT record before
 * a run of them); the tab's compositor thread writes every slot's place and
 * opacity into the table at the end of the draw channel's arena, a few
 * milliseconds apart, with no message; the GPU process reads it at each
 * vsync while the frame is shown and draws again only what moved.  One
 * message per frame (TG_SLOTS) says the frame has n of them. */
#include "../media/audio_out.h"
#define TG_SLOT_MAX 64
#define TG_ANIM_MAX 6                   /* (as below, with TG_ANIM) */
#define TG_SSLOT_MAX 8                  /* (scrollers the GPU process moves, below) */
#define TG_PROPS_BYTES (80u << 10)     /* (the table: the arena's last bytes, out of the images' use) */
typedef struct TgSlotsOn {
    uint32_t frame, n;
} TgSlotsOn;
/* (two banks, by the frame's number's parity: the next frame's written while
 * the GPU process still shows the last) */
typedef struct TgPropBank {
    volatile uint32_t seq;      /* odd while the tab writes it (a seqlock) */
    uint32_t frame;             /* the frame whose slots these are */
    uint32_t n;                 /* slots 1 .. n: m[k - 1] */
    uint32_t active;            /* 0: none will move again (until another frame) */
    float m[TG_SLOT_MAX][8];    /* the affine a b c d e f taking what was painted at rest to where it is now, in the page; opacity */
    /* (the compositor's layers, TG_ANIM ids 1 .. TG_ANIM_MAX, k - 1: the affine a b c d e f taking the
     * layer's pixels to the page where the tab has it now, its opacity, [7] 1 when written; the GPU
     * process draws each where this says, no clock of its own) */
    float anim[TG_ANIM_MAX][8];
    /* (a slot of an <svg>'s child, k - 1: its ops' move in the vector image's own pixels, dx dy, and
     * opacity, [3] 1 when written: the tab's sum of the element's move and its parent's matrix) */
    float vec[TG_SLOT_MAX][4];
    /* (scrollers the GPU process moves (display_list.h DlScrollSlots): slot ss_slot[j]'s commands are a
     * scroller's content, painted cut only far outside it; the process cuts them to ss_clip[j] (the page's
     * x0 y0 x1 y1) after moving them by the slot's translation) */
    uint32_t nss;
    uint32_t ss_slot[TG_SSLOT_MAX];
    float ss_clip[TG_SSLOT_MAX][4];
    /* (the wheel's steps over them, UgScroll.anim 2, that the tab has not taken yet move ss_latch's (j + 1; 0
     * none) here at once, its translation y kept in ss_lim[j]: the tab's main thread may be busy for a while.
     * ss_seq: the last UtScroll the tab took; later ones are the process's to show until it takes them) */
    uint32_t ss_seq, ss_latch;
    float ss_lim[TG_SSLOT_MAX][2];
} TgPropBank;
typedef struct TgProps {
    TgPropBank bank[2];
    volatile double show_at;    /* the GPU process's: when what it draws at its next read shows, ms on the performance counter */
    volatile uint32_t shown;    /* the GPU process's: the frame it shows */
    /* (the GPU process's, at each vsync it paces to: when it reads the table next and when what it draws
     * then shows, ms on the performance counter; the tab's compositor thread writes just before read_at,
     * for read_show, as Chrome's renderer compositor draws at the display compositor's BeginFrame) */
    volatile double read_at, read_show;
    volatile double period;     /* the GPU process's: the display's refresh, ms (0: not known); the page's frames are paced to it */
    AudioRing audio;            /* (the tab's sound, which the GPU process plays: media/audio_out.h) */
} TgProps;
_Static_assert(sizeof(TgProps) <= TG_PROPS_BYTES, "the props table fits its arena bytes");
typedef struct TgRedraw {
    uint32_t id;
} TgRedraw;
/* (TG_IMAGE_SHM: as TG_IMAGE, but width * height * 4 bytes of RGBA at
 * offset `at` of the draw channel's transfer arena (chan_arena), not in the
 * message; once the GPU process has taken them it sets the arena's consumed
 * mark to `end`, the tab's allocation counter past them, SANDBOX_DESIGN.md
 * 4.2 and 5.2) */
typedef struct TgImageShm {
    uint32_t id, width, height, at;
    uint64_t end;
    uint32_t flags, pad;        /* TG_SHM_OPAQUE: every pixel's alpha 255 (a video's frame) */
} TgImageShm;
#define TG_SHM_OPAQUE 1u
/* (TG_REDRAW_IMAGE follows: an image the last list draws, its next frame the size of the last (a WebGPU or WebGL
 * canvas's present), put in its texture as it is, not made anew with the window drawn whole) */
#define TG_SHM_REDRAWN 2u
/* (TG_IMAGE_YUV: a video's frame as it was decoded, 8-bit 4:2:0: its Y plane width x height bytes at off[0], its U
 * and V (width + 1) / 2 x (height + 1) / 2 at off[1], off[2], each row stride[p] bytes after the one before; with
 * pool 0 the offsets from `at` of the arena, else from the start of the channel's frame pool (chan_pool), of which
 * the tab has committed the first `pool` bytes (the decoder wrote the frame there: nothing copied).  The GPU
 * process makes it RGB, every pixel opaque, by the matrix m (r = m[0..3] . (y, u, v, 1), g = m[4..7], b = m[8..11],
 * the samples 0..1) into the image's texture; the arena's mark then `end`, as TG_IMAGE_SHM (a pool frame's: the
 * end of a few bytes taken from the arena for it, the tab's sign that the GPU is done with the frame) */
typedef struct TgImageYuv {
    uint32_t id, width, height, at;
    uint64_t end;
    uint32_t off[3], pool;
    uint32_t stride[3], pad;
    float m[12];
} TgImageYuv;
typedef struct TgRead {
    uint32_t req, id;
} TgRead;
typedef struct GtPixels {
    uint32_t req, id, width, height;
} GtPixels;

/* 2D canvases (HTML 4.12.5.1) drawn by the GPU process (TG_CANVAS): TgCanvas,
 * then TgCanOp[nops], float[ntab], uint8_t[nbytes].  What a canvas's script
 * draws, in order, as browser/canvas2d.c records it: each op on a target, a
 * bitmap the GPU process keeps (straight RGBA, as canvas2d.c's bitmaps
 * were).  A target below TG_CAN_PRIVATE is one of the tab's images (a
 * canvas the page shows, drawn and read back as any image); above it, one
 * the tab's canvases use alone (a layer, a clip's coverage).  Clips are
 * targets too, their coverage in alpha. */
enum {
    TG_CAN_RESET,       /* target made (again) w x h, transparent (opaque: black, its alpha kept 255) */
    TG_CAN_FREE,        /* target dropped */
    TG_CAN_FILL,        /* the path's coverage in the paint, then the filter, shadow and operator (canvas2d.c's
                         * c2d_finish): segments seg_off.. (x0 y0 x1 y1 each), or glyph groups grp_off.. (each a
                         * segment start and count, then the glyph's box x0 y0 x1 y1 in the target, outside which it
                         * covers nothing; covered apart and together over each other) */
    TG_CAN_CLIP,        /* target out (a clip): clip's coverage (or all) times the path's, rounded to 255ths */
    TG_CAN_CLEAR,       /* the path's coverage cleared from target, inside clip */
    TG_CAN_PUT,         /* bytes byte_off.. (iw x ih straight RGBA) at (dx, dy): its part x0 y0 x1 y1 written as is */
    TG_CAN_COPY,        /* target made sw x sh, src's (sx, sy) part copied in (c2d_store's rounding) */
    TG_CAN_LAYER_END,   /* layer src (and its twin) composited onto target: filter, alpha, shadow, operator */
    TG_CAN_NOPS
};
#define TG_CAN_PRIVATE 16384u       /* (targets from here: the tab's canvases' own) */
#define TG_CAN_MAX_TARGETS 65536u
#define TG_CAN_NONE 0xffffffffu
#define TG_CAN_MAX_OPS 65536u
#define TG_CAN_MAX_TAB (16u << 20)
#define TG_CAN_MAX_BYTES (64u << 20)
/* flags */
#define TG_CAN_OPAQUE 1u            /* (RESET: an opaque canvas's bitmap) */
#define TG_CAN_SMOOTH 2u            /* (an image paint: bilinear) */
#define TG_CAN_REPX 4u
#define TG_CAN_REPY 8u
#define TG_CAN_CLAMP 16u            /* (an image paint: samples kept in its source rectangle) */
#define TG_CAN_EVENODD 32u
#define TG_CAN_PART_SHADOW 64u      /* (FILL: the shadow alone) */
#define TG_CAN_PART_SHAPE 128u      /* (FILL: the shape alone) */
#define TG_CAN_OWN_FILTER 256u      /* (LAYER_END: the filter given to beginLayer: the alpha after it) */
#define TG_CAN_DISCARD 512u         /* (LAYER_END: never drawn) */
#define TG_CAN_TWIN 1024u           /* (LAYER_END: src2 its twin, the shadow's source moved) */
typedef struct TgCanvas {
    uint32_t nops, ntab, nbytes, pad;
} TgCanvas;
typedef struct TgCanOp {
    uint32_t op, target, clip, flags;
    uint32_t seg_off, seg_n, grp_off, grp_n;
    uint32_t paint, src, stop_off, stop_n;      /* paint: 0 color, 1 linear, 2 radial, 3 conic, 4 image, 5 none */
    uint32_t filt_off, filt_n, byte_off, byte_n;
    uint32_t out, src2, w, h;                   /* (RESET: w h; COPY: the size made; PUT: iw ih; CLIP: out) */
    int32_t box[4];                             /* x0 y0 x1 y1: the coverage's box in the target (PUT: x0 y0 x1 y1 of the data) */
    float col[4];                               /* paint 0: premultiplied */
    float inv[6];                               /* the target's pixels to the paint's space */
    float g[6];                                 /* gradient geometry (canvas2d.c's) */
    float cl[4];                                /* image paint: the source rectangle */
    float alpha, op_, nown, pad2;               /* global alpha, the operator (canvas2d.c's OP_*), LAYER_END's own filter's length */
    float sh[7];                                /* shadow r g b (0..255) a (0..1) dx dy blur */
    float ox, oy;                               /* the paint's origin offset (canvas2d.c's ox, oy) */
    float dx, dy, sx, sy;                       /* PUT: dx dy; COPY: sx sy; LAYER_END: mx my */
    float pad3[3];
} TgCanOp;

/* A filter (Filter Effects 1) the GPU process runs (TG_IMAGE_FX): ops, each
 * one pass (or two) over an image of the target's size, from the source
 * image (what the filtered element painted, one the GPU drew), from earlier
 * ops' results, or from the tab's other images; the last op's result is the
 * image, its colors premultiplied, in sRGB.  Inputs: */
enum {
    TG_FX_IN_SOURCE = 0,        /* the source, its pixels at the same places */
    TG_FX_IN_SOURCE_ALPHA = 1,  /* its alpha alone */
    TG_FX_IN_NONE = 2,          /* transparent black */
    TG_FX_IN_RESULT = 16,       /* + k: op k's result (k before this op) */
    TG_FX_IN_IMAGE = 0x80000000u /* | id: one of the tab's images (not this one) */
};
/* The ops (the parameters p[] each takes, in the target's pixels): */
enum {
    TG_FX_COPY,         /* in1 */
    TG_FX_FLOOD,        /* p0..p3: the color, premultiplied */
    TG_FX_OFFSET,       /* p0, p1: dx, dy (whole pixels) */
    TG_FX_BLUR,         /* p0, p1: standard deviations x, y (two passes) */
    TG_FX_MATRIX,       /* p0..p19: a color matrix on the unpremultiplied colors */
    TG_FX_TRANSFER,     /* the table: 4 x 1024 values, R G B A, from tab_off */
    TG_FX_BLEND,        /* p0: the mode (0 normal .. 15 luminosity); in1 over in2 */
    TG_FX_COMPOSITE,    /* p0: the operator (0 over, 1 in, 2 out, 3 atop, 4 xor, 5 lighter, 6 arithmetic), p1..p4: k1..k4 */
    TG_FX_OVER,         /* in1 over in2 (a merge's nodes) */
    TG_FX_MORPH,        /* p0, p1: radii x, y (whole pixels), p2: 1 dilate (two passes) */
    TG_FX_TILE,         /* p0..p3: the tile x, y, w, h (in1's subregion) */
    TG_FX_DISPLACE,     /* p0, p1: scale x, y; p2, p3: the channels for x, y (0 R .. 3 A); in2 the map */
    TG_FX_CONVOLVE,     /* p0..p11: order x, y, target x, y, divisor, bias, edge mode, preserve alpha, edges x0 y0 x1 y1; the kernel from tab_off */
    TG_FX_TURBULENCE,   /* p0..p10: frequency x, y, octaves, fractal, stitch, tile x y w h, origin x y; the lattice from tab_off */
    TG_FX_LIGHTING,     /* p0..p22 (svg_filter.c lighting's numbers) */
    TG_FX_IMAGE,        /* in1 an image: p0..p3 where it goes x, y, w, h */
    TG_FX_GRADIENT,     /* a CSS gradient (display_list.c grad_raster's): p0 kind (0 linear, 1 radial, 2 conic),
                         * p1 repeating, p2 stops n, p3 a table of the color method's, p4 its steps, p5 p6 the
                         * center, p7 p8 the direction, p9 the line's length, p10 p11 radii, p12 conic's from;
                         * the table: n stops (position, color premultiplied), then (n - 1) x (steps + 1) colors */
    TG_FX_NOPS
};
#define TG_FX_MAX_OPS 64
#define TG_FX_MAX_TAB (1u << 20)
#define TG_FX_PARAMS 52
typedef struct TgFx {
    uint32_t source;            /* an image the tab has (not the one made) */
    uint32_t nops, ntab;
    uint32_t flags;             /* TG_FX_STRAIGHT: the image's colors kept unpremultiplied (as a decoded image's) */
} TgFx;
#define TG_FX_STRAIGHT 1u
#define TG_FX_TIES_UP 2u        /* (and straight colors' ties rounded up, as a color method's gradient's are) */
typedef struct TgFxOp {
    uint32_t op, in1, in2;
    uint32_t lin;               /* 1: in linearRGB (its inputs taken to it, its result in it) */
    uint32_t tab_off, tab_n;    /* its part of the table */
    uint32_t pad[2];
    float sub[4];               /* its subregion, x0 y0 x1 y1: transparent past it */
    float p[TG_FX_PARAMS];
} TgFxOp;

/* Vector drawing (TG_IMAGE_VEC): what an SVG painted, recorded (svg_render.c
 * over plutovg's canvas) as fills of paths, each its outline as line
 * segments in a layer's pixels.  Layers are images of their own sizes (the
 * list after TgVec), all transparent at first; layer 0 is the image made.
 * Clips are coverage masks, each over a layer's area, made by TG_VEC_CLIP. */
enum {
    TG_VEC_FILL,        /* the path (segments seg_off.. in the table, 4 floats each: x0 y0 x1 y1), its
                         * fill rule, in the paint, over layer `layer`, inside clip `clip` */
    TG_VEC_CLIP,        /* clip `out`: clip `clip` (or all of layer `layer`) and the path's coverage */
    TG_VEC_NOPS
};
enum {
    TG_VEC_SOLID,       /* p0..p3: the color, premultiplied */
    TG_VEC_LINEAR,      /* p0..p5: the device to gradient matrix (a b c d e f), p6 dx, p7 dy, p8 off, p9 l;
                         * the color table: 1024 premultiplied A R G B words from src (as float bits) */
    TG_VEC_RADIAL,      /* p0..p5 the matrix, p6 dx, p7 dy, p8 dr, p9 sqrfr, p10 a, p11 fx, p12 fy, p13 fr */
    TG_VEC_TEXTURE      /* src a layer (TG_VEC_SRC_LAYER | k, drawn before) or an image of the tab's; p0..p5
                         * the device to texture matrix, p6 the opacity (of 256) */
};
#define TG_VEC_NO_CLIP 0xffffffffu
#define TG_VEC_SRC_LAYER 0x80000000u
#define TG_VEC_TILED 1u         /* flags: a texture repeated */
#define TG_VEC_EXTENDED 4u      /* flags: a radial gradient's focus outside it (plutovg's extended) */
#define TG_VEC_MAX_OPS 65536
#define TG_VEC_MAX_TAB (16u << 20)
/* A vector image (TG_IMAGE_VEC): up to 16384 a side, as a raster image may be (GPU_IMAGE_MAX), within 4096 x 4096's
 * pixels (its drawing's layers are half-float images that size).  Google Docs' icon sprite is 10000 x 338, drawn
 * 1:1: held to 4096 wide it was drawn at 0.41 and blurred. */
#define GPU_MAX_VEC_SIDE 16384
#define GPU_MAX_VEC_PX (4096u * 4096u)
#define TG_VEC_MAX_LAYERS 256
#define TG_VEC_MAX_CLIPS 4096
typedef struct TgVec {
    uint32_t nops, ntab, nlayers, nclips;
} TgVec;
typedef struct TgVecOp {
    uint32_t op, layer, clip, rule;     /* rule: 0 nonzero, 1 even-odd */
    uint32_t seg_off, seg_n;
    uint32_t paint, src, flags;         /* flags: the gradient's spread (0 pad, 1 reflect, 2 repeat) | TG_VEC_TILED | TG_VEC_EXTENDED */
    uint32_t out;                       /* TG_VEC_CLIP: the clip made */
    uint32_t pad[2];
    float box[4];                       /* where its coverage may be, x0 y0 x1 y1 in the layer's pixels */
    float p[16];
} TgVecOp;

/* Animations the compositor runs (Chrome's way with transform and opacity
 * animations): before the frame of its number, for each, TG_ANIM (where its
 * layer is, and the animation as samples over one cycle) then TG_ANIM_LIST
 * (as TG_FRAME: what the layer paints, in its own space).  The GPU process
 * shows each over the frame's layer, moved and faded at every vsync. */
#define TG_ANIM_MAX 6
#define TG_ANIM_SAMPLES 120
typedef struct TgAnim {
    uint32_t frame, id, n;      /* id 1 .. TG_ANIM_MAX; n samples, 2 .. TG_ANIM_SAMPLES (float[n][7] after it) */
    int32_t x, y;               /* the layer's top left in the page */
    uint32_t w, h;
    uint32_t pad;               /* 0 an animation; 1 a sticky group's layer, moved by the viewport's scroll: its samples
                                 * (scroll, shift, ...) points, ascending, its place in the page that shift down from (x, y);
                                 * 2 a layer at rest */
    uint32_t fixed;             /* 1: in a viewport-fixed box: shown over the fixed layer (TG_LAYER), not under it, */
    uint32_t fix_scroll;        /* where the viewport was when it was drawn (the compositor's scroll ahead doesn't move it) */
    double cycle_ms;            /* one cycle of the animation */
    double t0;                  /* when sample 0 is: ms on the performance counter (the GPU process's clock too) */
} TgAnim;
/* (a sample: the affine a b c d e f that takes the layer's place in the page
 * to where the animation has it then, and its opacity) */

/* (TG_KEEP: just before the frame of its number, its layers that are as the
 * last frame's were, not sent again: the GPU process keeps showing those) */
enum { TG_KEEP_FIXED = 1, TG_KEEP_ANIMS = 2 };
typedef struct TgKeep {
    uint32_t frame, what;
} TgKeep;

typedef struct TgDamage {
    uint32_t frame;
    int32_t x0, y0, x1, y1;     /* in the layer; empty: nothing differs */
} TgDamage;

typedef struct TgAtlas {
    uint32_t slot;
    uint32_t width, height;     /* the whole atlas: the same at every upload of a slot */
    uint32_t y0, rows;
} TgAtlas;

typedef struct TgImage {
    uint32_t id;
    uint32_t width, height;
} TgImage;

typedef struct GtFrameDone {
    uint32_t frame;
} GtFrameDone;

/* ---- tab <-> its site's web-GPU process (bigmsg.h messages, the gl channel) - */
/* WebGL and WebGPU (SANDBOX_DESIGN.md section 5.7).  A context is named by
 * the tab's id for it; its calls go as records (webgl_backend.h, webgpu_wire.h)
 * and are answered only where the API returns something.  A presented
 * canvas comes back as pixels, which the tab draws like any image. */
enum {
    TW_GL_CREATE = 1,   /* TwGlCreate: a WebGL context */
    TW_GL_RESIZE,       /* TwGlResize */
    TW_GL_RUN,          /* TwGlRun + records; answered with WT_GL_RESULT if reply */
    TW_PRESENT,         /* TwPresent: the canvas's pixels, as WT_FRAME */
    TW_DESTROY,         /* TwContext: that context goes */
    TW_GPU_RUN,         /* TwGpuRun + WebGPU commands (webgpu_wire.h); WT_GPU_RESULT if reply */
    WT_GL_CREATED,      /* WtCreated + why not (UTF-8) */
    WT_GL_RESULT,       /* WtResult + the queries' results */
    WT_FRAME,           /* WtFrame + width * height * 4 bytes, RGBA, top-down */
    WT_LOST,            /* TwContext: the context is lost (a GPU reset) */
    WT_GPU_RESULT,      /* WtResult + results (webgpu_wire.h) */
};

typedef struct TwGlCreate {
    uint32_t ctx;
    uint32_t version;   /* 1 or 2 */
    uint32_t width, height;
    uint32_t flags;     /* WEBGL_ALPHA, ... (webgl_backend.h) */
} TwGlCreate;

typedef struct TwGlResize {
    uint32_t ctx;
    uint32_t width, height;
} TwGlResize;

typedef struct TwGlRun {
    uint32_t ctx;
    uint32_t seq;
    uint32_t reply;     /* answer when done (its queries' results, or none) */
} TwGlRun;

typedef struct TwPresent {
    uint32_t ctx;
    uint32_t seq;
} TwPresent;

typedef struct TwContext {
    uint32_t ctx;
} TwContext;

typedef struct TwGpuRun {
    uint32_t seq;
    uint32_t reply;
} TwGpuRun;

typedef struct WtCreated {
    uint32_t ctx;
    uint32_t ok;
} WtCreated;

typedef struct WtResult {
    uint32_t ctx;       /* 0 for WebGPU */
    uint32_t seq;
    uint32_t ok;        /* 0: a record was malformed, the rest dropped */
} WtResult;

typedef struct WtFrame {
    uint32_t ctx;
    uint32_t seq;
    uint32_t width, height;
} WtFrame;

/* ---- UI <-> GPU process ---------------------------------------------------- */
enum {
    UG_WINDOW = 1,      /* UgWindow: that content window shows that tab (0: none; 0 x 0: the window is gone) */
    UG_SHOT,            /* UgShot: send what that content window shows, as GU_SHOT */
    GU_SHOT,            /* GuShot + width * height * 4 bytes, BGRX, top-down (UgShot.rle: an .rle file) */
    GU_SHOWN,           /* GuShown: a frame of that tab is in that content window */
    UG_SCROLL,          /* UgScroll: the user scrolled that tab; move its content now (compositor scrolling) */
    UG_SCROLL_CURVE,    /* UgScrollCurve: that tab's viewport is on this smooth scroll now (scroll_curve.h) */
};

/* Each of the UI's windows has a content window; the GPU process presents
 * the tab it shows there. */
typedef struct UgWindow {
    uint64_t hwnd;              /* the UI's content window */
    uint32_t tab;
    uint32_t width, height;
    uint32_t ui;                /* 1: a window's UI window (the UI page's): its compositor animations at 60 a second */
} UgWindow;

typedef struct UgShot {
    uint64_t hwnd;
    uint32_t rle;               /* 1: GU_SHOT's bytes after the GuShot are an .rle file's (run-length encoded) */
    uint32_t pad;
} UgShot;

typedef struct UgScroll {
    uint32_t tab;
    uint32_t seq;               /* as in the UtScroll the tab gets */
    int32_t dy;
    uint32_t anim;              /* 1: a step of its smooth scroll (UG_SCROLL_CURVE), not moved by here: the
                                 * curve moves the content, the step says how far along it the tab will be;
                                 * 2: a step over a box of the page (TuScrollBoxes), for the scroller the
                                 * tab moved last (TgPropBank.ss_latch) until the tab takes it */
    int64_t cum;                /* (anim 1) the curve's offset once the tab has it; (anim 2) x << 32 | y, the
                                 * content window's place */
} UgScroll;

/* A smooth scroll of a tab's viewport: where it is at each moment (the
 * curve's offset, in the UI's running sum of that tab's smooth scrolls;
 * scroll_curve.h), shown at every vsync here; the tab gets there by the
 * steps (UgScroll.anim). */
typedef struct UgScrollCurve {
    uint32_t tab;
    uint32_t pad;
    double t0, dur, from, to, x1, y1, x2, y2;
} UgScrollCurve;

typedef struct GuShot {
    uint32_t width, height;     /* 0 x 0: nothing shown */
} GuShot;

typedef struct GuShown {
    uint32_t tab;
    uint64_t hwnd;
} GuShown;

#endif
