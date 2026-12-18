/* SVG rasterization through PlutoSVG (svg_render.h). */
#include "svg_render.h"

#include "css_props.h"

#include <plutosvg.h>
#include "html_dom.h"
bool dom_store_on_owner_thread(void);   /* (dom_store.c) */
#include "svg_filter.h"
#include "css_layout.h"
#include "image_cache.h"
#include "display_list.h"
#include <ctype.h>
#include <strings.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

static const char *sheet_memmem(const char *h, size_t hn, const char *nd, size_t nn)
{
    if (nn == 0 || hn < nn) return NULL;
    for (size_t i = 0; i + nn <= hn; i++) if (h[i] == nd[0] && !memcmp(h + i, nd, nn)) return h + i;
    return NULL;
}

/* ---- an image's own <style> sheets (PlutoSVG has none): their simple rules (a tag, .classes, #id, *, in lists)
 * written into each element's style attribute, before what it says itself, by specificity then order. Gemini's
 * sparkle ends in a path whose fill:none comes from a class rule: without it, black over the whole logo. ---- */
#define SHEET_RULES_MAX 512
typedef struct SheetSel {
    const char *tag; size_t tag_n;           /* (NULL any) */
    const char *id; size_t id_n;
    const char *cls[6]; size_t cls_n[6]; int ncls;
    int spec, order;
    const char *decl; size_t decl_n;
} SheetSel;

static bool sheet_name_ch(char c) { return isalnum((unsigned char)c) || c == '-' || c == '_' || (unsigned char)c >= 0x80; }

/* (one compound selector, [a, e): false for anything it can't match simply) */
static bool sheet_parse_sel(const char *a, const char *e, SheetSel *s)
{
    while (a < e && isspace((unsigned char)*a)) a++;
    while (e > a && isspace((unsigned char)e[-1])) e--;
    if (a >= e) return false;
    memset(s, 0, sizeof *s);
    const char *p = a;
    if (*p == '*') p++;
    else if (sheet_name_ch(*p)) {
        const char *t = p;
        while (p < e && sheet_name_ch(*p)) p++;
        s->tag = t; s->tag_n = (size_t)(p - t); s->spec += 1;
    }
    while (p < e) {
        char k = *p++;
        const char *t = p;
        while (p < e && sheet_name_ch(*p)) p++;
        if (p == t) return false;
        if (k == '.') {
            if (s->ncls == 6) return false;
            s->cls[s->ncls] = t; s->cls_n[s->ncls++] = (size_t)(p - t); s->spec += 10;
        } else if (k == '#') {
            s->id = t; s->id_n = (size_t)(p - t); s->spec += 100;
        } else return false;   /* (combinators, attributes, pseudo-classes: not matched) */
    }
    return true;
}

/* (the rules of every <style> in the document; their count) */
static int sheet_collect(const char *data, size_t len, SheetSel *R, int max)
{
    const char *end = data + len;
    int n = 0, order = 0;
    for (const char *p = data; p + 6 < end && n < max; p++) {
        if (p[0] != '<' || strncmp(p + 1, "style", 5) || !(isspace((unsigned char)p[6]) || p[6] == '>' || p[6] == '/')) continue;
        const char *gt = memchr(p, '>', (size_t)(end - p));
        if (!gt || gt[-1] == '/') { if (!gt) break; p = gt; continue; }
        const char *se = gt + 1;
        while (se + 7 < end && !(se[0] == '<' && se[1] == '/' && !strncmp(se + 2, "style", 5))) se++;
        const char *r = gt + 1;
        while (r < se && n < max) {
            /* (white space, comments and CDATA's brackets) */
            if (isspace((unsigned char)*r)) { r++; continue; }
            if (se - r >= 2 && r[0] == '/' && r[1] == '*') {
                const char *c = r + 2;
                while (c + 1 < se && !(c[0] == '*' && c[1] == '/')) c++;
                r = c + 2 <= se ? c + 2 : se;
                continue;
            }
            if (se - r >= 9 && !strncmp(r, "<![CDATA[", 9)) { r += 9; continue; }
            if (se - r >= 3 && !strncmp(r, "]]>", 3)) { r += 3; continue; }
            const char *ob = r;
            while (ob < se && *ob != '{' && *ob != ';') ob++;
            if (ob >= se) break;
            if (*ob == ';') { r = ob + 1; continue; }   /* (an @-statement) */
            /* (its block, nested ones skipped whole) */
            int depth = 0;
            const char *cb = ob;
            for (; cb < se; cb++) { if (*cb == '{') depth++; else if (*cb == '}' && --depth == 0) break; }
            if (cb >= se) break;
            if (*r != '@') {
                const char *a = r;
                while (a < ob && n < max) {
                    const char *ae = a;
                    while (ae < ob && *ae != ',') ae++;
                    if (sheet_parse_sel(a, ae, &R[n])) {
                        R[n].order = order;
                        R[n].decl = ob + 1;
                        R[n].decl_n = (size_t)(cb - ob - 1);
                        n++;
                    }
                    a = ae < ob ? ae + 1 : ae;
                }
            }
            order++;
            r = cb + 1;
        }
        p = se;
    }
    return n;
}

