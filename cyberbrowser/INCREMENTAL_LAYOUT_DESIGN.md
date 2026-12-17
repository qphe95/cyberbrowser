# Forced layouts that do only what changed

Status: proposal. Changes `css_layout.c` (tree keep, style pass, flow, post-passes) and the layout
query path in `browser/layout_api.c`. Copies Blink's dirty-bit model: a layout after a small DOM
change touches the changed elements, their ancestors and what their size affects, and nothing else.

## Why

Switching between Gemini chats, measured with the 5-switch sequence (`swm2.ps1`, 2026-12-08, after
b8208e7): chat 4 takes ~0.82 s, of which ~320 ms is 11 forced layouts (Gemini reads `offsetHeight`,
computed styles and `getBoundingClientRect` between DOM writes). Each costs 7–55 ms on a
~14,000-box page. In Chrome the same reads after the same small changes cost well under 1 ms each.

All 154 forced layouts of the five switches, by stage (`CYBER_LQ_PHASES=1`, `phsum.js`), 2.28 s:

| Stage | ms | Whole tree each run? |
|---|---|---|
| f: flow | 551 | yes: reused subtrees copied box by box (`flow_reuse_children`), two `boxes[]` snapshots |
| style (parallel) | 446 | yes: clean subtrees copied node by node (`style_copy_subtree`) |
| collect sheets / compile (cached) / parse (cached) | 338 | no, but memo lookups cost ~2 ms a run |
| restyle prepare | 142 | yes: ~15 per-node arrays, several full scans (`style_cache_prepare`) |
| tree build + setup (includes t: keep, t: build, t: remap) | 121 | yes: any child-list change rebuilds the tree (`layout_tree_carry`) and remaps every id |
| p: pseudo_attach, pa: * | ~155 | yes: pseudo boxes detached and attached again, orders rebuilt |
| p: animate, counters, text passes, anon tables, collapse borders, blockify, share styles | ~240 | yes: each starts with a full scan |
| s: box start, s: fonts, white space, f: begin/end, offsets | ~200 | yes: geometry reset for every box, then restored by reuse |

(Stages nest: "tree build + setup" contains the t: stages, and "t: style check" is measured from the same start as "t: keep"; the table lists only outer ones.) Nearly every stage scales with the page, not with the change. Gemini changes a child list in almost
every forced layout ("1 children", "6 children"), so almost every one also rebuilds the tree.

**Ceiling, measured.** A forced layout with no DOM change at all (Gemini, "animations moved") takes
7.2 ms: that floor is what the walks over unchanged boxes cost. Chat 4's layouts take 20-55 ms; one of
38 ms splits into flow 7.8, style 5.9, tree 2.6, restyle prepare 2.2, pseudo attach 1.8, element
features 1.4, sheets 1.1 and ~20 small stages of 0.3-0.9 ms each. Part of that is real work on the new
reply content (hundreds of new elements to style and lay out). A full implementation of this plan
should bring those layouts to roughly 3-10 ms: chat 4 from ~0.82 s to ~0.6 s. The remaining ~0.5 s
is JavaScript.

## How Blink does it

- **Dirty bits on nodes, propagated to the root.** A DOM change sets `needs-style-recalc` on the
  element (or invalidation sets decide which descendants), and `child-needs-style-recalc` on each
  ancestor. Layout has `needs-layout` / `child-needs-layout` (and `needs-positioned-movement` etc.).
- **Walks descend only into marked children.** Style recalc starts at the root and skips any child
  without a bit; so does layout. An unchanged subtree is not visited at all: its computed styles and
  its layout results stay where they are.
- **Layout results are cached on the box with the constraints they were computed under** (LayoutNG
  layout result cache): a box asked again with the same available size returns its cached fragment.
- **Size containment stops propagation**: a change inside a box whose size can't depend on it marks
  that box as the layout root for the change.
- **No per-layout whole-tree arrays.** The tree is persistent; state lives on the nodes.

## What carries over

Most of the inputs exist already (see the map in section 4): the mirror change log, the kept tree,
`attr_ids` / `child_ids` / `lattr_ids`, per-box style slots with versions, the flow record and its
clean test, and the query side's dirty regions and anchors. What is missing is the walk: decisions
are made by scanning dense per-node arrays, and reuse is done by copying. The plan is to turn the
existing clean tests into bits on the kept tree and make each pass skip unmarked subtrees.

