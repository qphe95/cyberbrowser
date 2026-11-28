/* Shared styles: one read-only copy of each distinct LayoutStyle, which
 * every box with that style points at (css_layout.c interns each box's
 * style at the end of a style pass).  A box that a later pass restyles
 * gets a private copy to write into first (layout_style_own).
 *
 * Counted references: a style slot (LayoutContext.slot) or a parked
 * pseudo box holding a shared style owns one.  Interning, sweeping and
 * style_share_begin/end run on one thread at a time; references may be
 * dropped from the style pass's threads.
 *
 * CYBER_STYLE_RO=1: the shared styles are write-protected outside
 * style_share_begin/end, and each place that writes into one is reported
 * on stderr once ("[style-ro] ...") before the write is let through. */
#ifndef STYLE_SHARE_H
#define STYLE_SHARE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct LayoutStyle;

/* Whether p is (inside) a shared style. */
bool style_share_is(const void *p);
/* Open for interning; close again (sweeping the entries no one holds when enough piled up,
 * and write-protected under CYBER_STYLE_RO). */
void style_share_begin(void);
void style_share_end(void);
/* The shared copy of *s, with a reference for the caller (NULL: out of memory). */
struct LayoutStyle *style_share_intern(const struct LayoutStyle *s);
void style_share_ref(const struct LayoutStyle *s);
void style_share_unref(const struct LayoutStyle *s);
/* (a shared style still in use: not swept; CYBER_STYLE_CHECK) */
bool style_share_live(const void *p);
/* (live entries, bytes they take) */
void style_share_stats(size_t *live, size_t *bytes);

#endif