/* (an attribute's value in the start tag [p, gt): its span, or false) */
static bool sheet_attr(const char *p, const char *gt, const char *name, const char **v, size_t *vn, const char **at, const char **after)
{
    size_t nl = strlen(name);
    const char *q = p + 1;
    while (q < gt && sheet_name_ch(*q)) q++;   /* (past the tag's name) */
    while (q < gt) {
        while (q < gt && (isspace((unsigned char)*q) || *q == '/')) q++;
        const char *an = q;
        while (q < gt && *q != '=' && !isspace((unsigned char)*q) && *q != '>' && *q != '/') q++;
        size_t anl = (size_t)(q - an);
        while (q < gt && isspace((unsigned char)*q)) q++;
        const char *val = NULL, *ve = NULL;
        if (q < gt && *q == '=') {
            q++;
            while (q < gt && isspace((unsigned char)*q)) q++;
            if (q < gt && (*q == '"' || *q == '\'')) {
                char qc = *q++;
                val = q;
                while (q < gt && *q != qc) q++;
                ve = q;
                if (q < gt) q++;
            } else {
                val = q;
                while (q < gt && !isspace((unsigned char)*q)) q++;
                ve = q;
            }
        }
        if (anl == nl && !strncmp(an, name, nl) && val) {
            *v = val; *vn = (size_t)(ve - val);
            if (at) *at = an;
            if (after) *after = q;
            return true;
        }
        if (anl == 0) q++;
    }
    return false;
}

static bool sheet_has_word(const char *v, size_t vn, const char *w, size_t wn)
{
    const char *e = v + vn;
    while (v < e) {
        while (v < e && isspace((unsigned char)*v)) v++;
        const char *s = v;
        while (v < e && !isspace((unsigned char)*v)) v++;
        if ((size_t)(v - s) == wn && !strncmp(s, w, wn)) return true;
    }
    return false;
}

static int sheet_cmp(const void *a, const void *b)
{
    const SheetSel *x = *(const SheetSel *const *)a, *y = *(const SheetSel *const *)b;
    if (x->spec != y->spec) return x->spec - y->spec;
    return x->order - y->order;
}

/* (the document with its sheets' rules written into style attributes; NULL: nothing to write) */
static char *sheet_inline(const char *data, size_t len, size_t *out_len)
{
    if (!sheet_memmem(data, len, "<style", 6)) return NULL;
    SheetSel *R = (SheetSel *)malloc(sizeof(SheetSel) * SHEET_RULES_MAX);
    if (!R) return NULL;
    int nr = sheet_collect(data, len, R, SHEET_RULES_MAX);
    if (!nr) { free(R); return NULL; }
    size_t cap = len + len / 4 + 4096, o = 0;
    char *out = (char *)malloc(cap);
    const SheetSel **hit = (const SheetSel **)malloc(sizeof(*hit) * (size_t)nr);
    if (!out || !hit) { free(out); free(hit); free(R); return NULL; }
#define SHEET_PUT(src_, n_) do { size_t n__ = (n_); if (o + n__ + 1 > cap) { size_t c2 = (o + n__ + 1) * 2; char *t2 = (char *)realloc(out, c2); if (!t2) goto fail; out = t2; cap = c2; } memcpy(out + o, (src_), n__); o += n__; } while (0)
    const char *end = data + len, *copied = data;
    bool in_style = false;
    for (const char *p = data; p < end; p++) {
        if (*p != '<') continue;
        if (in_style) { if (end - p >= 8 && !strncmp(p, "</style", 7)) in_style = false; continue; }
        if (p + 1 >= end || !sheet_name_ch(p[1])) {
            /* (comments and CDATA skipped whole) */
            if (end - p >= 4 && !strncmp(p, "<!--", 4)) { const char *c = sheet_memmem(p + 4, (size_t)(end - p - 4), "-->", 3); if (!c) break; p = c + 2; }
            else if (end - p >= 9 && !strncmp(p, "<![CDATA[", 9)) { const char *c = sheet_memmem(p + 9, (size_t)(end - p - 9), "]]>", 3); if (!c) break; p = c + 2; }
            continue;
        }
        /* (the start tag's end, quotes minded) */
        const char *gt = p + 1;
        char qc = 0;
        for (; gt < end; gt++) { if (qc) { if (*gt == qc) qc = 0; } else if (*gt == '"' || *gt == '\'') qc = *gt; else if (*gt == '>') break; }
        if (gt >= end) break;
        const char *nm = p + 1, *ne = nm;
        while (ne < gt && sheet_name_ch(*ne)) ne++;
        size_t nml = (size_t)(ne - nm);
        if (nml == 5 && !strncmp(nm, "style", 5) && gt[-1] != '/') in_style = true;
        const char *cv = NULL, *iv = NULL, *sv = NULL, *s_at = NULL, *s_after = NULL;
        size_t cvn = 0, ivn = 0, svn = 0;
        sheet_attr(p, gt, "class", &cv, &cvn, NULL, NULL);
        sheet_attr(p, gt, "id", &iv, &ivn, NULL, NULL);
        bool has_style = sheet_attr(p, gt, "style", &sv, &svn, &s_at, &s_after);
        int nh = 0;
        for (int i = 0; i < nr; i++) {
            const SheetSel *s = &R[i];
            if (s->tag && (s->tag_n != nml || strncmp(s->tag, nm, nml))) continue;
            if (s->id && (!iv || s->id_n != ivn || strncmp(s->id, iv, ivn))) continue;
            bool ok = true;
            for (int c = 0; c < s->ncls && ok; c++) ok = cv && sheet_has_word(cv, cvn, s->cls[c], s->cls_n[c]);
            if (ok) hit[nh++] = s;
        }
        if (!nh) { p = gt; continue; }
        qsort(hit, (size_t)nh, sizeof(*hit), sheet_cmp);
        /* (the rules' declarations, then its own; double quotes as single ones, the value written in double) */
        if (has_style) { SHEET_PUT(copied, (size_t)(s_at - copied)); }
        else { SHEET_PUT(copied, (size_t)(ne - copied)); }
        SHEET_PUT(has_style ? "style=\"" : " style=\"", has_style ? 7 : 8);
        for (int i = 0; i < nh; i++) {
            for (size_t k = 0; k < hit[i]->decl_n; k++) {
                char c = hit[i]->decl[k];
                if (c == '"') c = '\'';
                if (c == '\n' || c == '\r' || c == '\t') c = ' ';
                SHEET_PUT(&c, 1);
            }
            SHEET_PUT(";", 1);
        }
        if (has_style) {
            for (size_t k = 0; k < svn; k++) { char c = sv[k]; if (c == '"') c = '\''; SHEET_PUT(&c, 1); }
            SHEET_PUT("\"", 1);
            copied = s_after;
        } else {
            SHEET_PUT("\"", 1);
            copied = ne;
        }
        p = gt;
    }
    SHEET_PUT(copied, (size_t)(end - copied));
#undef SHEET_PUT
    free(hit);
    free(R);
    *out_len = o;
    return out;
fail:
    free(out);
    free(hit);
    free(R);
    return NULL;
}