## Plan

Each milestone stands alone, keeps the old path behind an env switch, and is gated on the Gemini
switch sequence (chat 3/4/5 times, forced-layout totals) plus screenshot equality with
`CYBER_FLOW_REUSE=0` (`swshots.ps1`), and on the YouTube replay and github.com load staying flat.

### I1. Child-list changes splice instead of rebuilding

Today any `HTML_MIRROR_CHILDREN` record sends the kept tree through `layout_tree_carry`: a full
build, index map and O(N) id remap. Instead, splice: for each changed parent, build the new
children's subtrees alone, unlink removed ones, and append the new nodes at the end of the node
array (indices of existing nodes stay; `layout_unsplice` / splice records already exist for pseudo
boxes). Preorder/postorder become linked (or rebuilt lazily only when a pass needs them in order).
Expected: most of the 121 ms of tree stages (~0.8 ms a layout), and stable indices across runs, which I3-I5 get simpler with.

### I2. Dirty bits on the kept tree

Per box: `style_dirty`, `child_style_dirty`, `layout_dirty`, `child_layout_dirty`, set from the
mirror log at keep time (attr/state changes: the element, or what `:has()` / sibling invalidation
already computes; child changes: the parent) and propagated to the root. Kept across runs; cleared
by the pass that handles them. Every later milestone reads these instead of scanning.

### I3. Style pass skips clean subtrees

`style_root_job` descends only into `child_style_dirty` children; a clean subtree's slots, custom
props and pseudo records stay as they are (no `style_copy_subtree`). Per-node arrays in
`style_cache_prepare` become sparse (the dirty list) or persistent on the context. The store notes
only restyled elements. Expected: most of the 446 + 142 ms.

### I4. Flow keeps clean boxes in place

Today flow resets every box's geometry ("s: box start"), lays out, and copies reused subtrees back
from a snapshot. Instead: a box whose `layout_dirty` and `child_layout_dirty` are clear, asked with
the same available width (and floats key) as last time, keeps its geometry and fragments in place;
the flow only moves it (its position, as Blink's layout results are relative). Drop the two
`boxes[]` snapshots and the per-run fragment copy into the record. Size boundaries (fixed-size,
`contain: size`, out-of-flow) stop `layout_dirty` propagating upward, as `lq_change_reach` already
reasons. Expected: most of the 551 ms plus box start/fonts/white space.

### I5. Post-passes from the dirty list

pseudo_attach, counters, text transforms, Arabic/Hangul, hyphens, anon tables, collapse borders,
animate, blockify, share styles, offsets: each runs over restyled boxes (and, for counters, from
the first changed counter scope on) instead of a scan of all. Pseudo boxes stay attached across
runs unless their owner restyled.

### I6. The query side

`lq_ensure`'s kept-path `dom_node_idx` remap and `lq_map_slots` after each layout become
incremental (stable indices from I1 make the remap unnecessary).

## Risks

- **Correctness is the whole risk.** Every missed dirty bit is a stale layout. Each milestone keeps a
  verify mode that runs the old full path after the new one and compares boxes (the style pass has
  `CYBER_STYLE_VERIFY`-style checks already; flow needs the same), run on Gemini, github.com,
  YouTube and Wikipedia before it is on by default.
- **Floats, margins collapsing through, intrinsic sizes, percentages and container queries** make a
  child's size depend on things outside it. These cases mark wider (the parent, or the formatting
  context root) rather than trying to be exact, as Blink does.
- **Stable indices** (I1) change an assumption many passes make (preorder index order). Audit each
  `for idx < n` loop that relies on order; most only need the set.

## Order and payoff

By measured payoff: I2 + I3 (style, ~590 ms with prepare) and I4 (flow, ~550 ms) first, then I5, then
I1 (tree, ~120 ms) and I6. The cached stylesheet lookups (collect sheets / compile / parse, ~340 ms,
~2 ms a layout) are a separate, cheaper fix to try first. If the whole plan
lands, a forced layout after a small change should cost about what the change touches: on Gemini,
11 forced layouts at ~1–3 ms instead of ~30, so chat 4 would drop from ~0.82 s by roughly 0.3 s.
The rest is Gemini's JavaScript (see `JS_PERF_DESIGN.md`).

## 4. Map of today's forced layout (2026-12-08)

- JS read (`js_offset_height` etc., layout_api.c) → `lq_metric` → `lq_query` → `lq_ensure`, which
  keeps the cached layout when the asked box is outside every dirty region and independent of every
  anchor (`lq_note_changes`, `lq_change_reach`, `lq_anchor_independent`); else
  `css_layout_run(&g_lq_layout, ...)`.
- `css_layout_run_in`: `layout_tree_keep` (carry on any child change) → `layout_apply_stylesheet`
  (sheets memo, `style_cache_prepare`, `style_count_dirty`, parallel style with
  `style_copy_subtree` for clean subtrees, store, merge, post-passes) → `css_layout_document`
  (box start, fonts, white space, `layout_flow_begin`, `layout_flow_job` with `flow_try` /
  `flow_reuse_children`, `layout_flow_snap`, `layout_flow_end`, offsets) → container-query /
  column-marker / first-line re-passes (`goto again`) → `remember_sizes`, `render_list_update`,
  then `lq_map_slots`.

## 5. Re-measured payoff (2026-12-08, later)

Chat 4's 12 forced layouts now total ~285 ms: flow 79, style 44, container-query re-pass ~20 (one
layout), tree 25, restyle prepare 24, and ~25 stages of 0.3-11 ms. A clean subtree already costs
little in the style pass (`style_copy_subtree`: a few stores per element, the slot kept when its
version matches, ~1-2 ms a layout across threads), so I2+I3 would save at most ~2 ms a layout
(~25 ms a chat-4 switch), not the ~590 ms the stage totals above suggested: most of the style time
is real restyling of the new reply's elements. The "subtrees of N boxes reused" counts in the [LQ]
lines are global counters that include the render layouts between forced ones, not repeated copies.
Chat 3 (~3.1 s) is ~2.2 s of Gemini's JavaScript; layout work cannot close its gap.

## 6. YouTube playlist switch (2026-12-11)

A switch (~12,500 boxes) runs ~50-70 forced layouts, median ~10 ms. Per layout, median (`CYBER_LPH_FROM` /
`CYBER_LPH_UNTIL` with console prefixes bracket a window and print every stage): flow 2.4, style (parallel)
0.65, restyle prepare 0.65, tree keep 0.9, box start 0.4, anon_tables 0.4, offsets 0.37, replaced 0.33,
blockify 0.31, animate 0.29, f: begin 0.27, pseudo_attach 0.21, white space 0.22, fonts 0.18, arabic 0.18,
f: end 0.18, and ~15 more at 0.05-0.15. Unlike Gemini, the changes are tiny: `CYBER_INC_LOG=1` shows the
regions a forced layout follows covering 1-16 boxes, or a single anchor (YouTube's description text, whose
expander takes its height from it). So here I4 and I5 are the payoff; I3 matters less.

**Exactness checker for every milestone:** `CYBER_LAYOUT_KEEP_VERIFY=2` lays each kept-tree layout out again
on a fresh tree and compares what shows: place and size of every box non-empty on either side, and its text
lines. Boxes under a moving animation, or moved by the compositor (slots, layers, painted at rest), are left
out. Baseline on a playlist switch: 625 layouts, 0 differ. (`=1`, the byte comparison, flags pointer
differences between equal styles and ~half of all layouts.)

## 7. Boxes kept in place: change stamps (2026-12-12)

After milestone 1 (9de1d19) a YouTube forced layout's median is ~6 ms, of which ~1.5 ms is copying 416-byte
box records over all ~12,500 boxes: box start clears every box, a reused subtree is copied back from the
snapshot (`*b = snap[oc]`) with its exit record (`C->exit[c] = R->exit[oc]`), and both snapshots copy every
box. Parents write into children after their calls without telling anyone, so nothing knows which boxes a
layout really changed. Routing every write through setters (~1,300 `ctx->boxes[...]` sites) is not needed:
what changes a box is a short list of operations, each stamped.

**Stamps.** `F->ev` counts snapshot events (two per layout). `wst[c] = F->ev` whenever an operation may change
box c: a reset (box start, or a lazy one), its own call (`layout_node_serial2`), a reuse that copies or shifts
it, `layout_offset_subtree`, and the post-flow passes where they change a value. A box whose stamp is no later
than the last snapshot of pass p (`F->sp_ev[p]`) still holds what that snapshot holds.