/* PlutoSVG keeps pointers into the source, so documents parse a copy.  The
 * document owns it from here: a failed parse destroys the document, which
 * frees the copy. */
/* (cw, ch: the size its percentages are of; -1: none) */
static plutosvg_document_t *load_in(const char *data, size_t len, float cw, float ch);
static plutosvg_document_t *load(const char *data, size_t len) { return load_in(data, len, -1.0f, -1.0f); }
static plutosvg_document_t *load_in(const char *data, size_t len, float cw, float ch)
{
    if (!data || !len || len > 0x7fffffff) return NULL;
    size_t il = 0;
    char *copy = sheet_inline(data, len, &il);   /* (its <style> rules written in, if it has any) */
    if (copy && il <= 0x7fffffff) len = il;
    else {
        free(copy);
        copy = (char *)malloc(len);
        if (!copy) return NULL;
        memcpy(copy, data, len);
    }
    return plutosvg_document_load_from_data(copy, (int)len, cw, ch, free, copy);
}

bool svg_intrinsic_size(const char *data, size_t len, float *w, float *h)
{
    *w = *h = 0.0f;
    plutosvg_document_t *doc = load(data, len);
    if (!doc) return false;
    *w = plutosvg_document_get_width(doc);
    *h = plutosvg_document_get_height(doc);
    plutosvg_document_destroy(doc);
    return true;
}

/* (a background or background-color declaration's color in [b, e): false, none) */
static bool decl_background(const char *v, const char *ve, double rgba[4])
{
    for (const char *b = v; b + 10 < ve; b++) {
        if (strncasecmp(b, "background", 10)) continue;
        const char *c = b + 10;
        if (!strncasecmp(c, "-color", 6)) c += 6;
        while (c < ve && isspace((unsigned char)*c)) c++;
        if (c >= ve || *c != ':') continue;
        c++;
        const char *ce = c;
        while (ce < ve && *ce != ';' && *ce != '}') ce++;
        char buf[128];
        size_t n = (size_t)(ce - c) < sizeof buf - 1 ? (size_t)(ce - c) : sizeof buf - 1;
        memcpy(buf, c, n);
        buf[n] = 0;
        char *t = buf;
        while (isspace((unsigned char)*t)) t++;
        size_t tl = strlen(t);
        while (tl && isspace((unsigned char)t[tl - 1])) t[--tl] = 0;
        if (css_color_parse(t, rgba) && rgba[3] > 0.0) return true;
    }
    return false;
}

/* (the root's background from the image's own <style> sheets: a :root or svg rule's; never a linked sheet's,
 * which an image does not load) */
static bool sheet_root_background(const char *data, size_t len, double rgba[4])
{
    const char *end = data + len;
    bool got = false;
    for (const char *p = data; p + 6 < end; p++) {
        if (p[0] != '<' || strncasecmp(p + 1, "style", 5) || !(isspace((unsigned char)p[6]) || p[6] == '>')) continue;
        const char *gt = memchr(p, '>', (size_t)(end - p));
        if (!gt) break;
        const char *se = gt + 1;
        while (se + 7 < end && !(se[0] == '<' && se[1] == '/' && !strncasecmp(se + 2, "style", 5))) se++;
        for (const char *r = gt + 1; r < se;) {
            const char *ob = memchr(r, '{', (size_t)(se - r));
            if (!ob) break;
            const char *cb = memchr(ob, '}', (size_t)(se - ob));
            if (!cb) break;
            /* (its selector list: :root or svg on its own among them) */
            bool hit = false;
            const char *a = r;
            while (a < ob) {
                while (a < ob && (isspace((unsigned char)*a) || *a == ',')) a++;
                const char *ae = a;
                while (ae < ob && *ae != ',') ae++;
                const char *te = ae;
                while (te > a && isspace((unsigned char)te[-1])) te--;
                size_t sl = (size_t)(te - a);
                if ((sl == 5 && !strncasecmp(a, ":root", 5)) || (sl == 3 && !strncasecmp(a, "svg", 3))) hit = true;
                a = ae;
            }
            double c4[4];
            if (hit && decl_background(ob + 1, cb, c4)) { memcpy(rgba, c4, sizeof c4); got = true; }
            r = cb + 1;
        }
        p = se;
    }
    return got;
}

/* (the root <svg>'s background color from its style attribute, the CSS
 * background an image's root element paints under it; false: none) */