**Box start skips.** On an identity layout (kept tree, same indices, `P` mode) a box whose parent is clean is
not cleared: it keeps the last layout's final values and is marked unreset. When a box's call is not reused
(`flow_try` fails or is not tried), its unreset children are reset right then, before its layout touches
them; an inline child's subtree goes with it (its container's lines walk into it). `flow_begin` resets the
skipped boxes whose parent came out not clean. A reset keeps what the passes before flow wrote (font slot,
block-in-inline).

**Reuse in place.** `flow_reuse_children` copies `snap[c]` into box c only when the box was reset or written
since that snapshot; otherwise box c already holds it. A shift moves x, y (and what `layout_offset_subtree`
moves) in place, stamped.

**Snapshots and exits lazy.** The record buffers still swap each layout. Snapshot p copies box c only when
`wst[c]` is past `sp_ev[p]` or the buffer it writes (two layouts old) differs from the last one at c (a
per-box stamp of the layout that last changed it). Exit records the same. As built: per-box pair-equality
flags (eq1, eq2, eqx: both buffers hold the same bytes) instead of the per-buffer stamp, cleared when a
buffer is reallocated; the copies left are done in runs, one memcpy each.

**Post-flow moves put back.** The offsets pass (relative offsets, translations) moves boxes after the last
snapshot, so every translated subtree looked written each layout (~900 boxes on YouTube). It saves each
box's x, y, clamp_y and multicol places before its first move (and its stamp) and ends with an event of
its own; the next layout's settle puts back a box whose stamp is still that pass's, with its old stamp.
Exact values restored, no float round trip.

**Pseudo-element boxes** (index >= base_count) are made again with the tree each layout; one taken back from
the parked list at the index it had keeps its record (flow pkept) and is kept like any other box.