static bool root_attr_background(const char *data, size_t len, double rgba[4])
{
    const char *end = data + len, *p = data;
    for (; p + 4 < end; p++)
        if (p[0] == '<' && !strncasecmp(p + 1, "svg", 3) && (isspace((unsigned char)p[4]) || p[4] == '>')) break;
    if (p + 4 >= end) return false;
    const char *gt = memchr(p, '>', (size_t)(end - p));
    if (!gt) return false;
    for (const char *q = p; q + 6 < gt; q++) {
        if (strncasecmp(q, "style", 5) || !(q == p || isspace((unsigned char)q[-1]))) continue;
        const char *v = q + 5;
        while (v < gt && isspace((unsigned char)*v)) v++;
        if (v >= gt || *v != '=') continue;
        v++;
        while (v < gt && isspace((unsigned char)*v)) v++;
        char quote = *v == '"' || *v == '\'' ? *v++ : 0;
        const char *ve = v;
        while (ve < gt && (quote ? *ve != quote : !isspace((unsigned char)*ve))) ve++;
        for (const char *b = v; b + 10 < ve; b++) {
            if (strncasecmp(b, "background", 10)) continue;
            const char *c = b + 10;
            if (!strncasecmp(c, "-color", 6)) c += 6;
            while (c < ve && isspace((unsigned char)*c)) c++;
            if (c >= ve || *c != ':') continue;
            c++;
            const char *ce = c;
            while (ce < ve && *ce != ';') ce++;
            char buf[128];
            size_t n = (size_t)(ce - c) < sizeof buf - 1 ? (size_t)(ce - c) : sizeof buf - 1;
            memcpy(buf, c, n);
            buf[n] = 0;
            char *t = buf;
            while (isspace((unsigned char)*t)) t++;
            size_t tl = strlen(t);
            while (tl && isspace((unsigned char)t[tl - 1])) t[--tl] = 0;
            return css_color_parse(t, rgba) && rgba[3] > 0.0;
        }
        return false;
    }
    return false;
}

static bool root_background(const char *data, size_t len, double rgba[4])
{
    /* (its style attribute's, else its own sheets') */
    return root_attr_background(data, len, rgba) || sheet_root_background(data, len, rgba);
}

/* (the root <svg>'s viewBox giving no area, a zero width or height: it renders nothing) */
static bool root_viewbox_empty(const char *data, size_t len)
{
    const char *end = data + len, *p = data;
    for (; p + 4 < end; p++)
        if (p[0] == '<' && !strncasecmp(p + 1, "svg", 3) && (isspace((unsigned char)p[4]) || p[4] == '>')) break;
    if (p + 4 >= end) return false;
    const char *gt = memchr(p, '>', (size_t)(end - p));
    if (!gt) return false;
    for (const char *q = p; q + 8 < gt; q++) {
        if (strncmp(q, "viewBox", 7)) continue;
        const char *v = q + 7;
        while (v < gt && (isspace((unsigned char)*v) || *v == '=' || *v == '"' || *v == '\'')) v++;
        double n[4];
        int k = 0;
        while (k < 4 && v < gt) {
            char *e;
            n[k] = strtod(v, &e);
            if (e == v) break;
            k++;
            v = e;
            while (v < gt && (isspace((unsigned char)*v) || *v == ',')) v++;
        }
        return k == 4 && (n[2] <= 0.0 || n[3] <= 0.0);
    }
    return false;
}

/* ---- filters in an SVG image: its own document's <filter>s, attributes only ---- */
static __thread HtmlDocument *t_img_doc;
/* (a filter document parsed ahead on the DOM's thread, image_cache.c: a worker draws with it; not freed here) */
__thread void *svg_render_given_fdoc;
static __thread bool t_fdoc_given;
static __thread char t_img_cif[16];   /* (the root <svg>'s color-interpolation-filters: inherited) */
static bool svg_has(const char *d, size_t n, const char *needle)
{
    size_t k = strlen(needle);
    for (size_t i = 0; i + k <= n; i++) if (d[i] == needle[0] && !memcmp(d + i, needle, k)) return true;
    return false;
}
static const char *img_flt_prop(void *ud, HtmlNode *n, const char *name, char *buf, size_t bufn)
{
    (void)ud;
    if (!n) return NULL;
    const char *v = NULL, *style = NULL;
    for (const HtmlAttribute *a = n->attributes; a; a = a->next) {
        if (!strcasecmp(a->name, name)) v = a->value;
        else if (!strcasecmp(a->name, "style")) style = a->value;
    }
    size_t nl = strlen(name);
    for (const char *q = style; q && (q = strstr(q, name)) != NULL; q += nl) {
        const char *r = q + nl;
        while (*r == ' ') r++;
        if (*r != ':') continue;
        r++;
        while (*r == ' ') r++;
        size_t l = strcspn(r, ";");
        while (l > 0 && r[l - 1] == ' ') l--;
        if (l >= bufn) l = bufn - 1;
        memcpy(buf, r, l);
        buf[l] = 0;
        return buf;
    }
    if (!v && !strcmp(name, "color-interpolation-filters") && t_img_cif[0]) v = t_img_cif;
    return v;
}
static bool img_flt_color(void *ud, const char *text, double *rgba) { (void)ud; return css_layout_parse_color_text(text, rgba); }
/* (an SVG image's own filters: its document, parsed for them, the margin a filtered
 * element's layer gets; none when whoever records has its own, an inline SVG's) */
__thread svg_vec_filter_fn svg_vec_filter_hook;
__thread svg_vec_mask_fn svg_vec_mask_hook;
/* (an SVG image that flt_begin parses into the DOM for its filters: decoded on the DOM's thread) */
bool svg_render_needs_dom(const char *data, size_t len)
{
    return data && len < (4u << 20) && svg_has(data, len, "<filter");
}
static void flt_begin(const char *data, size_t len, HtmlDocument **fdoc_out)
{
    HtmlDocument *fdoc = NULL;
    t_fdoc_given = false;
    if (!svg_vec_filter_hook && len < (4u << 20) && svg_has(data, len, "<filter")) {
        if (svg_render_given_fdoc) { fdoc = (HtmlDocument *)svg_render_given_fdoc; t_fdoc_given = true; }
        else if (dom_store_on_owner_thread()) fdoc = html_parse(data, len);
    }
    if (fdoc) {
        t_img_doc = fdoc;
        plutosvg_filter_margin = 128;   /* (an image: what is drawn past its edges can blur in, as browsers draw it) */
        t_img_cif[0] = 0;
        const char *rt = NULL;
        for (size_t i = 0; i + 4 < len; i++) if (data[i] == '<' && !strncmp(data + i + 1, "svg", 3)) { rt = data + i; break; }
        const char *gt = rt ? memchr(rt, '>', len - (size_t)(rt - data)) : NULL;
        for (const char *q = rt; q && gt && q + 27 < gt; q++) {
            if (strncmp(q, "color-interpolation-filters", 27)) continue;
            const char *v = q + 27;
            while (v < gt && (*v == '=' || *v == '"' || *v == '\'' || *v == ' ')) v++;
            size_t k = 0;
            while (v + k < gt && k + 1 < sizeof t_img_cif && isalnum((unsigned char)v[k])) { t_img_cif[k] = v[k]; k++; }
            t_img_cif[k] = 0;
            break;
        }
    }
    *fdoc_out = fdoc;
}
static void flt_end(HtmlDocument *fdoc)
{
    if (fdoc) { plutosvg_filter_margin = 0; t_img_doc = NULL; if (!t_fdoc_given) html_document_free(fdoc); }
    t_fdoc_given = false;
}

/* ---- the drawing recorded for the GPU (TG_IMAGE_VEC) ---- */
#include "ipc/proto.h"
typedef struct {
    TgVecOp *ops;
    int nops, opcap;
    float *tab;
    size_t ntab, tabcap;
    uint32_t lay[TG_VEC_MAX_LAYERS][2];
    int nlayers, nclips;
    bool bad;
    int (*put_image)(void *ud, const uint8_t *rgba, int w, int h);
    void *ud;
    bool has_bg;
    double bg[4];   /* (the root's background: 0..255 colors, alpha 0..1) */
} VecRec;
static void vr_fill(void *ud, int layer, int clip, const float *segs, int nsegs, int even_odd, const plutovg_rec_paint_t *pt, const float box[4]);
static TgVecOp *vr_op(VecRec *R)
{
    if (R->bad) return NULL;
    if (R->nops >= TG_VEC_MAX_OPS) { R->bad = true; return NULL; }
    if (R->nops == R->opcap) {
        int nc = R->opcap ? R->opcap * 2 : 64;
        TgVecOp *no = (TgVecOp *)realloc(R->ops, (size_t)nc * sizeof(TgVecOp));
        if (!no) { R->bad = true; return NULL; }
        R->ops = no;
        R->opcap = nc;
    }
    TgVecOp *o = &R->ops[R->nops++];
    memset(o, 0, sizeof(*o));
    return o;
}
float g_svg_slot_lin[SVG_SLOT_LIN_MAX][4];