**Moved back where it was.** A container laid out again often places a reused child at a trial place and
then moves it (a grid's items: `layout_move_box` after the row pass), dragging its whole subtree through
`layout_offset_subtree` and back (~27,500 boxes a layout on Wikipedia's page grid). Every move saves the
box's place and stamp before its first move in a snapshot interval (`flow_sh_begin`); when the moves end
with x, y, clamp_y and the multicol places bit for bit as saved (`flow_sh_end`), the stamp is put back.
Any other write (`flow_wst_set`) drops the saved place. Exact by construction: it compares bytes.
Wikipedia replay, nothing changed: snapshots copy 55.8k -> 16.6k boxes, relayout ~31.7 -> ~28.3 ms.

**Post-flow fields.** `opacity_eff`, `rel_dx`, `rel_dy` and `LAYOUT_HAS_LAYOUT` are outputs of the passes after flow;
the passes rewrite them every layout and the checker leaves them out (print code reads HAS_LAYOUT during flow, so box start does not keep it).

**Off** (full path, as before): a rebuilt tree (indices moved), vertical writing modes, run-ins, ruby,
`CYBER_LAYOUT_INPLACE=0`. **Checks:** `CYBER_LAYOUT_INPLACE_VERIFY=1` compares every skipped copy with what
it skipped (box against snapshot; snapshot against the box at each snapshot event) and names the field;
`CYBER_LAYOUT_KEEP_VERIFY=2` compares the result with a fresh layout.

**Where in place stops on YouTube (2026-12-12, later).** In one playlist switch (73 layouts, `CYBER_LAYOUT_INPLACE_LOG=1`)
35 layouts follow a child-list change: the tree is built again, `ctx->flow_old` maps new indices to the record's,
and in place is off. Each copies every box into both snapshots (~22k box records) plus ~9.5k reuse copies; the
15 in-place layouts right after copy every snapshot too, until the pair-equality flags are set again. Of 1.25M
snapshot copies in the switch, ~1.06M come from these 50 layouts. Moving the records to the new indices at each
rebuild would copy about as much as it saves (six box arrays of n). What would pay is records at stable slots: the
record buffers, stamps and pair flags indexed by a slot that survives rebuilds (today's `flow_old` lookups read
through it; ~120 sites write `C->...[c]` by tree index), with only `ctx->boxes` in tree order, carried whole by
`layout_tree_carry`. Estimated ~30-40 ms per switch (~2%).

**Whole-tree passes, per-box reads.** After the copies, much of a Wikipedia relayout is passes that read each box's
large record or DOM node only to skip it (a cache miss per box). Cut so far: the offsets pass's canvas and
text-clip tests read hot bits (`HOT_CANVAS`, `HOT_CLIPTEXT`) instead of every box's node and style
(1.48 -> 0.73 ms a layout); Arabic joining walks only the block containers holding a box a run can start at
(`CYBER_ARJ_RANGES=0` off, `CYBER_ARJ_LOG=1` prints ranges and a hash of the rewritten text; same hashes on
ar.wikipedia either way). Its scan of every text box for Arabic is the rest (~1.3 ms on Wikipedia).

## 8. Subtree-only forced layouts: the YouTube switch, re-measured (2026-12-15)

Goal: a playlist switch in 1.0-1.3 s. The slow switches (~1.8 s) are one ~800 ms rAF task of YouTube's
scheduler that covers the moment the video passes 0.3 s; Chrome runs the same task in ~200 ms. In it,
forced layouts are ~20% (the rest: YouTube's JS ~45%, allocation/handles ~17%).

**Whole switch** (`CYBER_LPH_FROM="@@Y click next #2"`, `UNTIL="@@Y moving"`): 56 forced layouts, 526 ms.
Flow 125 (of it "fj: absolute" 96: YouTube's whole app is `ytd-app`, an absolutely positioned box, so
the page's flow runs inside that stage), style 65, tree build + setup 45, restyle prepare 45, t: keep
44, store 20, then ~30 stages of 5-19 ms each.

**Profile of the forced layouts** (switch sample, current build): of 394 samples, child-list changes
cost ~70: `mir_reorder` (the mirror's array put back in tree order, map rebuilt) 26, `layout_tree_carry`
20, the style document rebuilt 13, `layout_build_orders` 13. The style pass is 172.

**The description fitter** (YouTube's `ytd-text-inline-expander`: a new span, then `scrollHeight` of
`#snippet`, ~10-12 times a switch at ~9 ms each). Reproduced as an in-page bench (scratch `ypl/probe7b.js`:
60 x {new span; read scrollHeight} on the settled watch page, 8,190 elements): 6.6 ms a read, 5.9 ms of
it layout spread over ~60 stages of 0.05-1 ms; each visits every box (~17 ns a box, 12,800 boxes) even
though only the snippet changed.

**Why every stage is O(page):** the mirror's node array, the style document and the layout tree are
dense arrays kept in tree order; an inserted node shifts and renumbers everything after it, and every
per-node array is rebuilt. So the order of work:

1. **Stable indices (I1).** The mirror stops reordering: new nodes go to the end, indices never move;
   tree order is kept by the links (and a preorder list built lazily where a pass needs it). Then the
   style document and the layout tree splice the changed parents' children instead of rebuilding.
   Needs an audit of every reader that takes array order for tree order (sub_end ranges, `a < b`
   comparisons). Expected: ~70 ms a switch, and the base for the rest.
2. **Changed range per layout (I2).** With stable indices, the set of boxes a layout must touch is the
   changed subtrees plus ancestors; whole-tree stages (box start, fonts, white space, images, anon tables,
   animate, pseudo attach, blockify, replaced, offsets, snapshots) run over that set.
3. **Query-local layout (I6+).** A read inside one size-bounded subtree lays out that subtree alone.

Already tried today: forced layouts no longer restyle everything after one style-map flip (as frames
don't; `CYBER_LQ_MAPS_ALL=1` restores it). Exact (keep-verify 0 differ) but the layout after a flip still
reuses nothing (~33 ms), so little gained.

## 9. Stable box indices across child-list changes (2026-12-16)

**Why.** On the live YouTube playlist switch, layouts after a child-list change (the tree rebuilt by
`layout_tree_carry`) are ~120 of ~300 layouts over two switches and cost 8-10 ms each against ~5 ms for the
rest (`CYBER_LPH_SPLIT=1` with `CYBER_LPH_FROM/UNTIL`). The extra is the rebuild and everything keyed by
index starting over: `flow_old` remaps, in-place layout off, snapshots copied whole.

**What the changes are** (`CYBER_CARRY_LOG=1`, two switches, 104 rebuilds of ~11,700 boxes): 87 both add and
remove (~130 boxes each), 10 add only (~18), 7 remove only (~54); none moves a kept box out of tree order.
So ~99% of boxes could keep their index.

**Done so far.** The style document is spliced instead of rebuilt (`css_style.c styledoc_update`, keyed on
`HtmlDocument.index_gen`, bumped only by `mir_reorder`; `CYBER_STYLEDOC_SPLICE=0` off; checked by
`CYBER_STYLEDOC_VERIFY=1`): append layout on the replay bench 3.13 -> 2.70 ms, live rebuilt layouts 10.3 -> 9.7 ms.

**Plan.**
1. `layout_build_index_map` numbers boxes by the old tree where it can: a kept node (store id in the old
   `ids`) gets its old index, a new node takes a freed index (a removed box's), leftovers past the end.
   Then `flow_old` is the identity but for new boxes.
2. Index-order readers to audit (a subtree as the indices after it): `display_list.c subtree_end` /
   `last_base_child` (~20 callers; pseudo boxes past `base_count` are already handled apart), any
   `for (k = i + 1; k < end; k++)` walk. layout_api's query side and the style pass use preorder positions
   (`g_lq_pos/g_lq_end`, `at[]`, `pre_end`) and are fine.
3. In-place layout (section 7) with a mostly-identity map: new boxes' records stale, treated as written.
4. Checks: `CYBER_LAYOUT_KEEP_VERIFY=2` (35-37 pre-existing differences on a switch run),
   `CYBER_LAYOUT_INPLACE_VERIFY=1`, the replay bench's append scenario.

**Audit size (2026-12-16, later).** The tree build numbers boxes in preorder on purpose
(`layout_build_index_map`: "Layout and painting take a box's subtree to be the indices after it up to the next
box not under it"). The display list is built on that: masks, clip regions, opacity groups and canvas/contents
ranges are index ranges `[i, subtree_end(i))` tested by `mask_covers` (87 sites over `mask_start/mask_end`,
`reg_start/reg_end`, `grp_s/grp_e`, `ct_end`, `subtree_end`, `i + 1` ends in display_list.c), with pseudo boxes
past `base_count` mapped to their document box apart. Converting it means moving those ranges to preorder
positions (`tree.preorder` covers pseudo boxes after `layout_rebuild_orders`, which would also remove the
`base_count` special cases), plus finding index comparisons used as tree order (sort tiebreaks). Checking needs
paint comparisons (screenshots of YouTube/GitHub/Wikipedia before and after), since keep-verify compares boxes only.

**Checking tool (2026-12-16).** `CYBER_DL_HASH=1` prints each built display list's hash (raw bytes, and
`fields` = type/geometry/colour/flags only). On the deterministic replays (`tests/jit/replays.txt`, run as
replay.sh does) yt-home, yt-search, news-bbc and wiki-us give identical hashes run to run, so a range-to-position
conversion of display_list.c can be checked byte-for-byte there; yt-dQw4w9WgXcQ does not (frame count and fields
vary between identical runs), so the watch page needs screenshots. Script: scratchpad dlh.sh <exe> <out>.

**First step, concretely.** display_list.c build_display_list_impl: masks/regions/opacity groups/ct ranges are
(start box, end) with end = `subtree_end(i)` or `i + 1`, tested by `mask_covers`/`mask_covers_at`/direct `<`.
Give the pass a position array (preorder incl. pseudo boxes, from `tree.preorder`), make `subtree_end` return a
position end, `i + 1` ends `pos[i] + 1`, comparisons on `pos[i]`; `dl_subtree_union` walks `preorder[pos..end)`.
The four `base_count` special cases then go. With today's numbering output must hash identically.
Estimated gain of the whole stable-index project on the switch block: ~60-100 ms (layouts after inserts 9.7 -> ~5 ms).

**Step 1 done (2026-12-16, uncommitted): display list ranges in tree positions.** display_list.c `dl_positions`
builds per-build `t_pos`/`t_pend` from `tree.preorder` (all boxes, pseudo and anonymous too); `subtree_end` returns
a position end, `mask_covers`/`mask_covers_at` compare positions, `i + 1` ends are `DL_POS(i) + 1`,
`dl_subtree_union`/`dl_opacity_overlaps`/`paint_context`'s deep fallback walk `t_pre`. `DL_ON(ctx)` guards every use
(positions belong to the build's layout). `CYBER_DL_POS=0`: the old index ranges. Check: screenshots of yt-home,
yt-search, news-bbc identical; wiki-us identical in repeat runs (its screenshot itself varies ~1 run in 4). Hashes
differ on wiki-us by one known semantic: an inline rounded box's "own painting only" mask used to cover its pseudo
children (old mask_covers mapped them to their element), now only the box -- correct per CSS (no clip on an inline
with overflow visible), invisible there. Tools: CYBER_DL_HASH=1, CYBER_DL_DUMP=<path>.
Next: the paint order itself (`order`, `ol_later`, sort tiebreaks) and css_layout.c / layout_api.c / hit testing
for index-as-tree-order assumptions, then stable numbering in layout_build_index_map.

**Audit of index-as-tree-order (2026-12-16).** 23 sites; 18 break with non-preorder indices, 5 heuristic/fallback.
Most use one idiom for a subtree's end (`end = idx; while (end>=0 && next_sibling<0) end = parent; end = next_sibling or count`)
then `for (k = idx+1; k < end; k++)`: css_layout.c 34374 (layout_intrinsic_width spanner), 35673 (mc_tree_end, used by
mc_push_lines/_in, mc_push_walk), 38139/38172 (layout_multicol, mc_has_text), 38297 (text-box-trim), 56935/56964 (text-fit),
58949/58979 (layout_place_absolute inline CB fragments), 64052 (marker text top), 27198 (ruby <rt> scan), display_list.c 508
(background start overflow), 5765 (+5635 dl_no_text_between: text decorations first/last text). Order comparisons:
57873/57888 (static_in_ltr_run bidi neighbours), 57959 (layout_static_position `c < idx`), 58163/58272/58308 (anchor
collect "tree order", last anchor wins, `x > self`), 60451 ruby_col_cmp tiebreak. Also ~43 `base_count` doc-vs-pseudo
tests and the pseudo-pair arithmetic `(idx - base_count)/2` -- stable indices must keep document boxes below base_count
(e.g. new boxes in freed document slots only; a new box with no free slot forces a full renumber), and hot_sync only
refreshes i >= hot_n. Fine: hit testing (dom_api.c links), paint_walk/paint_sort_z, layout_api (g_lq_pos/end), style pass.
Fix pattern: a per-layout position array from tree.preorder (as display_list.c dl_positions) and loops over preorder.
Bug found and fixed in step 1: build_display_list_impl's blended-descendants loop mixed a position end with indices.

**Audit sites converted (2026-12-16 evening, uncommitted).** The css_layout.c and display_list.c range loops now walk
the links (`lt_next_in`/`lt_skip_in`/`lt_prev` in css_layout.c, `dl_next_in`/`dl_skip_in` in display_list.c), keeping
the old "document boxes only" sets with `k < base_count` filters; multicol's run ranges are (first box, stop box or -1);
`mc_tree_end`/`mc_desc_last` gone; the anchor list and its `x > self` use a tree-order position array built in
`layout_anchor_collect` (`g_anchor_pos`, saved/restored with the list). `layout_static_position`'s `c < idx` is a
"before idx among siblings" flag; text decorations' `o < i` is `o != i` (o is i or its ancestor). Left: ruby_col_cmp's
index tiebreak (heuristic), the layout_api CYBER_DUMP_KIDS debug dump, display_list fallback paths with DL_POS off.
Check: yt-home, yt-search, news-bbc hash identically to before; wiki-us dumps vary run to run in both builds today
(image handle order), screenshots fall in the same variants.

**Doubt about the payoff (2026-12-16).** youtube-playlist-switch memory (2026-12-14): a rebuild's tree mechanics are
~1.3 ms (rs ck 0.45, detach 0.18, build 0.24, remap 0.44); most of the rebuilt-vs-kept gap (9.2 vs 6.1 ms) is styling
and laying out the genuinely new nodes, which stable indices don't remove. So the 60-100 ms estimate above is an upper
bound; the likely gain is nearer the ~75 ms per window of tree mechanics plus whatever in-place layout recovers. Before
step 2, measure what in-place layout would skip on a rebuilt layout (CYBER_LPH_SPLIT stage table, rebuilt vs kept).

**Payoff re-measured, project shelved (2026-12-16 night).** Inside YouTube's long task (the ~700 ms timer task that
holds the switch) there are 11 forced layouts, 107-130 ms in all (CYBER_LQ_LOG=1, "took" lines between "@@Y moving"
and the task's load-trace line). What stable indices would remove from each rebuilt layout: the tree mechanics
(~1.3 ms, youtube-playlist-switch memory 2026-12-14) plus in-place layout's gain (~5% of a layout, section 7,
~0.5 ms), so at most ~2 ms x 11 = ~20 ms of the task. Not worth the remaining audit and renumbering; the link-walk
conversions (done) stay as harmless groundwork.