static uint32_t vr_tab(VecRec *R, const void *v, size_t n)
{
    if (R->bad) return 0;
    if (R->ntab + n > TG_VEC_MAX_TAB) { R->bad = true; return 0; }
    if (R->ntab + n > R->tabcap) {
        size_t nc = R->tabcap ? R->tabcap : 4096;
        while (nc < R->ntab + n) nc *= 2;
        float *nt = (float *)realloc(R->tab, nc * sizeof(float));
        if (!nt) { R->bad = true; return 0; }
        R->tab = nt;
        R->tabcap = nc;
    }
    uint32_t off = (uint32_t)R->ntab;
    memcpy(R->tab + R->ntab, v, n * sizeof(float));
    R->ntab += n;
    return off;
}
static void vr_box(VecRec *R, int layer, const float box[4], float out[4])
{
    float lw = (float)R->lay[layer][0], lh = (float)R->lay[layer][1];
    out[0] = fmaxf(floorf(box[0]), 0.0f);
    out[1] = fmaxf(floorf(box[1]), 0.0f);
    out[2] = fminf(ceilf(box[2]), lw);
    out[3] = fminf(ceilf(box[3]), lh);
}
static int vr_layer(void *ud, int w, int h)
{
    VecRec *R = (VecRec *)ud;
    if (R->nlayers >= TG_VEC_MAX_LAYERS || w <= 0 || h <= 0 || w > GPU_MAX_VEC_SIDE || h > GPU_MAX_VEC_SIDE ||
        (uint64_t)w * h > GPU_MAX_VEC_PX) { R->bad = true; return -1; }
    R->lay[R->nlayers][0] = (uint32_t)w;
    R->lay[R->nlayers][1] = (uint32_t)h;
    int k = R->nlayers++;
    if (k == 0 && R->has_bg) {
        /* (the root's background under what it draws: a fill of all of it first) */
        float a = (float)(R->bg[3] > 1.0 ? 1.0 : R->bg[3] < 0.0 ? 0.0 : R->bg[3]);
        float sg[16] = { 0, 0, (float)w, 0, (float)w, 0, (float)w, (float)h, (float)w, (float)h, 0, (float)h, 0, (float)h, 0, 0 };
        float bx[4] = { 0, 0, (float)w, (float)h };
        plutovg_rec_paint_t pt;
        memset(&pt, 0, sizeof pt);
        uint32_t A = (uint32_t)lroundf(a * 255.0f);
        pt.color = (A << 24) | ((uint32_t)lround(R->bg[0] / 255.0 * A) << 16) | ((uint32_t)lround(R->bg[1] / 255.0 * A) << 8) | (uint32_t)lround(R->bg[2] / 255.0 * A);
        if (A) vr_fill(R, 0, -1, sg, 4, 0, &pt, bx);
    }
    return k;
}
static void vr_fill(void *ud, int layer, int clip, const float *segs, int nsegs, int even_odd, const plutovg_rec_paint_t *pt, const float box[4])
{
    VecRec *R = (VecRec *)ud;
    if (layer < 0 || layer >= R->nlayers || nsegs <= 0) return;
    float b[4];
    vr_box(R, layer, box, b);
    if (b[2] <= b[0] || b[3] <= b[1]) return;
    TgVecOp *o = vr_op(R);
    if (!o) return;
    o->op = TG_VEC_FILL;
    o->layer = (uint32_t)layer;
    o->clip = clip < 0 ? TG_VEC_NO_CLIP : (uint32_t)clip;
    o->rule = even_odd ? 1 : 0;
    o->seg_off = vr_tab(R, segs, (size_t)nsegs * 4);
    o->seg_n = (uint32_t)nsegs;
    memcpy(o->box, b, sizeof b);
    /* (a slot's (plutosvg_rec_slot): pad[0] it, pad[1] where its parent's matrix is in the table; one the GPU process
     * can't move and fade so (in a group's layer, a paint not a solid color): not a slot again) */
    if (plutosvg_rec_slot) {
        if (layer != 0 || pt->kind != 0) css_layout_slot_refuse(plutosvg_rec_slot);
        else {
            o->pad[0] = (uint32_t)plutosvg_rec_slot;
            o->pad[1] = vr_tab(R, plutosvg_rec_slot_ctm, 6);
            /* (its parent's matrix's linear part, for the tab's compositor thread: the slot's move in the
             * image's pixels, which it writes to the table, the GPU process only moving the ops by that) */
            if (plutosvg_rec_slot > 0 && plutosvg_rec_slot <= SVG_SLOT_LIN_MAX)
                memcpy(g_svg_slot_lin[plutosvg_rec_slot - 1], plutosvg_rec_slot_ctm, 4 * sizeof(float));
            o = &R->ops[R->nops - 1];
        }
    }
    if (pt->kind == 0) {
        o->paint = TG_VEC_SOLID;
        uint32_t c = pt->color;
        o->p[0] = (float)((c >> 16) & 255) / 255.0f;
        o->p[1] = (float)((c >> 8) & 255) / 255.0f;
        o->p[2] = (float)(c & 255) / 255.0f;
        o->p[3] = (float)(c >> 24) / 255.0f;
    } else if (pt->kind == 1 || pt->kind == 2) {
        o->paint = pt->kind == 1 ? TG_VEC_LINEAR : TG_VEC_RADIAL;
        o->src = vr_tab(R, pt->table, 1024);
        o->flags = (uint32_t)pt->spread | (pt->extended ? TG_VEC_EXTENDED : 0);
        memcpy(o->p, pt->m, 6 * sizeof(float));
        memcpy(o->p + 6, pt->v, 8 * sizeof(float));
    } else {
        o->paint = TG_VEC_TEXTURE;
        if (pt->layer >= 0) {
            if (pt->layer == layer || pt->layer >= R->nlayers) { R->nops--; return; }
            o->src = TG_VEC_SRC_LAYER | (uint32_t)pt->layer;
        } else o->src = (uint32_t)pt->image;
        o->flags = pt->tiled ? TG_VEC_TILED : 0;
        memcpy(o->p, pt->m, 6 * sizeof(float));
        o->p[6] = (float)pt->const_alpha;
    }
}
static int vr_clip(void *ud, int layer, int parent, const float *segs, int nsegs, int even_odd, const float box[4])
{
    VecRec *R = (VecRec *)ud;
    if (layer < 0 || layer >= R->nlayers || R->nclips >= TG_VEC_MAX_CLIPS) { R->bad = true; return -1; }
    TgVecOp *o = vr_op(R);
    if (!o) return -1;
    o->op = TG_VEC_CLIP;
    o->layer = (uint32_t)layer;
    o->clip = parent < 0 ? TG_VEC_NO_CLIP : (uint32_t)parent;
    o->rule = even_odd ? 1 : 0;
    o->out = (uint32_t)R->nclips;
    if (nsegs > 0) {
        o->seg_off = vr_tab(R, segs, (size_t)nsegs * 4);
        o->seg_n = (uint32_t)nsegs;
        vr_box(R, layer, box, o->box);
    }
    return R->nclips++;
}
static int vr_image(void *ud, const unsigned char *argb, int w, int h, int stride)
{
    VecRec *R = (VecRec *)ud;
    if (!R->put_image || !argb || w <= 0 || h <= 0) return -1;
    uint8_t *px = (uint8_t *)malloc((size_t)w * h * 4);
    if (!px) return -1;
    plutovg_convert_argb_to_rgba(px, argb, w, h, stride);
    int hd = R->put_image(R->ud, px, w, h);
    free(px);
    return hd;
}

/* (the recording's bytes: TgVec, the layers' sizes, the ops, the table; malloc'ed) */
static uint8_t *vr_blob(const VecRec *R, size_t *n_out)
{
    TgVec v = { (uint32_t)R->nops, (uint32_t)R->ntab, (uint32_t)R->nlayers, (uint32_t)R->nclips };
    size_t n = sizeof v + (size_t)R->nlayers * 8 + (size_t)R->nops * sizeof(TgVecOp) + R->ntab * sizeof(float);
    uint8_t *b = R->nops > 0 ? (uint8_t *)malloc(n) : NULL;
    if (!b) return NULL;
    uint8_t *p = b;
    memcpy(p, &v, sizeof v); p += sizeof v;
    memcpy(p, R->lay, (size_t)R->nlayers * 8); p += (size_t)R->nlayers * 8;
    memcpy(p, R->ops, (size_t)R->nops * sizeof(TgVecOp)); p += (size_t)R->nops * sizeof(TgVecOp);
    if (R->ntab) memcpy(p, R->tab, R->ntab * sizeof(float));
    *n_out = n;
    return b;
}
static uint64_t vr_hash(const uint8_t *b, size_t n)
{
    uint64_t hs = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) { hs ^= b[i]; hs *= 1099511628211ull; }
    return hs;
}

int svg_render_put_fx(const SvgFxProg *P, int src, int w, int h)
{
    ImageCache *c = display_list_get_image_cache();
    if (!c || !P || P->nops <= 0 || src < 0) return -1;
    size_t len = sizeof(TgFx) + (size_t)P->nops * sizeof(TgFxOp) + (size_t)P->ntab * sizeof(float);
    uint8_t *blob = (uint8_t *)malloc(len);
    if (!blob) return -1;
    TgFx f = { (uint32_t)src, (uint32_t)P->nops, (uint32_t)P->ntab, 0 };
    memcpy(blob, &f, sizeof f);
    memcpy(blob + sizeof f, P->ops, (size_t)P->nops * sizeof(TgFxOp));
    if (P->ntab) memcpy(blob + sizeof f + (size_t)P->nops * sizeof(TgFxOp), P->tab, (size_t)P->ntab * sizeof(float));
    char key[80];
    snprintf(key, sizeof key, "cyber-svgfx:%016llx:%dx%d", (unsigned long long)vr_hash(blob, len), w, h);
    int hd = image_cache_put_fx(c, key, w, h, blob, len);
    free(blob);
    return hd;
}

/* (an element with a filter or a mask, recorded apart: plutosvg_rec_group) */
typedef struct { VecRec *R; plutovg_recorder_t rec; const plutovg_recorder_t *keep; } RecGroup;
static void *grp_begin(int w, int h)
{
    (void)w; (void)h;
    const VecRec *outer = plutovg_recorder ? (const VecRec *)plutovg_recorder->ud : NULL;
    RecGroup *g = (RecGroup *)calloc(1, sizeof(RecGroup));
    VecRec *R = g ? (VecRec *)calloc(1, sizeof(VecRec)) : NULL;
    if (!R) { free(g); return NULL; }
    R->put_image = outer ? outer->put_image : NULL;
    R->ud = outer ? outer->ud : NULL;
    g->R = R;
    plutovg_recorder_t rec = { R, vr_layer, vr_fill, vr_clip, vr_image };
    g->rec = rec;
    g->keep = plutovg_recorder;
    plutovg_recorder = &g->rec;
    return g;
}
static int grp_end(void *tok, const char *filter, const float box[4], int margin, const char *mask, const float fill[4],
                   const float stroke[4], const float view[4], const float space[4], int w, int h)
{
    RecGroup *g = (RecGroup *)tok;
    VecRec *R = g->R;
    plutovg_recorder = g->keep;
    int hd = -1;
    ImageCache *c = display_list_get_image_cache();
    if (c && w > 0 && h > 0 && !R->bad && R->nlayers > 0 && R->lay[0][0] == (uint32_t)w && R->lay[0][1] == (uint32_t)h) {
        /* (nothing drawn: an empty image still, for a filter that draws of itself) */
        if (R->nops == 0) {
            TgVecOp *o = vr_op(R);
            if (o) { o->op = TG_VEC_CLIP; o->layer = 0; o->clip = TG_VEC_NO_CLIP; o->out = (uint32_t)R->nclips++; }
        }
        size_t n = 0;
        uint8_t *b = R->bad ? NULL : vr_blob(R, &n);
        if (b) {
            char key[80];
            snprintf(key, sizeof key, "cyber-svggrp:%016llx:%dx%d", (unsigned long long)vr_hash(b, n), w, h);
            hd = image_cache_put_vec(c, key, w, h, b, n);
            free(b);
        }
        if (hd >= 0 && filter && svg_vec_filter_hook) { int h2 = svg_vec_filter_hook(filter, box, margin, w, h, hd); if (h2 >= 0) hd = h2; }
        if (hd >= 0 && mask && !strncmp(mask, "svgmask:", 8)) {
            /* (an SVG <mask> of the document's own (plutosvg render_element_grp): its content's luminance times
             * its alpha, the element's alpha multiplied by it) */
            int mh = atoi(mask + 8);
            SvgFxProg *P = mh >= 0 ? (SvgFxProg *)calloc(1, sizeof(SvgFxProg)) : NULL;
            if (P) {
                P->nops = 4;
                for (int k = 0; k < 4; k++) { P->ops[k].sub[2] = (float)w; P->ops[k].sub[3] = (float)h; P->ops[k].in2 = TG_FX_IN_NONE; }
                TgFxOp *o = &P->ops[0];
                o->op = TG_FX_IMAGE; o->in1 = TG_FX_IN_IMAGE | (uint32_t)mh;
                o->p[2] = (float)w; o->p[3] = (float)h;
                o = &P->ops[1];
                o->op = TG_FX_MATRIX; o->in1 = TG_FX_IN_RESULT + 0;
                o->p[15] = 0.2125f; o->p[16] = 0.7154f; o->p[17] = 0.0721f;
                o = &P->ops[2];
                o->op = TG_FX_COMPOSITE; o->in1 = TG_FX_IN_RESULT + 1; o->in2 = TG_FX_IN_RESULT + 0; o->p[0] = 1.0f;
                o = &P->ops[3];
                o->op = TG_FX_COMPOSITE; o->in1 = TG_FX_IN_SOURCE; o->in2 = TG_FX_IN_RESULT + 2; o->p[0] = 1.0f;
                int h2 = svg_render_put_fx(P, hd, w, h);
                free(P);
                if (h2 >= 0) hd = h2;
            }
        } else if (hd >= 0 && mask && svg_vec_mask_hook) { int h2 = svg_vec_mask_hook(mask, fill, stroke, view, space, w, h, hd); if (h2 >= 0) hd = h2; }
    }
    free(R->ops);
    free(R->tab);
    free(R);
    free(g);
    return hd;
}
static const plutosvg_rec_group_t g_rec_group = { grp_begin, grp_end };

/* (an SVG image's own filters, as the GPU's ops: img_filter_hook's) */
static int img_vec_filter(const char *value, const float box[4], int margin, int w, int h, int src)
{
    if (!t_img_doc) return -1;
    SvgFilterEnv env = { t_img_doc, img_flt_prop, img_flt_color, NULL, { 0, 0, 0, 1 }, true, NULL, { (float)margin, (float)margin }, NULL, NULL };
    SvgFxProg *P = (SvgFxProg *)malloc(sizeof(SvgFxProg));
    if (!P) return -1;
    int hd = svg_filter_compile(&env, value, box, 16.0f, w, h, P) ? svg_render_put_fx(P, src, w, h) : -1;
    svg_filter_prog_free(P);
    free(P);
    return hd;
}

bool svg_render_vec(const char *data, size_t len, int w, int h, uint32_t current_color,
                    int (*put_image)(void *ud, const uint8_t *rgba, int w, int h), void *ud,
                    uint8_t **out, size_t *out_len, int *out_w, int *out_h)
{
    *out = NULL;
    *out_len = 0;
    *out_w = *out_h = 0;
    if (root_viewbox_empty(data, len)) return false;
    plutosvg_document_t *doc = w > 0 && h > 0 ? load_in(data, len, (float)w, (float)h) : load(data, len);
    if (!doc) return false;
    plutovg_color_t cc;
    plutovg_color_init_rgba8(&cc, (int)(current_color >> 24), (int)(current_color >> 16 & 0xFF),
                             (int)(current_color >> 8 & 0xFF), (int)(current_color & 0xFF));
    VecRec *R = (VecRec *)calloc(1, sizeof(VecRec));
    if (!R) { plutosvg_document_destroy(doc); return false; }
    R->put_image = put_image;
    R->ud = ud;
    plutovg_recorder_t rec = { R, vr_layer, vr_fill, vr_clip, vr_image };
    /* (the root's background first, under what it draws) */
    R->has_bg = root_background(data, len, R->bg);
    HtmlDocument *fdoc = NULL;
    flt_begin(data, len, &fdoc);
    const plutovg_recorder_t *keep_rec = plutovg_recorder;
    plutovg_recorder = &rec;
    const plutosvg_rec_group_t *keep_grp = plutosvg_rec_group;
    plutosvg_rec_group = &g_rec_group;
    svg_vec_filter_fn keep_vf = svg_vec_filter_hook;
    if (fdoc) svg_vec_filter_hook = img_vec_filter;
    plutovg_surface_t *s = plutosvg_document_render_to_surface(doc, NULL, w > 0 ? w : -1, h > 0 ? h : -1,
                                                               &cc, NULL, NULL);
    plutovg_recorder = keep_rec;
    plutosvg_rec_group = keep_grp;
    svg_vec_filter_hook = keep_vf;
    flt_end(fdoc);
    plutosvg_document_destroy(doc);
    bool ok = s && !R->bad && R->nlayers > 0 && plutovg_surface_get_layer(s) == 0;
    int sw = s ? plutovg_surface_get_width(s) : 0, sh = s ? plutovg_surface_get_height(s) : 0;
    if (s) plutovg_surface_destroy(s);
    if (ok && R->nops == 0) {
        /* (nothing drawn: an image all the same, transparent) */
        TgVecOp *o = vr_op(R);
        if (o) { o->op = TG_VEC_CLIP; o->layer = 0; o->clip = TG_VEC_NO_CLIP; o->out = (uint32_t)R->nclips++; }
    }
    if (ok) {
        size_t n = 0;
        uint8_t *b = vr_blob(R, &n);
        if (b) {
            *out = b;
            *out_len = n;
            *out_w = sw;
            *out_h = sh;
        }
        ok = b != NULL;
    }
    free(R->ops);
    free(R->tab);
    free(R);
    return ok;
}
