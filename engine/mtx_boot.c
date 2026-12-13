// kgsws' ACE Engine / matryoshka
////
// Engine-side glue for the nested-instance host: boot it once, on the first
// frame, with real memory, then drive a small auto-switch policy so the
// machinery is live rather than inert.
//
// Boot is deferred to the first frame on purpose: by then the engine has taken
// over, Z_Init has run and screen_buffer is known, so the snapshot taken for
// depth 0 is a fully initialised frame state - which is the correct thing for a
// nested instance to inherit.
//
// A depth no longer runs a hand-written stub: it loads a real code image out of
// the WAD, into memory of its own, and runs it - through the reentrant loaders
// (ldr0N announces and hands off, ldr1n does the reading). See mtx_ldr.c.
//
// Evidence goes to a file (MTX.LOG) rather than stdout: once the engine takes
// over, Doom's stdout redirection stops being captured, so printf is not a
// usable probe. The engine's own doom_open/doom_write are.
//
// The policy here is a demo stand-in for real input. It switches into depth 1
// every MTX_DEMO_INTERVAL frames; binding this to a key is the remaining work.

#include "sdk.h"
#include "engine.h"
#include "doom_vars.h"
#include "utils.h"

/* The level's own identity: `map_lump` (this depth's map), and the WAD layer's
   lump lookup, for the per-level marker below. Included rather than redeclared:
   a `map_lump_name_t` that drifts from map.h is a silent miscompile. */
#include "map.h"
#include "wadfile.h"
#include "sound.h"		// sfx_id_by_name: Doom's own sound table, for the teleport

#include "context.h"
#include "dos_state.h"
#include "dos_alloc.h"
#include "dos_wire.h"
#include "mtx_sched.h"
#include "mtx_host.h"
#include "mtx_ldr.h"
#include "mtx_zone.h"
#include "mtx_hooks.h"
#include "mtx_params.h"
#include "mtx_boot.h"		// own declarations: the diagnostics below take &mtx_engine_alloc

/* A depth's ZONE. Was 256 KiB, and that is why a nested instance died in
   Z_Malloc with "failed on allocation of 29164 bytes" the moment its texture
   lookups started really reading lumps: Doom's own V_Init allocates its screens
   (192 KB of the 256 right there), and after that a 28 KB patch lump has nowhere
   to go. The root's own zone is ~8 MiB (Doom's default request), so a depth that
   is meant to run a real instance cannot be two orders of magnitude smaller.
   4 MiB is the starting figure; the host reports what the depth actually uses,
   so it gets confirmed or corrected from a live run. */
#define MTX_ZONE_PER_DEPTH  (4u * 1024u * 1024u)
/* A child's raw (non-zone) pool. See mtx_raw.h and the raw-allocation block
   further down: the zone was half of what a depth needs, this is the other
   half. 2 MiB against a measured 209,184 B single request - the pool logs its
   peak and the size of any refusal, so the figure is checked by a live run. */
#define MTX_RAW_PER_DEPTH   (2u * 1024u * 1024u)
/* SLICE LENGTH, in frames of the level that is running.
 *
 * 4, and the reason is no longer the key: it is that a level needs a RUN of frames
 * rather than one frame per lap, which is what makes its own motion visible in the
 * inset. Measured in the two-depth days: at 4-frame slices the outer view ran 13.8/s
 * and a depth's own animation 4.4/s; at 1 frame, 7.3/s and 8.7/s - so 4 is the better
 * outer view and 1 the better inner one. A ring pays a third of either per level,
 * which is the price of three levels instead of two.
 *
 * The key USED to be the reason and no longer is, which is worth recording because it
 * was a real measurement: with the old per-slice guard window, interval 1 made the
 * window permanent on both sides (every frame was a slice start) and not one switch
 * line appeared in a 30 s run. With the authority word there is no window, so a
 * one-frame slice is no longer fatal to the key - but 4 stays for the motion. */
#define MTX_DEMO_INTERVAL   4u

/* HOW MANY CHILDREN THE RING BOOTS. Two children make a three-level nest - the root
   plus two instances - which is what the ring needs to be a ring: with one child it
   is the two-body ping-pong it always was, and the wrap has nothing to close. Each
   child costs a full arena slot (see mtx_engine_reserve), so this number and the
   arena size are ONE decision, not two. */
#define MTX_RING_CHILDREN   2u

/* (There used to be two knobs here - a per-slice guard window during which the key
   was ignored, and a dead time after a toggle - and both are gone. They were
   band-aids for reading the key out of Doom's per-depth array, and the array has no
   single answer to give: see the block comment on mtx_key_auth, which keeps the
   measurement that killed them. Nothing replaces them: the authority word is exact,
   so there is no window to tune and no dead time to out-wait.) */

/* TEMPORARY (measurement): stack painting, to size MTX_STACK_SIZE from a number.
   See the code that paints and the code that scans it, further down. */
#define MTX_STACK_PAINT 0xC5C5C5C5u
static uint32_t mtx_stack_lo, mtx_stack_hi;
static uint32_t mtx_stack_painted;

/* Which code image depth 1 runs.
 *
 *  0 = the purpose-built guest. Proves the loader, the zone, the screen and the
 *      isolation paths without depending on an engine instance coming up. Shipped as
 *      the default, because it is the one that works.
 *  1 = the REAL engine image. The same loader and the same depth, but the entry is
 *      ACE's own `_start`, which relocates itself against the address it is handed,
 *      clears ITS OWN .bss (this depth's slot, not the root's) and calls ace_main.
 *
 * Set to 1 and the attempt gets a long way - see the README's "Entering the real
 * engine image" section. Measured state of it: the image loads, is entered with the
 * right register contract, and ace_main runs at depth 1 all the way into
 * init_render(), where the first LARGE raw allocation fails:
 *
 *     free DPMI after root Z_Init: 61440 B
 *     LOADER: Render memory allocation failed! (209184B)
 *
 * The root's Z_Init consumes all of DPMI except a 32 KiB reserve (60 KiB measured), so
 * a depth has no source for its raw - non-zone - allocations. The zone is per-depth;
 * the engine's doom_malloc is not. That is the next piece of work, not a bug in this
 * switch. */
#define MTX_CHILD_ENGINE_IMAGE 1

/* The code images the host loads. Both are reachable by name through ACE's own
   WAD layer - the descriptors LDR1 threw away on first boot were Doom's, and ACE
   rebuilt its own, which is what makes this lookup non-destructive. */
#define MTX_GUEST_LUMP  ((const uint8_t *)"MTXGUEST")
#define MTX_ACE_LUMP    ((const uint8_t *)"ACE_CODE")

/* Engine-side glue state. In mtx_hs so it is excluded from every guest
   snapshot: a restored `booted`/`frame_no`/`log_fd` would re-boot the host or
   truncate the log from inside a guest's frame. */
#define mtx_booted      (mtx_hs.booted)
#define mtx_boot_failed (mtx_hs.boot_failed)
#define mtx_child_live  (mtx_hs.child_live)
#define mtx_frame_no    (mtx_hs.frame_no)
#define mtx_log_fd      (mtx_hs.log_fd)
#define mtx_arena       (mtx_hs.arena)
#define mtx_arena_size  (mtx_hs.arena_size)
#define mtx_heaps       (mtx_hs.heaps)
#define mtx_screens     (mtx_hs.screens)

/*
 * ---- whose copy of the engine is this? -------------------------------------
 *
 * `mtx_hs` is the host's control state: one object in the ROOT engine's .bss,
 * excluded from every guest snapshot. A nested ENGINE instance is a relocated
 * COPY of the engine with its own .bss, so its `mtx_hs` is a different, empty
 * object - measured, and the reason a nested instance used to ask DPMI for its
 * raw memory while its own pool sat unused.
 *
 * The way out is the parameter block the host hands over in %ebp at the entry,
 * which the engine's own `_start` stores here (asm.S) after validating it. So:
 *
 *   mtx_params == 0   -> this IS the host. The depth is whatever the scheduler
 *                        is running, which is also correct for the GUEST path:
 *                        a guest reaches the host through its service table, so
 *                        it runs HOST code, and the host's scheduler knows.
 *   mtx_params != 0   -> a nested instance, with its own depth, zone, screen,
 *                        pool and log descriptor - all of them in host memory,
 *                        so the host can see the same accounting the instance
 *                        uses.
 *
 * THE BLOCK POINTER LIVES IN .data, NOT .bss, and that is not cosmetic. Measured:
 * an instance's .bss is cleared MORE THAN ONCE during its boot - the engine's own
 * entry is re-reached while the boot continues into Doom's code - and a pointer
 * held in .bss is wiped by the later clear, so the instance forgets what it is
 * halfway through starting up. .data survives it (which is also why `mainzone`,
 * a Doom variable, was still correct while this was not). The entry only ever
 * writes it when validation passes, so a re-entry with a stale %ebp leaves the
 * good value alone. `mtx_starts` counts the entries: the number is in the log.
 */
__attribute__((section(".data"))) void *mtx_params;
__attribute__((section(".data"))) uint32_t mtx_starts;

/* The ESP this image was FIRST entered on, captured before anything can move it.
   For a nested instance that is the stack the scheduler seeded for it (its own
   arena slot), and `mtx_engine_stack` hands it back to the entry so the boot
   continues on the depth's stack instead of on the root's. In .data for the same
   reason as `mtx_params` above: a later .bss clear must not lose it. */
__attribute__((section(".data"))) uint32_t mtx_entry_esp;

static mtx_depth_params_t *mtx_self(void);
static void mtx_depth_fault(uint32_t kind, const uint8_t *module, const uint8_t *text);
static void mtx_fault_install(void);
static uint32_t mtx_fault_policy(void);
static uint8_t mtx_ring_show(uint8_t d);
static uint32_t mtx_down_mask(void);
static void mtx_crash_inject(mtx_depth_params_t *me);
static void mtx_demo_child(void *arg);
static void mtx_log(const char *s);
static uint8_t mtx_glue_depth(void);

/*
 * THE RING: which framebuffer the screen-walls show.
 *
 * A level shows the NEXT live depth, and the deepest level wraps back to the root -
 * the modulo IS the wrap. That is what turns the nest into a cycle: without it the
 * ladder's last rung has nothing to show but blankness, and with it every level's
 * picture contains the whole nest, one lap older per frame.
 *
 * With two live depths this is EXACTLY the rule that was hardcoded here before (root
 * -> screens[1], a depth -> the root), which is what makes the change checkable
 * rather than a matter of opinion: the diegetic log of a two-depth run has to come
 * out identical, and it does (verify/trial_levels.sh compares them).
 *
 * A depth cannot read mtx_hs.screens[] itself: that array lives in the HOST's state
 * object and a nested instance has its own copy of that object, empty. So the host
 * hands it the pointer through the parameter block (screen_src), exactly the way it
 * already hands it the presentation buffer.
 */
static uint8_t mtx_ring_next(uint8_t d)
{
	uint8_t k;

	for(k = 1; k < MTX_MAX_DEPTH; k++)
	{
		uint8_t c = (uint8_t)((d + k) % MTX_MAX_DEPTH);

		if(mtx_alive(c))
			return c;
	}
	return d;                       /* nothing else live: nothing to show */
}

/*
 * WHO RUNS NEXT. Not the ring: the ring is what the screen-walls SHOW, and it
 * stays the ring. Which depth gets the machine is a separate question, and the
 * answer is weighted towards the one the viewer is in.
 *
 * The viewer sees one depth's frame, full screen, and that picture only changes
 * when that depth renders. A plain round robin gives it one slice in N, followed
 * by N - 1 slices of a frozen picture: at three depths the viewed picture changed
 * in bursts of 4 frames with 8 frozen ones between them. So the viewed depth takes
 * every other slice, and the others share the rest in turn - V, a, V, b, V, a ...
 * Every depth still runs; a nested view is a screen-wall, a fraction of the
 * picture, and it can afford the lower rate.
 *
 * Measured (verify/, this host, 3 depths, slice 4): the viewed depth 30.0 frames/s,
 * each other depth 15.2/s - against 12-16/s for every depth before. Shorter slices
 * are measured WORSE (slice 2: 18.3/s viewed, slice 1: 8.3/s): a switch still
 * compares the whole registered set, ~800-1,900 kcycles, more than half a frame.
 *
 * Host code: it runs in the root, and in the host service a depth hands back
 * through; its state is in mtx_hs, which no snapshot covers.
 */
static uint8_t mtx_sched_next(uint8_t cur)
{
	uint8_t v = mtx_hs.transport, o, k;

	if(v >= MTX_MAX_DEPTH || !mtx_alive(v))
		return mtx_ring_next(cur);
	if(cur != v)
		return v;

	o = mtx_hs.sched_other;
	for(k = 0; k < MTX_MAX_DEPTH; k++)
	{
		o = mtx_ring_next(o);
		if(o != v)
			break;
	}
	if(o == v)
		return v;		/* nobody else live: stay */
	mtx_hs.sched_other = o;
	return o;
}

uint8_t *mtx_world_screen(void)
{
	mtx_depth_params_t *p = mtx_self();
	uint8_t             next;

	if(p)
		return (uint8_t *)(uintptr_t)p->screen_src;

	next = mtx_ring_next(MTX_ROOT_DEPTH);
	if(next == MTX_ROOT_DEPTH)
		return 0;               /* no child yet: an empty screen, not garbage */
	return (uint8_t *)mtx_hs.screens[next];
}

/*
 * DIEGETIC RENDERING: one wall texture IS the other instance's screen.
 *
 * Two halves, on purpose. mtx_screen_seg_note (called from the seg loop) only
 * RECORDS, per screen column, where in the picture that column is; mtx_screen_paint
 * (called by render_player_view once the solid walls are done, before the sprites,
 * masked midtextures and weapon that may stand in front of the screen) fills the
 * columns from the other instance's framebuffer. It used to run at the frame hook,
 * once the frame was finished, and the picture was drawn over everything in front. The first version drew columns from inside the
 * seg loop, where Doom's clipping state is mid-flight, and a ylookup[] indexed with
 * an unclipped row is a wild address: measured, 112 writes outside video memory and
 * a black screen. Recording is a few multiplies per column; painting has every bound
 * in one place.
 *
 * THE PICTURE IS PLACED IN WALL SPACE, like a texture. It used to be placed in
 * SCREEN space - the frame stretched over the span of the marked columns, and each
 * column over its own VISIBLE height - and that is wrong as soon as the wall is not
 * one flat, fully visible rectangle: a screen made of several facets (MAP01's pipe)
 * came out as a row of misaligned rectangles, and a wall whose foot is hidden by a
 * step had the whole frame squeezed into what was left, so the bottom of the picture
 * (the gun, the status bar) was never where the wall's bottom is. So each column now
 * carries its position ALONG the linedef and, per pixel, the depth BELOW the ceiling,
 * from Doom's own projection; perspective and occlusion are then Doom's.
 *
 * The picture is a 4:3 TV centred on the wall, at most MTX_TV_H tall, with a dark
 * bezel around it - a long wall is a framed screen, not a frame stretched six times
 * its width. One linedef, one screen.
 */
static uint8_t  mtx_seg_top[320];
static uint8_t  mtx_seg_bot[320];
static uint8_t  mtx_seg_mark[320];
static int16_t  mtx_seg_u[320];		/* source column, or -1 for the bezel */
static int32_t  mtx_seg_v0[320];	/* source row at mtx_seg_top, 16.16 */
static int32_t  mtx_seg_vs[320];	/* source rows per screen row, 16.16 */
static uint32_t mtx_seg_cols;

#define MTX_BEZEL  5u			/* PLAYPAL: (27,27,27) */
/* The picture's largest height, and where its centre sits above the floor, in world
   units. Measured why a cap at all: a picture as big as the wall FILLS the view when
   the wall is big (MAP03's 768-unit wall), and then the ring's tunnel barely shrinks
   from one lap to the next, so content from many laps ago - the title screen of the
   boot - stays large in the middle of the picture. Twice a player's height. */
#define MTX_TV_H       112
#define MTX_TV_CENTER  64

static uint32_t mtx_isqrt(uint32_t v)
{
	uint32_t r = 0, b = 1u << 30;

	while(b > v)
		b >>= 2;
	while(b)
	{
		if(v >= r + b)
		{
			v -= r + b;
			r = (r >> 1) + b;
		} else
			r >>= 1;
		b >>= 2;
	}
	return r;
}

void mtx_screen_seg_note(uint32_t x, uint32_t yl, uint32_t yh, int32_t texcol)
{
	static const line_t *ln_c;
	static fixed_t ceil_c, floor_c;
	static int32_t len, u0, fw, uscale, v0, vscale;
	const line_t *ln;
	const sector_t *fs;
	int32_t u;
	int64_t d;

	/* Doom's clipping arithmetic is INPUT here, not something already validated. */
	if(x >= 320u || yl > 199u || yh > 199u || yh < yl || !curline)
		return;
	ln = curline->linedef;
	fs = curline->frontsector;
	if(!ln || !fs)
		return;

	/* the TV's geometry, once per wall (and again if a door or lift moves it) */
	if(ln != ln_c || fs->ceilingheight != ceil_c || fs->floorheight != floor_c)
	{
		int32_t dx = ln->dx >> FRACBITS, dy = ln->dy >> FRACBITS;
		int32_t h = (fs->ceilingheight - fs->floorheight) >> FRACBITS;
		int32_t fh;

		ln_c = ln;
		ceil_c = fs->ceilingheight;
		floor_c = fs->floorheight;
		len = (int32_t)mtx_isqrt((uint32_t)(dx * dx + dy * dy));
		if(len < 1 || h < 1)
		{
			len = 0;
			return;
		}
		/* 320x200 is shown at 4:3, and Doom's pixels are 1.2 times taller than
		   wide, so in world units the picture is 1.6 times as wide as it is tall */
		fh = h * 86 / 100;
		if(fh > MTX_TV_H)
			fh = MTX_TV_H;		/* a TV, not a cinema: see MTX_TV_H */
		fw = fh * 8 / 5;
		if(fw > len * 92 / 100)
		{
			fw = len * 92 / 100;
			fh = fw * 5 / 8;
		}
		if(fw < 1 || fh < 1)
		{
			len = 0;
			return;
		}
		u0 = (len - fw) / 2;
		/* centred at eye level or half the wall, whichever is lower, so a TV on a
		   tall wall is not up by the ceiling (the eye is 41 units up) */
		{
			int32_t c = h / 2 < MTX_TV_CENTER ? h / 2 : MTX_TV_CENTER;

			if(c < fh / 2)
				c = fh / 2;
			v0 = h - c - fh / 2;	/* from the ceiling */
		}
		uscale = (320 << 16) / fw;
		vscale = (200 << 16) / fh;
	}
	if(!len)
		return;

	/* along the line from v1: the texture column, less the sidedef's own offset */
	u = texcol - (curline->sidedef ? (curline->sidedef->textureoffset >> FRACBITS) : 0);
	u %= len;
	if(u < 0)
		u += len;
	u -= u0;
	mtx_seg_u[x] = (u >= 0 && u < fw) ? (int16_t)(((int64_t)u * uscale) >> 16) : -1;
	if(mtx_seg_u[x] > 319)
		mtx_seg_u[x] = 319;

	/* how far below the ceiling row yl is, in world units (16.16): Doom's own
	   projection, independent of how the texture is pegged */
	d = (int64_t)(fs->ceilingheight - viewz) + (int64_t)((int32_t)yl - centery) * (int64_t)dc_iscale;
	d -= (int64_t)v0 << FRACBITS;
	mtx_seg_v0[x] = (int32_t)((d * vscale) >> 16);
	mtx_seg_vs[x] = (int32_t)(((int64_t)dc_iscale * vscale) >> 16);

	mtx_seg_top[x] = (uint8_t)yl;
	mtx_seg_bot[x] = (uint8_t)yh;
	mtx_seg_mark[x] = 1;
	mtx_seg_cols++;
}

/*
 * Paint the recorded columns with the other instance's frame.
 *
 * No colormap: a screen is emissive, and one that darkened with distance would read
 * as a texture rather than as a picture. Writes go to THIS copy's framebuffer, so a
 * depth's own screens show up inside the picture that the previous depth's screen
 * shows - the nesting is visible from both sides. The inner loop is per PIXEL and
 * carries nothing that does not change per pixel; rows 0..199 of the column are
 * guaranteed by mtx_screen_seg_note, so the only test left is "inside the picture
 * or on the bezel".
 */
void mtx_screen_paint(void)
{
	const uint8_t *src = mtx_world_screen();
	uint32_t x, y, x0 = 0xFFFFFFFFu, x1 = 0u, done = 0;

	if(!mtx_seg_cols)
		return;

	if(screen_buffer)
	{
		uint8_t *dst = (uint8_t *)screen_buffer;

		for(x = 0; x < 320u; x++)
		{
			uint8_t *d;
			uint32_t h;

			if(!mtx_seg_mark[x])
				continue;
			if(x < x0)
				x0 = x;
			x1 = x;

			h = (uint32_t)mtx_seg_bot[x] - mtx_seg_top[x] + 1u;
			d = dst + mtx_seg_top[x] * 320u + x;
			if(!src || mtx_seg_u[x] < 0)
			{
				for(y = h; y; y--, d += 320u)
					*d = MTX_BEZEL;
			} else
			{
				const uint8_t *col = src + mtx_seg_u[x];
				int32_t v = mtx_seg_v0[x], vs = mtx_seg_vs[x];

				for(y = h; y; y--, d += 320u, v += vs)
				{
					uint32_t r = (uint32_t)(v >> 16);

					*d = r < 200u ? col[r * 320u] : MTX_BEZEL;
				}
			}
			done += h;
		}
	}

	for(x = 0; x < 320u; x++)
		mtx_seg_mark[x] = 0;
	mtx_seg_cols = 0;

	/* Evidence, sampled: a demo must not be claimable from a log that only says the
	   code exists.
	   The period is 30, not 300, because 300 was chosen when ONE depth had the whole
	   frame budget: in a ring each level gets a third of the frames, so a 30 s run
	   ends before any level's 300th frame and the log goes silent exactly when the
	   steady state begins. Measured: three levels, 30 s, three lines per level, all
	   from the first frames - while the children were still booting. */
	{
		static uint32_t frames;
		uint8_t buf[176];

		frames++;
		if(frames <= 3u || (frames % 30u) == 0u)
		{
			doom_sprintf(buf, (const uint8_t *)
			             "[MTX] diegetic: depth %u painted texture %u over screen x %u..%u "
			             "(%u pixels) src %s [frame %u]\n",
			             mtx_glue_depth(), mtx_screen_tex,
			             x0 == 0xFFFFFFFFu ? 0u : x0, x1, done,
			             src ? "yes" : "NONE", frames);
			mtx_log((const char *)buf);
		}
	}
}

/* ---------------------------------------------------------------------------
 * WHICH SURFACE IS A SCREEN, per level
 *
 * The number used to be the constant MTX_SCREEN_TEX (189 = PIPE4), measured as
 * the largest surface in the view the demo used to open on. That measurement is
 * still true and it is still the DEFAULT - but it is a property of ONE MAP, and
 * the ring's levels are different maps now: each level WAD plants its own screen
 * surface (verify/mkwadlevels.py) and records its name in a marker lump. A
 * hardcoded 189 in a map that does not contain PIPE4 paints nothing at all, and
 * the failure is invisible from outside: the log still says "diegetic: ... 0
 * pixels" for a level that simply has no such texture in view.
 *
 * So each depth resolves ITS OWN marker at level load and stores the resulting
 * texture index. The marker name is per level - MTXLEV00, MTXLEV01, ... - and
 * that is not decoration: with every level's WAD loaded, `wad_check_lump` searches
 * BACKWARD, so a single shared name would resolve to the LAST WAD loaded at every
 * depth, i.e. every level would read the deepest level's marker.
 *
 * A name that resolves to nothing keeps the default and SAYS SO in the log: the
 * one outcome that must not happen silently is a level that quietly stops being a
 * screen. Note the deliberate difference from ACE's own texture_num_check, which
 * reports "unknown texture" (numtextures - 1) rather than -1 - returning that
 * here would make every wall of a missing texture a screen.
 */
uint32_t mtx_screen_tex = MTX_SCREEN_TEX;

static int32_t mtx_tex_by_name(const uint8_t *name)
{
	uint64_t wame;
	uint32_t i;

	if(!numtextures || !textures || name[0] == 0 || name[0] == '-')
		return -1;

	wame = wad_name64(name);

	for(i = numtextures - 1; i > 0; i--)
		if(textures[i] && textures[i]->wame == wame)
			return (int32_t)i;

	return -1;
}

/* One `key=value` line out of the marker, without a printf-style parser: the
   marker is written by mkwadlevels.py, is plain ASCII, one field per line. */
static uint32_t mtx_marker_field(const uint8_t *txt, uint32_t len,
                                 const uint8_t *key, uint8_t *out, uint32_t cap)
{
	uint32_t i, k;

	for(i = 0; i < len; i++)
	{
		if(i && txt[i - 1] != '\n')
			continue;			/* only at the start of a line */
		for(k = 0; key[k] && i + k < len; k++)
			if(txt[i + k] != key[k])
				break;
		if(key[k])
			continue;			/* not this key */
		i += k;
		for(k = 0; k + 1u < cap && i < len && txt[i] && txt[i] != '\n'; k++)
			out[k] = txt[i++];
		out[k] = 0;
		return 1;
	}
	return 0;
}

/*
 * OPTION B: THE INSTANCE EXPLOITS ITSELF.
 *
 * Called from the level-load path (map.c), inside the level setup, BEFORE the
 * marker is read and before the map lump is looked up - so the WAD this call
 * appends can supply BOTH: the depth's own MTXLEV0d marker and the depth's own
 * MAPnn. Called from the DEPTH'S OWN copy of the engine, like the marker read
 * below it, so the file is opened, parsed and owned by the instance.
 *
 * What this changes, in one sentence: in option A the ROOT loaded every level
 * WAD once, from the command line (`-file level0.wad level1.wad level2.wad`), so
 * the levels existed as soon as the exploit did. Here the command line carries
 * only the WAD that bootstraps ACE, and a depth reaches its level by opening a
 * WAD ITSELF at its first level load - and every level WAD carries the exploit
 * lumps byte-identical (asserted by verify/mkwadlevels.py), so "depth 2 levels up"
 * means "depth 2 loaded the exploit again".
 *
 * THE RULE, AND WHY IT IS A TEST RATHER THAN A MODE. The depth adds its own WAD
 * only when its OWN marker is not in its lump table. With the level WADs on the
 * command line (option A) every depth's marker is already there, so this does
 * nothing and option A stays exactly what was measured; with only the bootstrap
 * WAD on the command line (option B) each depth finds its marker missing and
 * opens the file that has it. One command line is therefore the whole difference
 * between the two versions, and that is what makes their measurements
 * comparable.
 *
 * WHY THE TEST IS THE MARKER AND NOT THE MAP. It was the map first, and it was
 * wrong in a way worth recording: `MAP02` and `MAP03` are REAL MAPS IN
 * DOOM2.WAD, so "the map is already in the lump table" is true whether the depth
 * has anything of its own or not. Measured with `-file level0.wad` alone: every
 * depth answered "map MAP02 is already in the lump table", loaded the IWAD's own
 * MAP02 (lump index 17), reported "no MTXLEV01 marker", and painted 0 pixels -
 * the map name is not evidence that the level is the depth's. The marker is:
 * MTXLEV0d exists ONLY in level<d>.wad (verify/mkwadlevels.py asserts no WAD
 * carries a shared marker name), so it is the one name whose presence in the
 * table means "this depth's own file is loaded".
 *
 * And the map still has to be checked, from the other side: because the IWAD's
 * MAP02 is real, the level load would happily use IT unless the added copy wins
 * the backward search. So the add reports the map's index BEFORE and AFTER, and
 * a level whose map index did not move into the added range did not get its own
 * level even though the marker resolved.
 *
 * WHY THE FILENAME IS DERIVED AND NOT PASSED. `level<d>.wad` is the naming
 * convention `verify/mkwadlevels.py` writes and the command line used to carry,
 * and the depth can work it out from its own number exactly as it works out
 * `MAP%02u` from its own `startmap` - which is what it already does one line
 * further down in this file. A field in the parameter block would be a second
 * copy of the same convention, in a struct whose every field exists because the
 * instance CANNOT work the value out for itself. One digit on purpose: the
 * convention is `level0.wad`, not `level00.wad`, and a depth of 10 or more is
 * refused with a line in the log rather than silently asking for a file that
 * does not exist.
 *
 * WHAT AN ADD AT RUN TIME COSTS, AND IT IS NOT ONE THING. Adding a file at boot
 * is free for the engine: nothing has been built from the table yet. Adding one
 * in the middle of a level start has to catch up with three things that were
 * resolved while the table was smaller. All three were MEASURED as failures
 * before being handled, and each is documented where it is handled:
 *
 *   1. `lumpcache` (Doom's, indexed by lump number) has to grow with the table.
 *      `wad_add` documents that it never touches the cache, because during
 *      `wad_init` the cache does not exist yet; here it does. And the growth is
 *      guarded by PROVENANCE rather than by believing this code knows which
 *      context it is in: only the running depth's own pool may resize the array.
 *      Measured reason: Doom's data segment is shared through the per-depth
 *      snapshots, so `lumpcache` is a variable a DIFFERENT depth's pointer can be
 *      sitting in. Reaching it through the wrong pool would move or free another
 *      depth's memory. (This guard passed; the cache was the right array.)
 *   2. THE BACK-POINTERS. A moved cache is not a moved array: Doom caches a lump
 *      as `Z_Malloc(size, tag, &lumpcache[lump])`, so every cached block holds the
 *      ADDRESS OF ITS OWN ENTRY, and Z_Free uses it to clear that entry when the
 *      block dies. Moving the array without repointing leaves every block's
 *      back-pointer aimed at the old array, and the failure is not a crash in
 *      this function - it is `Z_CT at w_wad.c:510` several calls later, in Doom's
 *      W_CacheLumpNum, with a healthy-looking table and no lump-read failure. The
 *      repair and its two counts are in the code below; measured 536 entries, all
 *      536 repointed, 0 needing to be cleared.
 *   3. `map_info`. The level table is built at BOOT and each entry stores the lump
 *      NUMBER its map resolved to then, so the depth's own map is still recorded
 *      as the IWAD's copy of it and `map_get_info` falls through to the unnamed
 *      default. Measured as the difference nobody would look for: the same map,
 *      the same walls, but `gamemap 1` instead of `gamemap 2` - which carries the
 *      level number, the title lump, the sky, the music and the par time. So the
 *      table is re-resolved by name after the add.
 *
 * Everything else in the level start is index-free or re-read per level, which is
 * why the list stops at three: the marker, the map lump, the texture index and
 * the level's own data are all resolved AFTER this call.
 */
static uint32_t mtx_level_wad_depth;	/* the depth whose WAD question is settled */

void mtx_level_wad_add(const uint8_t *map_name)
{
	uint8_t file[16];
	uint8_t mark[12];
	uint8_t buf[240];
	uint32_t d = mtx_engine_depth();
	uint32_t before, lumps;
	mtx_raw_t *pool;
	int32_t ace, midx;
	int32_t map_before, map_after;

	/* The root's WAD came from the command line at boot - the exploit has to be
	   loaded before ACE exists at all - so the root adds nothing here, and its
	   level stays exactly what option A measured. */
	if(d == MTX_ROOT_DEPTH || d >= MTX_MAX_DEPTH)
		return;

	/* One answer per depth image: a level load is not a reason to ask again, and
	   a second copy of the same file would only shadow the first. */
	if(mtx_level_wad_depth == d)
		return;

	if(d > 9u)
	{
		mtx_log((const char *)
		        "[MTX] depth level: no own-WAD convention above depth 9\n");
		mtx_level_wad_depth = d;
		return;
	}

	doom_sprintf(file, (const uint8_t *)"level%u.wad", d);
	doom_sprintf(mark, (const uint8_t *)"MTXLEV0%u", d);

	/* THE TEST: this depth's own marker, which lives only in this depth's file
	   (see the block comment for why the MAP name is not the test). */
	if(wad_check_lump(mark) >= 0)
	{
		doom_sprintf(buf, (const uint8_t *)
		             "[MTX] depth %u level: own marker %s is already in the lump "
		             "table (command line); no own WAD added\n", d, mark);
		mtx_log((const char *)buf);
		mtx_level_wad_depth = d;
		return;
	}

	/* The file that should have it, added by THIS depth, from THIS depth. The
	   map's index is read on BOTH sides of the add: `map_before` is usually the
	   IWAD's own MAPnn - a real map, which is exactly why this has to be shown
	   rather than assumed. */
	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] depth %u level: own marker %s is NOT in the lump table; "
	             "adding its own WAD\n", d, mark);
	mtx_log((const char *)buf);

	map_before = map_name ? wad_check_lump(map_name) : -1;

	before = numlumps;
	wad_add(file);
	lumps = numlumps - before;

	/* THE CACHE IS NOT JUST AN ARRAY: it has INBOUND POINTERS.
	 *
	 * Doom caches a lump with `Z_Malloc(size, tag, &lumpcache[lump])`, and that
	 * third argument makes Z_Malloc store the block's own back-pointer in the
	 * entry (`block->user = &lumpcache[lump]`). Z_Free then uses it to CLEAR the
	 * entry when the block dies. So a cache that MOVES leaves every back-pointer
	 * aimed at the OLD array: the next free clears the old copy, the new copy
	 * keeps naming a dead block, and the next cache hit on that lump calls
	 * `Z_ChangeTag` on it.
	 *
	 * Measured, exactly that, and it is worth writing down what it looked like:
	 * the screen said `Z_CT at w_wad.c:510` with module idtech1, there was NO
	 * lump-read failure (no MTXW.LOG), the cache table was healthy (own pool,
	 * right size, the appended range zeroed) and `numlumps` was correct in the
	 * error probe's own record. `Z_ChangeTag` is the CACHE-HIT branch of Doom's
	 * W_CacheLumpNum - the failure is entirely about the back-pointers, and
	 * nothing about the add looks wrong from the table's side.
	 *
	 * So the move is repaired, and both halves are counted:
	 *   - a block whose back-pointer named the old array AT THE SAME INDEX is
	 *     re-pointed at the new one. The test is the pointer's VALUE, so a block
	 *     cached against somebody else's storage is left alone.
	 *   - an entry that names a block the zone no longer owns (id != ZONEID) is
	 *     CLEARED, because that is what Z_Free would have done for it had the
	 *     back-pointer still been valid - and it is the only outcome that is not
	 *     a guaranteed I_Error the next time that lump is asked for.
	 * The counts go in the log: "repaired 0, cleared 0" is the honest statement
	 * that the move happened to be harmless for this depth's cache.
	 */
	pool = mtx_engine_raw_pool();
	if(lumps && lumpcache && pool && mtx_raw_owns(pool, lumpcache))
	{
		void **old = lumpcache;
		uint32_t i, repaired = 0, cleared = 0;

		lumpcache = ldr_realloc(lumpcache, numlumps * sizeof(void *));

		for(i = 0; i < before; i++)
		{
			memblock_t *b;

			if(!old[i])
				continue;

			b = (memblock_t *)old[i] - 1;

			if(b->id != ZONEID)
			{
				lumpcache[i] = NULL;
				cleared++;
				continue;
			}

			if(b->user == &old[i])
			{
				b->user = &lumpcache[i];
				repaired++;
			}
		}

		memset(lumpcache + before, 0, lumps * sizeof(void *));

		doom_sprintf(buf, (const uint8_t *)
		             "[MTX] depth %u level: lumpcache moved %u -> %u: %u entries, "
		             "%u back-pointers repaired, %u cleared (block no longer in the zone)\n",
		             d, (uint32_t)(uintptr_t)old, (uint32_t)(uintptr_t)lumpcache,
		             before, repaired, cleared);
		mtx_log((const char *)buf);
	}

	/* THE LEVEL'S OWN DEFINITION TOO, and this half is not optional: it is what
	 * "the same level start" means.
	 *
	 * `map_info` is built at BOOT (setup_cluster/setup_episode for Doom 2's own
	 * maps, the ZMAPINFO parser for anything else) and every entry stores the
	 * lump NUMBER its map resolved to at that moment. In option A that number was
	 * already the level WAD's copy, because the WAD was loaded at boot. Here the
	 * WAD arrives after the table exists, so the entry still names the IWAD's
	 * MAP02 - and `map_get_info(map_lump_idx)` then finds NOTHING and the level
	 * falls back to `map_info_unnamed`. Measured, and it is not cosmetic: the
	 * depths reported `gamemap 1` where option A reported `gamemap 2`/`gamemap 3`,
	 * which is the levelhack that carries the level number, the title lump, the
	 * sky texture, the music and the par time. So the add moves the table onto the
	 * copy that now wins.
	 *
	 * The re-resolution is by NAME and uses the SAME backward search the level load
	 * itself uses - the old index's own name is read out of the table and looked up
	 * again - so an entry moves exactly when a later copy of its map shadows it,
	 * and an entry nothing shadowed stays where it was. Entries that never resolved
	 * (a Doom 1 episode name in a Doom 2 IWAD is -1) are left alone. */
	{
		uint32_t i, moved = 0;

		for(i = 0; i < num_maps; i++)
		{
			map_level_t *info = map_info + i;
			int32_t now;

			if(info->lump < 0 || info->lump >= (int32_t)numlumps)
				continue;

			now = wad_check_lump(lumpinfo[info->lump].name);
			if(now >= 0 && now != info->lump)
			{
				info->lump = now;
				moved++;
			}
		}

		doom_sprintf(buf, (const uint8_t *)
		             "[MTX] depth %u level: map_info re-resolved: %u of %u entries moved "
		             "onto the added copy (map %s now at %i)\n",
		             d, moved, num_maps,
		             map_name ? map_name : (const uint8_t *)"?",
		             map_name ? wad_check_lump(map_name) : -1);
		mtx_log((const char *)buf);
	}

	/* What the add brought in, read back through the SAME backward search the
	   level load will use: the exploit's own code lump (so this depth really did
	   load the exploit again), this depth's marker, and the map - whose index must
	   have MOVED into the appended range, or the level about to load is still the
	   IWAD's. */
	ace = wad_check_lump((const uint8_t *)"ACE_CODE");
	midx = wad_check_lump(mark);
	map_after = map_name ? wad_check_lump(map_name) : -1;

	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] depth %u level: added %s ITSELF: +%u lumps (now %u), "
	             "map %s %i -> %i (%s), ACE_CODE at %i, %s at %i, lumpcache %u\n",
	             d, file, lumps, numlumps,
	             map_name ? map_name : (const uint8_t *)"?", map_before, map_after,
	             (map_after >= (int32_t)before) ? "the added copy wins"
	                                            : "STILL THE EARLIER COPY",
	             ace, mark, midx, (uint32_t)(uintptr_t)lumpcache);

	mtx_log((const char *)buf);

	if(!lumps)
	{
		doom_sprintf(buf, (const uint8_t *)
		             "[MTX] depth %u level: own-WAD add of %s brought in NO lumps; "
		             "the level can only be what the command line loaded\n", d, file);
		mtx_log((const char *)buf);
	}

	mtx_level_wad_depth = d;
}

/*
 * Read this depth's level marker for the map being loaded. Called from the
 * level-load path (map.c), the only place that knows a level is being loaded at
 * all - and it runs in the DEPTH'S OWN copy of the engine, so a nested instance
 * resolves its own marker against its own texture list.
 */
void mtx_level_marker_read(const uint8_t *map_name)
{
	uint8_t name[9];
	uint8_t txt[192];
	uint8_t want[9], got[9];
	uint8_t buf[224];
	uint32_t d = mtx_engine_depth();
	uint32_t n;
	int32_t idx, tex;

	name[0] = 'M'; name[1] = 'T'; name[2] = 'X'; name[3] = 'L';
	name[4] = 'E'; name[5] = 'V';
	name[6] = (uint8_t)('0' + (d / 10u) % 10u);
	name[7] = (uint8_t)('0' + (d % 10u));
	name[8] = 0;

	want[0] = 0;
	got[0] = 0;

	idx = wad_check_lump(name);
	if(idx < 0)
	{
		doom_sprintf(buf, (const uint8_t *)
		             "[MTX] depth %u level: no %s marker; screen texture stays %u\n",
		             d, name, mtx_screen_tex);
		mtx_log((const char *)buf);
		return;
	}

	n = wad_read_lump(txt, idx, sizeof(txt) - 1u);
	txt[n] = 0;

	mtx_marker_field(txt, n, (const uint8_t *)"map=", want, sizeof(want));
	mtx_marker_field(txt, n, (const uint8_t *)"screen=", got, sizeof(got));

	tex = mtx_tex_by_name(got);

	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] depth %u level: marker %s: map=%s screen=%s; loading %s%s\n",
	             d, name, want, got, map_name,
	             (want[0] && map_name[0] && wad_name64(want) != wad_name64(map_name))
	                 ? "  <-- MARKER AND MAP DISAGREE" : "");
	mtx_log((const char *)buf);

	if(tex < 0)
	{
		doom_sprintf(buf, (const uint8_t *)
		             "[MTX] depth %u level: screen texture %s NOT FOUND; keeping %u\n",
		             d, got, mtx_screen_tex);
		mtx_log((const char *)buf);
		return;
	}

	mtx_screen_tex = (uint32_t)tex;

	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] depth %u level: screen texture %u (%s), default %u\n",
	             d, mtx_screen_tex, got, MTX_SCREEN_TEX);
	mtx_log((const char *)buf);
}

/*
 * The level is UP, at this depth, on THIS map. Called at the end of the level
 * setup, where `gamestate` becomes GS_LEVEL.
 *
 * This line is the per-depth map evidence: it has to come from INSIDE the depth.
 * A nested instance's `map_lump` lives in its own copy of the engine's .bss (its
 * image slot), which the host cannot read - while the ROOT's map_lump is the
 * host's, and reading that would say "every depth is on MAP01" no matter what the
 * instances are doing.
 */
void mtx_level_report(void)
{
	uint8_t buf[192];

	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] depth %u level UP: map %s (index %i) gamemap %u screen tex %u\n",
	             mtx_engine_depth(), map_lump.name, map_lump_idx,
	             gamemap, mtx_screen_tex);
	mtx_log((const char *)buf);
}

/*
 * Called from the engine's entry (asm.S) with the value it was handed in %ebp,
 * before ace_main runs. See mtx_params.h for what the block is and asm.S for why
 * the store happens here rather than there.
 *
 * A ROOT boot reaches this too, with whatever the ACE loader left in %ebp (a
 * Doom code address, since that is what the loader last put there) - and the
 * block can NOT be recognised by address: the blocks live in the HOST's mtx_hs,
 * while a nested instance's own `&mtx_hs` is a different object at a different
 * address, so a range test against it would reject the very block being handed
 * over. Measured, not assumed. So the test is on the block's own contents, and
 * it is two fields that must agree with each other: the magic word, and the
 * block's address written inside it. A stray code address satisfies neither, and
 * it is readable, so the test cannot fault on it.
 */
void mtx_params_adopt(uint32_t candidate)
{
	mtx_depth_params_t *p;

	/* Incremented before any test: "how many times was this image entered" is
	   evidence about the boot, and a rejected candidate is still an entry. */
	mtx_starts++;

	if(!candidate)
		return;

	p = (mtx_depth_params_t *)(uintptr_t)candidate;
	if(p->magic != MTX_PARAMS_MAGIC)
		return;
	if(p->self != candidate)
		return;

	/* Only ever overwrite with something verified: this runs again on every
	   re-entry, and a stale %ebp must not wipe a good block. */
	mtx_params = p;

	/* The stack this image was entered on, taken HERE - before ace_main, before
	   the jump back into Doom's startup, i.e. before anything in this image can
	   move ESP - and only on the first entry, so a later re-entry (which the
	   .bss note above says really happens) cannot replace the seeded stack with
	   whatever ESP is by then. Only a validated block sets it, so the root -
	   whose %ebp is whatever the ACE loader left there - never claims one. */
	if(!mtx_entry_esp)
	{
		uint32_t sp;
		uint8_t msg[96];

		__asm__ __volatile__("mov %%esp, %0" : "=r"(sp));
		mtx_entry_esp = sp;
		doom_sprintf(msg, (const uint8_t *)
		             "[MTX] d%u entered on stack %u (first entry, kept)\n",
		             (uint32_t)p->depth, sp);
		mtx_log((const char *)msg);
	}
}


/*
 * TEMPORARY: which memory is this copy running its stack on?
 *
 * Measured: the two depths END UP on the same stack memory (Doom's stack region),
 * which is what lets the running depth's frames overwrite the suspended depth's
 * frames and turns a resume into a wild jump. The planner already reserves 64 KiB
 * per depth in the arena, and the FIRST entry into a depth really does run there,
 * so something during the boot moves ESP. This prints ESP from inside the depth at
 * named stages: the first stage whose ESP is no longer in the depth's own arena
 * slot (`[MTX] stack pool ...` in the boot log gives the slot's bounds) is the
 * stage that moved it.
 */
void mtx_esp_probe(const uint8_t *tag)
{
	uint32_t sp;
	uint8_t buf[128];
	mtx_depth_params_t *p = mtx_self();

	__asm__ __volatile__("mov %%esp, %0" : "=r"(sp));
	doom_sprintf(buf, (const uint8_t *)"[MTX] d%u esp at %s: %u\n",
	             p ? (uint32_t)p->depth : (uint32_t)mtx_depth(), tag, sp);
	mtx_log((const char *)buf);
}


/*
 * The stack the continued boot must run on.
 *
 * ACE's entry ends by setting ESP to `doom_data_segment + 0x85BF4` (Doom's own
 * stack, inside Doom's data segment) before jumping back into Doom's startup -
 * which is right for the ROOT: ACE was entered from inside Doom's startup, on
 * that very stack. It is wrong for a nested instance. Its ACE image is entered on
 * the stack the scheduler seeded for it (the arena slot reserved per depth), and
 * that line then throws the depth's stack away and puts the depth on the ROOT's
 * stack. Both depths then execute on the same memory, each one's frames
 * overwriting the other's suspended frames - measured: the suspended depth's
 * saved frame held Doom-ish words with no return address into the engine, while
 * its own live frame held its arena pointers, and the resume jumped to nothing.
 *
 * So an instance keeps the stack it was entered on (captured once, at its first
 * entry, in .data so a later .bss clear cannot lose it) and the root keeps the
 * arithmetic it has always used.
 */
uint32_t mtx_engine_stack(void)
{
	mtx_depth_params_t *p = mtx_self();

	if(p && mtx_entry_esp)
		return mtx_entry_esp;

	return doom_data_segment + 0x00085BF4u;
}

static mtx_depth_params_t *mtx_self(void)
{
	mtx_depth_params_t *p = (mtx_depth_params_t *)mtx_params;

	/* The entry already validated, but this pointer is read on every
	   allocation: a second check costs four comparisons and turns a corrupt
	   block into "no block" instead of a wild pointer. */
	if(!p || p->magic != MTX_PARAMS_MAGIC)
		return 0;
	if(p->self != (uint32_t)(uintptr_t)p)
		return 0;
	if(p->depth == MTX_ROOT_DEPTH || p->depth >= MTX_MAX_DEPTH)
		return 0;
	if(!p->zone || !p->raw)
		return 0;
	return p;
}

/* The depth whose engine-side glue is running: an instance's own, or the
   scheduler's for host code. */
static uint8_t mtx_glue_depth(void)
{
	mtx_depth_params_t *p = mtx_self();

	return p ? (uint8_t)p->depth : mtx_depth();
}

/* Fill depth `d`'s parameter block from the host's own state. Everything in it
   is an address or a value the HOST already holds, so the instance can neither
   invent nor lose track of any of it - including the pool, whose counters live
   in host memory and are therefore readable from both sides. */
static void mtx_params_fill(uint8_t d)
{
	mtx_depth_params_t *p = &mtx_hs.params[d];

	p->magic      = MTX_PARAMS_MAGIC;
	p->self       = (uint32_t)(uintptr_t)p;
	p->depth      = d;
	p->log_fd     = mtx_log_fd;
	p->zone       = mtx_hs.heaps[d];
	p->zone_bytes = MTX_ZONE_PER_DEPTH;
	p->screen     = mtx_hs.screens[d];
	p->raw        = &mtx_hs.raw[d];
	/* The host's own frame service. A depth hands the frame back by calling
	   THIS, not its own copy: the contexts, the registries and the switch live
	   in the host's state object, and this function's address is in the host's
	   image, so every reference inside it resolves to the host's globals. A depth
	   could not do it with its own copy of the same code - that copy's `mtx_hs`
	   is a different, empty object (the whole reason this block exists). */
	p->host_yield = mtx_host_take_frame;
	/* WHERE THE KEY AUTHORITY IS. The depth cannot find the host's state object -
	   its own `mtx_hs` is a different, empty one - so the address travels here,
	   exactly like the raw pool and the screen. Filled for every depth, including
	   depth 0's own block, because a block is a block. */
	p->key_auth = (uint32_t)(uintptr_t)&mtx_hs.key_state;
	p->keys = (uint32_t)(uintptr_t)mtx_hs.keys;
	/* The host's fault service and the crash key's authority, for the same reason
	   as the frame service and the key authority above. */
	p->host_fault = mtx_depth_fault;
	p->crash_auth = (uint32_t)(uintptr_t)&mtx_hs.crash_key;
}

/* The pool the CALLING code must allocate from. Host code uses the pool of the
   depth the scheduler runs; an instance uses the pool its block names. */
static mtx_raw_t *mtx_self_pool(void)
{
	mtx_depth_params_t *p = mtx_self();

	return p ? p->raw : &mtx_hs.raw[mtx_glue_depth()];
}

/* Public: the pool the calling code allocates from, for diagnostics that need to
   report what the pool itself thinks happened. */
mtx_raw_t *mtx_engine_raw_pool(void)
{
	return mtx_self_pool();
}

/* TEMPORARY: record a lump-cache call with an index that cannot be valid, so the
   caller and the table it came from are identified rather than guessed at.
   Carries MTX_FRAME_TICK_ABI because its callers are ACE hook functions declared
   regparm(2)/no_caller_saved_registers: a plain C function called from one of
   those breaks Doom's assumption that eax/ecx/edx survive. Everything it calls
   (doom_open/doom_write/doom_close) carries the same contract. */
void MTX_FRAME_TICK_ABI mtx_lump_probe(uint32_t site, uint32_t idx, uint32_t value,
                                       uint32_t aux)
{
	uint32_t v[8];
	int32_t fd;

	v[0] = 0x4D54584Cu;				/* 'MTXL' */
	v[1] = site;
	v[2] = idx;
	v[3] = value;
	v[4] = numlumps;
	v[5] = aux;
	v[6] = mtx_hs.cur;				/* the scheduler's view, read directly */
	v[7] = 0x4D54584Cu;
	fd = doom_open_WR("MTXL.LOG");
	if(fd >= 0)
	{
		doom_write(fd, v, sizeof(v));
		doom_close(fd);
	}
}

/* TEMPORARY: record an absurd allocation request with the address it was made
   from, so the caller is identified rather than guessed at. */
void mtx_alloc_probe(uint32_t size, uint32_t caller, uint32_t self)
{
	uint32_t v[8];
	int32_t fd;

	v[0] = 0x4D545841u;				/* 'MTXA' */
	v[1] = size;
	v[2] = caller;
	v[3] = self;
	v[4] = numlumps;
	v[5] = (uint32_t)(uintptr_t)mainzone;
	v[6] = mtx_hs.cur;
	v[7] = 0x4D545841u;
	fd = doom_open_WR("MTXA.LOG");
	if(fd >= 0)
	{
		doom_write(fd, v, sizeof(v));
		doom_close(fd);
	}
}

/* Public form of mtx_glue_depth(). The engine's own init branches on it (Z_Init:
	 a nested instance must build its zone in its slot instead of walking DPMI),
   and it has to agree with what the allocator uses - one answer, one place. */
uint8_t mtx_engine_depth(void)
{
	return mtx_glue_depth();
}

/* TEMPORARY: what led to the error screen. hook_bluescreen jumps here with
   I_Error's own arguments still on the stack, so the words above them are the
   frames of whoever called I_Error - which is exactly what is not known: the
   screen says an index was out of range, not who passed it.
   A plain C function on purpose: the asm caller pushes its arguments, so this
   must NOT carry MTX_FRAME_TICK_ABI (that is regparm(2), i.e. arguments in
   eax/edx). Addresses are resolved offline - an ACE address against the engine
   ELF, a Doom address as an offset from doom_code_segment, which is why both
   bases are recorded. */
void mtx_error_probe(uint32_t esp, uint32_t ret, uint32_t fmt, uint32_t value)
{
	uint32_t v[32];
	int32_t fd;
	uint32_t i;

	v[0] = 0x4D545853u;			/* 'MTXS' */
	v[1] = esp;
	v[2] = ret;					/* where I_Error was called from */
	v[3] = fmt;					/* the message the caller passed */
	v[4] = value;				/* its first argument */
	v[5] = (uint32_t)mtx_engine_depth();
	v[6] = numlumps;
	v[7] = doom_code_segment;
	v[8] = doom_data_segment;
	v[9] = ace_segment;
	v[10] = (uint32_t)(uintptr_t)lumpinfo;
	v[11] = (uint32_t)(uintptr_t)mainzone;
	for(i = 0; i < 20; i++)
		v[12 + i] = ((const uint32_t *)(uintptr_t)esp)[i];

	fd = doom_open_WR("MTXS.LOG");
	if(fd >= 0)
	{
		doom_write(fd, v, sizeof(v));
		doom_close(fd);
	}
}

/* TEMPORARY: where the texture loop STARTS. Upstream ACE's tex_init_data()
   declares its loop counter uninitialised (`for(uint32_t i; i < tmp_count; i++)`,
   commit "new texture loading"), so where it starts is whatever the register
   happened to hold. That is the difference between a depth that renders and one
   that does not: a start index past the end skips every texture's lookup, and a
   start index inside garbage calls R_GenerateLookup on a texture that is not
   there. One line per engine copy, into a file named for the depth. */
void MTX_FRAME_TICK_ABI mtx_tex_probe(uint32_t first, uint32_t count)
{
	static uint8_t done;
	uint32_t v[8];
	int32_t fd;
	char name[12] = "MTXT0.LOG";
	uint8_t d = mtx_glue_depth();

	if(done)
		return;
	done = 1;

	name[4] = (char)('0' + (d % 10));
	v[0] = 0x4D545854u;			/* 'MTXT' */
	v[1] = first;
	v[2] = count;
	v[3] = numtextures;
	v[4] = (uint32_t)d;
	v[5] = (uint32_t)(uintptr_t)textures;
	v[6] = (uint32_t)(uintptr_t)mtx_self();
	v[7] = 0x4D545854u;
	fd = doom_open_WR(name);
	if(fd >= 0)
	{
		doom_write(fd, v, sizeof(v));
		doom_close(fd);
	}
}

/* TEMPORARY: what count_textures() actually read. A nested instance's snapshot
   starts as a clone of the root's finished state, so anything the loader does not
   reset can carry over; and if the texture COUNT doubles, the loop in
   tex_init_data walks past the end of textures[] and hands R_GenerateLookup
   memory that is not a texture - which is the out-of-range lump index seen on the
   error screen. Records the two lumps it looked up, their headers, the names it
   looked up them BY, and the two counts it added. */
void MTX_FRAME_TICK_ABI mtx_texcount_probe(uint32_t t1, uint32_t t2, uint32_t idx1, uint32_t idx2)
{
	uint32_t v[24];
	int32_t fd;
	char name[12] = "MTXC0.LOG";
	uint8_t d = mtx_glue_depth();

	name[4] = (char)('0' + (d % 10));
	v[0] = 0x4D545843u;			/* 'MTXC' */
	v[1] = (uint32_t)d;
	v[2] = t1;
	v[3] = t2;
	v[4] = idx1;
	v[5] = idx2;
	v[6] = (idx1 >= 0) ? lumpinfo[idx1].size : 0;
	v[7] = (idx1 >= 0) ? lumpinfo[idx1].offset : 0;
	v[8] = (idx1 >= 0) ? (uint32_t)lumpinfo[idx1].fd : 0;
	v[9] = (idx2 >= 0) ? lumpinfo[idx2].size : 0;
	v[10] = (idx2 >= 0) ? lumpinfo[idx2].offset : 0;
	v[11] = (idx2 >= 0) ? (uint32_t)lumpinfo[idx2].fd : 0;
	v[12] = *((const uint32_t *)dtxt_texture1);
	v[13] = *((const uint32_t *)(dtxt_texture1 + 4));
	v[14] = *((const uint32_t *)dtxt_texture2);
	v[15] = *((const uint32_t *)(dtxt_texture2 + 4));
	v[16] = *((const uint32_t *)dtxt_pnames);
	v[17] = *((const uint32_t *)(dtxt_pnames + 4));
	v[18] = (uint32_t)numlumps;
	v[19] = (uint32_t)(uintptr_t)lumpinfo;
	v[20] = 0;					/* reserved */
	v[21] = 0;					/* reserved */
	v[22] = (uint32_t)(uintptr_t)mtx_self();
	v[23] = 0x4D545843u;

	fd = doom_open_WR(name);
	if(fd >= 0)
	{
		doom_write(fd, v, sizeof(v));
		doom_close(fd);
	}
}

/*
 * Reserve the arena for the nested instances. MUST run before ACE's Z_Init takes
 * the rest of RAM: Z_Init walks dpmi_get_ram() down until malloc succeeds, i.e.
 * it consumes everything except a 32 KiB reserve, so an arena requested later
 * can never be satisfied. This is called from the top of Z_Init.
 */
void MTX_FRAME_TICK_ABI mtx_engine_reserve(void)
{
	/* Sized for what is actually wanted rather than for the depth ceiling: the
	   root plus the instances THIS video needs. A depth costs
	   snapshot + zone + screen + stack + image + raw (MTX_ZONE_PER_DEPTH and
	   MTX_RAW_PER_DEPTH are the two biggest terms), i.e. ~7.2 MiB each, so two
	   depths need ~14.5 MiB and 20 leaves the pair room to spare while the root
	   still gets the rest of DPMI for its own zone.

	   RAISED to 28 for the RING. Three levels (the root plus two instances) cost
	   ~21.6 MiB, and the planner takes the FLOOR of the division, so at 20 it
	   plans two depths and refuses the third at mtx_push time. The ladder below
	   keeps the pair working wherever 28 cannot be had, so a smaller machine
	   loses the ring rather than the nest. */
	static const uint32_t sizes[] = {28u, 24u, 20u, 16u, 0u};	// MiB
	uint32_t i;

	/* A nested depth reaches this too: its ACE image runs ace_main, which calls
	   Z_Init. The arena belongs to the MACHINE, not to a depth - the root has
	   already claimed it, so a second claim must be a no-op. Re-claiming would
	   fail (the memory is gone) and a depth would silently get a smaller arena
	   than the one the planner budgeted against. */
	if(mtx_hs.arena)
		return;

	/* A nested INSTANCE must never claim an arena either: it already IS one,
	   and asking DPMI for 8 MiB it does not have would eat the little the root
	   left behind. Its parameter block is how it knows. */
	if(mtx_self())
		return;

	/* mtx_hs is zero-filled, so the "log not open yet" sentinel - which used to
	   come from a static initialiser - has to be set explicitly. Runs before any
	   mtx_log() call. */
	mtx_log_fd = -1;

	for(i = 0; sizes[i]; i++)
	{
		mtx_arena = doom_malloc(sizes[i] * 1024u * 1024u);
		if(mtx_arena)
		{
			mtx_arena_size = sizes[i] * 1024u * 1024u;
			break;
		}
	}

	// stdout is still captured this early, so this line shows up in the log
	doom_printf("[MTX] reserved %u MiB for nested instances\n",
	            mtx_arena ? (mtx_arena_size / 1024u / 1024u) : 0u);
}

// no libc in here: length by hand
//
// A nested instance logs into the HOST's file rather than opening its own: DOS
// descriptors are process-wide, so the descriptor in its parameter block writes
// to the same MTX.LOG at the same offset, and the instance's own view of what it
// did lands in one place with the host's. (Without that, an instance's
// `mtx_log_fd` is its own zeroed .bss and the whole of its boot is silent.)
static void mtx_log(const char *s)
{
	mtx_depth_params_t *sp = mtx_self();
	const char *p = s;
	uint32_t n = 0;
	int32_t fd = sp ? sp->log_fd : mtx_log_fd;

	if(fd < 0)
	{
		if(sp)
			return;			/* an instance never opens its own */
		mtx_log_fd = doom_open_WR("MTX.LOG");
		fd = mtx_log_fd;
	}
	if(fd < 0)
		return;

	while(p[n])
		n++;
	doom_write(fd, (void *)s, n);
}

/* The zone layout the nested side builds must be byte-for-byte the one Doom's
   Z_Malloc walks. mtx_zone.h mirrors engine.h (the same way ldr1n.h mirrors
   lumpinfo_t) because it also has to build on the host, where engine.h does not
   exist. So assert the mirror rather than trust it: a drift in engine.h becomes a
   compile error instead of a corrupted heap at runtime. */
typedef char mtx_zone_layout_must_match[
	(sizeof(mtx_memzone_t)  == sizeof(memzone_t)
	 && sizeof(mtx_memblock_t) == sizeof(memblock_t)) ? 1 : -1];

/* The hook classification mirrors engine/utils.h's HOOK_ enum and its 12-byte table
   (mtx_hooks.h has to build on the host too). Assert the mirror: a drift would make a
   depth save and restore the wrong number of bytes at a patch site, which is memory
   corruption rather than a warning. */
typedef char mtx_hook_constants_must_match[
	(MTX_HOOK_JMP_ACE  == HOOK_JMP_ACE
	 && MTX_HOOK_CALL_DOOM == HOOK_CALL_DOOM
	 && MTX_HOOK_UINT16 == HOOK_UINT16
	 && MTX_HOOK_ABSADDR_DATA == HOOK_ABSADDR_DATA
	 && MTX_HOOK_SET_NOPS == HOOK_SET_NOPS
	 && MTX_HOOK_MEM_COPY == HOOK_MEM_COPY
	 && MTX_HOOK_READ32 == HOOK_READ32
	 && MTX_HOOK_CODE == CODE_HOOK
	 && MTX_HOOK_DATA == DATA_HOOK
	 && sizeof(mtx_hook_t) == sizeof(hook_t)) ? 1 : -1];

/*
 * Give the CALLING depth a zone of its own, inside the arena slot reserved for it.
 *
 * This is the nested half of Z_Init. The root walks DPMI RAM because it is first
 * and the memory is still free; a child cannot, since the root's Z_Init already
 * took it - and a depth taking memory away from the root would defeat the point.
 * Same layout, different memory, which is the only difference Doom's allocator
 * can see.
 *
 * Called from two places on purpose: Z_Init's nested branch, and the loaded guest
 * through its service table. So the heap a guest gets here is produced by exactly
 * the path a real nested instance uses - not a test-only shortcut.
 *
 * It also proves the zone is USABLE, not merely well-formed: a real Z_Malloc/Z_Free
 * round trip with mainzone pointed at this depth's zone, then mainzone put back so
 * the caller's own heap is untouched. Z_Malloc is Doom's, so a failure is the
 * engine's verdict on the zone rather than this file's opinion of its own work.
 */
void *mtx_engine_zone_init(void)
{
	/* TEMPORARY: the FIRST Doom-side code this depth runs (Z_Init is called from
	   Doom's own startup, right after the engine's entry jumps back into it), so
	   this is the probe that says whether the stack already moved by then. */
	mtx_esp_probe((const uint8_t *)"Z_Init, first Doom-side code");
	mtx_depth_params_t *sp = mtx_self();
	uint8_t d = mtx_glue_depth();
	memzone_t *save;
	void *mem, *p = 0, *q = 0;
	uint32_t bytes;
	int bad, after;
	uint8_t buf[176];

	if(d >= MTX_MAX_DEPTH)
		return 0;

	/* An instance's zone slot and its size come from its parameter block; host
	   code takes them from the arena the host carved. Either way the object is
	   the same one the planner budgeted for. */
	mem = sp ? sp->zone : mtx_hs.heaps[d];
	bytes = sp ? sp->zone_bytes : MTX_ZONE_PER_DEPTH;
	if(!mem || !bytes)
		return 0;

	mtx_zone_build(mem, bytes);
	bad = mtx_zone_check(mem);

	save = mainzone;
	mainzone = (memzone_t *)mem;
	p = Z_Malloc(1024, PU_STATIC, NULL);
	q = Z_Malloc(64, PU_STATIC, NULL);
	if(p)
		Z_Free(p);
	if(q)
		Z_Free(q);
	mainzone = save;

	after = mtx_zone_check(mem);

	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] depth%u zone %u B at %u build %d alloc %u probe %d%s\n",
	             (uint32_t)d, bytes, (uint32_t)(uintptr_t)mem,
	             bad, (uint32_t)(uintptr_t)p, after,
	             sp ? " (instance)" : "");
	mtx_log((const char *)buf);

	if(bad || after || !p || !q)
		return 0;
	return mem;
}

/*
 * ---- raw allocations: a depth's non-zone memory -----------------------------
 *
 * The zone was half the job. A depth can build its own heap, and Doom's
 * allocator works in it - but ACE's own `ace_main` also asks the RAW allocator
 * for memory, and the raw allocator is machine-global: the root's Z_Init walks
 * dpmi_get_ram() down until an allocation succeeds, so it eats everything but a
 * 32 KiB reserve. Measured, that left a depth 61,440 B against a single
 * 209,184 B request at init_render(), and no arena increase helps because the
 * root consumes the remainder either way.
 *
 * So the engine's own allocation entry points go through these three functions:
 *
 *   mtx_engine_alloc     decides by the CURRENT DEPTH - the root keeps using
 *                        DPMI (its own memory, plenty of it), a child draws on
 *                        the pool carved for it at boot.
 *   mtx_engine_free /
 *   mtx_engine_realloc   decide by the POINTER'S PROVENANCE - the pool that
 *                        contains it, found by range plus block magic. Not by
 *                        the current depth, because the depth that frees an
 *                        object is not always the one that allocated it, and
 *                        freeing pool memory into the DPMI heap (or the reverse)
 *                        corrupts a heap silently. A pointer in no pool is a
 *                        DPMI pointer and goes back to doom_free.
 *
 * Only the sites that hand memory across these two worlds are routed here: the
 * loader's own ldr_malloc/ldr_realloc (which is where the texture, flat, sprite,
 * render and WAD-cache loaders all end up), the two wad_cache_* lump readers,
 * the string helpers, and the frees that match them. The root-only paths inside
 * Z_Init keep calling doom_malloc directly - they cannot run at a depth.
 */

/* Which pool, if any, does this pointer come from? Scanning every pool (rather
   than trusting the current depth) is what makes the decision provenance. The
   current copy's own pool is tested first, so an instance answers for its own
   memory without a scan. */
static mtx_raw_t *mtx_raw_pool_of(void *ptr)
{
	mtx_depth_params_t *sp = mtx_self();
	uint32_t i;

	if(!ptr)
		return 0;
	if(sp && mtx_raw_owns(sp->raw, ptr))
		return sp->raw;
	for(i = 1; i < MTX_MAX_DEPTH; i++)		/* the root has no pool */
		if(mtx_raw_owns(&mtx_hs.raw[i], ptr))
			return &mtx_hs.raw[i];
	return 0;
}

/* One refusal line per pool: a per-allocation log would be far larger than the
   log file, and the interesting fact is the SIZE - that is what says whether the
   pool is too small. */
static void mtx_raw_report(mtx_raw_t *p, uint8_t depth, uint32_t want, uint32_t ra)
{
	uint8_t buf[192];

	if(p->refusals != 1)			/* only the first one is news */
		return;

	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] depth%u raw pool: request for %u B refused, %u of %u used, peak %u (caller offset %u)\n",
	             (uint32_t)depth, want, p->used, p->size, p->peak,
	             ra - (uint32_t)(uintptr_t)&mtx_engine_alloc);
	mtx_log((const char *)buf);
}

void *mtx_engine_alloc(uint32_t size)
{
	uint8_t d = mtx_glue_depth();
	mtx_raw_t *p;
	void *ret;
	/* TEMPORARY: who called. The image is the same file at a different base, so
	   the offset from &mtx_engine_alloc resolves against the root's ELF. */
	uint32_t ra = (uint32_t)(uintptr_t)__builtin_return_address(0);

	/* TEMPORARY diagnostic: independent evidence of what a nested instance's own
	   copy of this engine believes. Writes its own file, so it does not depend
	   on the parameter block working (which is the thing under test). */
	{
		static uint8_t probed;
		if(!probed)
		{
			uint32_t v[16];
			int32_t fd;

			probed = 1;
			v[0] = 0x4D54584Eu;			/* 'MTXN' */
			v[1] = (uint32_t)(uintptr_t)mtx_params;
			v[2] = (uint32_t)mtx_depth();
			v[3] = (uint32_t)(uintptr_t)&mtx_params;
			v[4] = (uint32_t)(uintptr_t)mtx_engine_alloc;
			v[5] = (uint32_t)size;
			v[6] = (uint32_t)(uintptr_t)mainzone;
			v[7] = mtx_starts;
			v[8] = (uint32_t)mtx_engine_depth();
			v[9] = ace_segment;
			v[10] = doom_code_segment;
			v[11] = doom_data_segment;
			v[12] = (uint32_t)(uintptr_t)&mtx_engine_reserve;
			v[13] = 0;
			v[14] = 0;
			v[15] = 0x4D54584Eu;
			fd = doom_open_WR("MTXN.LOG");
			if(fd >= 0)
			{
				doom_write(fd, v, sizeof(v));
				doom_close(fd);
			}
		}
	}

	/* The root allocates from the DPMI heap it owns; a depth - whether it
	   reached here as the host's code serving a guest, or as an instance's own
	   copy of the engine - allocates from its own pool. */
	if(d == MTX_ROOT_DEPTH || d >= MTX_MAX_DEPTH)
		return doom_malloc(size);

	p = mtx_self_pool();
	if(!p || !p->base)
		return doom_malloc(size);	/* no pool carved: do not pretend */

	ret = mtx_raw_alloc(p, size);
	if(!ret)
		mtx_raw_report(p, d, size, ra);

	return ret;
}

void *mtx_engine_realloc(void *ptr, uint32_t size)
{
	mtx_raw_t *p;
	void *ret;

	if(!ptr)
		return mtx_engine_alloc(size);

	p = mtx_raw_pool_of(ptr);
	if(!p)
		return doom_realloc(ptr, size);	/* a DPMI pointer, back to DPMI */

	ret = mtx_raw_realloc(p, ptr, size);
	if(!ret)
		mtx_raw_report(p, mtx_glue_depth(), size,
		               (uint32_t)(uintptr_t)__builtin_return_address(0));

	return ret;
}

void mtx_engine_free(void *ptr)
{
	mtx_raw_t *p;

	if(!ptr)
		return;

	p = mtx_raw_pool_of(ptr);
	if(!p)
		doom_free(ptr);			/* a DPMI pointer */
	else
		mtx_raw_free(p, ptr);
}

/*
 * Called at the top of Z_Init, BEFORE the root/child branch - because the block
 * this reads is what decides which branch this is (see mtx_self).
 *
 * It is also where a nested instance first says anything at all: the log line
 * below is written by the instance, through the host's descriptor, and repeats
 * back the depth, zone, screen and pool it read out of its block. The host logs
 * the block it FILLED; this logs the block the instance RECEIVED. If those two
 * lines agree, the hand-off is proven rather than assumed, and if they differ
 * the instance's whole idea of itself is wrong and should be visible rather than
 * guessed at.
 */
void mtx_engine_apply_params(void)
{
	mtx_depth_params_t *p = mtx_self();
	uint8_t buf[192];

	if(!p)
		return;				/* the host: nothing to apply */

	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] instance: depth %u zone %u screen %u raw %u log %d\n",
	             p->depth, (uint32_t)(uintptr_t)p->zone,
	             (uint32_t)(uintptr_t)p->screen,
	             (uint32_t)(uintptr_t)p->raw, p->log_fd);
	mtx_log((const char *)buf);

	/* Render into THIS instance's framebuffer rather than the root's. The
	   renderer keeps writing through Doom's screens[0] and through the engine's
	   own copy of it, and `init_draw()` bakes whichever `screen_buffer` holds
	   into the presentation routine's immediate - all of which happens after
	   Z_Init, so setting the pointer here is what makes an instance's frames
	   land in its own region and nowhere else. */
	if(p->screen && screen_buffer != (uint8_t *)p->screen)
	{
		screen_buffer = (uint8_t *)p->screen;

		doom_sprintf(buf, (const uint8_t *)
		             "[MTX] instance: screen_buffer -> %u\n",
		             (uint32_t)(uintptr_t)screen_buffer);
		mtx_log((const char *)buf);
	}
}

/*
 * ---- video: which depth the screen shows ----------------------------------
 *
 * In this engine a frame reaches the screen through ONE asm routine,
 * `I_FinishUpdate` (engine/asm.S): it copies 64000 bytes to 0xA0000. Its copy
 * SOURCE is a dword baked into its own code by `init_draw()` - the value of
 * `screen_buffer` at init, i.e. the ROOT's buffer. Nothing about that is
 * per-depth, so without the code below every depth would present the root's
 * buffer: a nested instance's frames could never reach the screen, and there
 * would be no way to choose between depths.
 *
 * So the host owns that dword from here on. The offset is verified against the
 * built code rather than assumed: the routine starts with three 1-byte pushes,
 * so the `mov $imm32,%esi` immediate begins exactly at I_FinishUpdate+4 - which
 * is the offset `init_draw()` already patches.
 */
#define MTX_PRESENT_SRC ((uint32_t *)((uint8_t *)(void *)I_FinishUpdate + 4))

/* Present depth 1 for a window, then the root, so a capture can catch both. The
   window is long on purpose: the captures happen at fixed wall-clock times, so a
   short window is a coin flip on which depth a given capture catches. */
/* How often a depth reads video memory back and compares it with its own frame
   (see mtx_engine_self_check): often enough to catch a depth that stops being
   presented, rare enough that scanning 64000 bytes does not show up in a frame. */
#define MTX_SELF_CHECK_EVERY  50u

/* The key that switches the inset on and off, in Doom's own key numbering (its
   key state is indexed by character). 'Y' is not a default binding in a level and
   is not the first letter of any cheat, so pressing it does nothing else. */
#define MTX_SWITCH_KEY  'y'

/*
 * Point the presentation at `depth`. Returns whether the screen ALREADY agrees.
 *
 * Setting the source is not evidence on its own - the blit has not run yet, and
 * may copy from somewhere else entirely - so this reads the first dword of VGA
 * memory back and compares it with the depth's own buffer. On the frame the
 * source changes the answer is expected to be "not yet": the blit happens later
 * in the frame. The answer is checked again on the next frame, which is what
 * makes "the visible screen is this depth's" a measurement instead of a claim.
 * (The engine itself reads 0xA0000 in net.c, so this is an ordinary access here.)
 */
static uint32_t mtx_present_buf(const uint8_t *buf)
{
	if(!buf)
		return 0;

	*MTX_PRESENT_SRC = (uint32_t)(uintptr_t)buf;
	mtx_hs.present_frame = mtx_hs.frame_no;

	return (*(uint32_t *)(uintptr_t)0xA0000 == *(uint32_t *)buf) ? 1u : 0u;
}

static uint32_t mtx_present(uint8_t depth)
{
	if(depth >= MTX_MAX_DEPTH || !mtx_hs.screens[depth])
		return 0;

	mtx_hs.present_depth = depth;

	return mtx_present_buf((const uint8_t *)mtx_hs.screens[depth]);
}

/*
 * Second half of the check above, one frame later. Same-frame would be useless:
 * the blit for this frame has not run yet when the policy does, so the screen
 * still holds the previous depth's pixels - measured, and exactly what a
 * same-frame check reported. A frame later the blit has happened, and the answer
 * is about the screen rather than about the order of the code.
 *
 * WHICH buffer it compares against is the one that was named, not the transport
 * depth's frame: during the effect the screen is the composite, and a check that
 * insisted on a depth's own frame would report a MISMATCH for the effect working
 * exactly as designed. Note the comparison is one dword, so it is evidence and not
 * proof - a coincidental match is possible (measured: a uniform grey top-left
 * corner matched three buffers at once).
 */
static void mtx_present_confirm(void)
{
	uint8_t buf[176];
	uint8_t *want;
	uint32_t vga, mine;
	uint8_t d;

	if(!mtx_hs.present_frame || mtx_frame_no <= mtx_hs.present_frame)
		return;

	mtx_hs.present_frame = 0;
	vga = *(uint32_t *)(uintptr_t)0xA0000;

	want = mtx_hs.fx_frames ? (uint8_t *)(uintptr_t)mtx_hs.fx_buf
	                        : (uint8_t *)mtx_hs.screens[mtx_hs.transport];
	mine = *(uint32_t *)want;

	/* Which one it looks like, named: during the effect the answer that matters is
	   "the screen is the composite", and that has to be distinguishable from "the
	   screen is a level". */
	d = MTX_MAX_DEPTH;
	for(uint8_t k = 0; k < MTX_MAX_DEPTH; k++)
		if(mtx_hs.screens[k] && *(uint32_t *)mtx_hs.screens[k] == vga)
			d = k;

	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] screen check: %s (vga %u vs %s %u); vga looks like %s\n",
	             (vga == mine) ? "CONFIRMED" : "MISMATCH", vga,
	             mtx_hs.fx_frames ? "composite" : "transport frame", mine,
	             (d == MTX_MAX_DEPTH)
	                 ? (mtx_hs.fx_buf && *(uint32_t *)(uintptr_t)mtx_hs.fx_buf == vga
	                        ? "the composite" : "neither")
	                 : (d == mtx_hs.transport ? "the transported depth" : "another depth"));
	mtx_log((const char *)buf);
}

/*
 * THE TELEPORT EFFECT.
 *
 * A short sweep, built into a buffer of its own (`fx_buf`) and presented as the
 * screen while it runs: rows above the sweep line come from the frame being
 * ENTERED, rows below it from the frame being LEFT, and the sweep line itself is a
 * bright band - so the picture is wiped into place by a moving edge of light,
 * which is what a teleport looks like in a sprite-based game. The sound (Doom's
 * own `telept`) plays on the first frame.
 *
 * WHY ITS OWN BUFFER, AND NOT THE DESTINATION. The screen during the effect is a
 * MIX of two frames, so it cannot be either of them: compositing into the frame
 * the viewer is entering would be overwritten by that instance's next render (it
 * is live, and it is rendering into exactly that buffer), and compositing into the
 * one being left would corrupt a frame the ring still shows on a wall. So the
 * composite goes somewhere nothing else writes, and every depth's blit source is
 * pointed at it (see mtx_engine_video) - the depths then all present the same
 * bytes, which is also what keeps a mid-blit sample of the screen from showing two
 * different pictures.
 *
 * It is built by the HOST, once per host frame: `fx_buf` is host-owned memory, and
 * the three depths' frames interleave inside one host frame, so building it in
 * each of them would be three builds of the same picture.
 */
static void mtx_fx_build(void)
{
	uint8_t *dst = (uint8_t *)(uintptr_t)mtx_hs.fx_buf;
	uint8_t *from = (uint8_t *)(uintptr_t)mtx_hs.fx_from;
	uint8_t *to   = (uint8_t *)(uintptr_t)mtx_hs.fx_to;
	uint32_t done, line, y, x;

	if(!mtx_hs.fx_frames || !dst || !from || !to)
		return;

	/* How much of the NEW frame is in place: a sweep that reaches the whole screen
	   exactly on the effect's last frame, so the hand-over to the live frame is
	   invisible. */
	done = mtx_hs.fx_total - mtx_hs.fx_frames + 1u;
	line = (SCREENHEIGHT * done) / mtx_hs.fx_total;
	if(line > SCREENHEIGHT)
		line = SCREENHEIGHT;

	for(y = 0; y < SCREENHEIGHT; y++)
	{
		uint8_t *src = (y < line) ? to : from;

		if(y + 2u == line)
		{
			/* the sweep line: a bright band, so the transition reads as an EDGE
			   moving rather than as two pictures spliced (index 4 is the
			   palette's white, the same one the old inset border used) */
			for(x = 0; x < SCREENWIDTH; x++)
				dst[y * SCREENWIDTH + x] = 4u;
			continue;
		}

		memcpy(dst + y * SCREENWIDTH, src + y * SCREENWIDTH, SCREENWIDTH);
	}

	/* the last frame of the sweep also carries the bright line at the bottom */
	if(line >= SCREENHEIGHT)
		for(x = 0; x < SCREENWIDTH; x++)
			dst[(SCREENHEIGHT - 1u) * SCREENWIDTH + x] = 4u;
}

/*
 * Fill the CALLING depth's own screen region with vertical colour bars.
 *
 * Runs at whichever depth calls it, so it writes THAT depth's buffer: at depth 1,
 * `screen_buffer` is the depth's own region (pinned on switch-in). Two things
 * follow, and both are the point of the exercise: the pattern is unmistakable on
 * screen, so a capture says which depth is being presented; and it must NOT appear
 * in the root's buffer, which is what makes the two screens genuinely separate.
 */
static void *mtx_engine_screen_fill(void)
{
	uint8_t *buf = screen_buffer;
	uint32_t i;

	if(!buf)
		return 0;

	for(i = 0; i < MTX_SCREEN_FRAME_BYTES; i++)
		buf[i] = (uint8_t)(((i % 320u) / 20u) * 16u + 1u);	/* 16 bars, first
		                                                       index 1 so offset 0
		                                                       is non-zero: "not
		                                                       drawn" and "drawn"
		                                                       must be distinguishable
		                                                       from zeroed memory */

	return buf;
}

/*
 * Doom's OWN screen pointer, `screens[0]`. ACE copies it once at init into
 * `screen_buffer`, but Doom's RENDERER keeps writing through this variable - so
 * pinning only ACE's copy leaves a nested depth painting over the root's frame.
 * Both are pinned now (see dos_wire.c), and this is where the claim gets checked
 * instead of assumed.
 */
#define MTX_DOOM_SCREEN_VAR  0x00074FC4u
#define MTX_DOOM_SCREEN_MARK 0x4D545853u	/* 'MTXS' */

/*
 * Write a marker THROUGH Doom's own pointer, at the calling depth.
 *
 * Not on trust: the variable is read back first and the write is REFUSED unless it
 * points at this depth's own screen region. The guard is not decoration - a wrong
 * write here lands in the root's visible frame, which is the exact failure this pin
 * exists to prevent. Returns where the write landed, or 0 if it was refused.
 */
static void *mtx_engine_doom_screen(void)
{
	uint32_t *var = (uint32_t *)(uintptr_t)(doom_data_segment + MTX_DOOM_SCREEN_VAR);
	uint8_t *mine = screen_buffer;
	uint8_t *doom = (uint8_t *)(uintptr_t)*var;

	if(!mine || doom != mine)
		return 0;

	*(uint32_t *)doom = MTX_DOOM_SCREEN_MARK;
	return doom;
}

/*
 * Check the pin by where the marker LANDED, not by intent: it must be in the
 * depth's memory and must NOT be in the root's frame. Both are read straight out
 * of the arena, so this cannot be satisfied by the variable merely looking right.
 */
static void mtx_engine_doom_screen_check(void)
{
	uint8_t buf[176];
	uint32_t root, deep;

	if(!mtx_hs.ldr_report[4] || mtx_hs.doom_screen_ok)
		return;

	mtx_hs.doom_screen_ok = 1;
	root = *(uint32_t *)mtx_hs.screens[0];
	deep = *(uint32_t *)mtx_hs.screens[1];

	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] doom screens[0] -> %u: marker in depth1 buffer %s, "
	             "in root buffer %s\n",
	             mtx_hs.ldr_report[4],
	             (deep == MTX_DOOM_SCREEN_MARK) ? "YES" : "NO",
	             (root == MTX_DOOM_SCREEN_MARK) ? "YES" : "NO");
	mtx_log((const char *)buf);
}

/*
 * Hook isolation probe.
 *
 * The registry being populated is not the same as it working: 405 addresses and a
 * save/restore routine that never runs on the right bytes would look identical from
 * outside. So take the first patch site the engine registered, record what is there
 * at the root, and have a depth write over it. Then read it again at the root: it must
 * be back to the original. A write that survives would mean a nested instance can
 * change Doom's code for everyone - which is precisely what entering a real engine
 * image at a depth will start doing.
 */
extern uint8_t _hooks_start[];		/* engine/linker.ld */
extern uint8_t _hooks_end[];

static int probe_find(void *ctx, void *addr, uint32_t len)
{
	(void)ctx; (void)len;
	mtx_hs.probe_addr = (uint32_t)(uintptr_t)addr;
	mtx_hs.probe_orig = *(uint8_t *)addr;
	return 1;			/* stop: only the first site is wanted */
}

static void mtx_engine_probe_setup(void)
{
	uint32_t n = (uint32_t)(_hooks_end - _hooks_start) / (uint32_t)sizeof(mtx_hook_t);

	/* the scan reports "refused" because the callback stopped it - that is the
	   point, and the return value is not used here */
	mtx_hooks_scan(_hooks_start, n, doom_code_segment, doom_data_segment,
	               probe_find, 0);
}

/*
 * Called by the guest through its service table: overwrite the probe site and read it
 * back, from inside the depth. Returns the address it wrote to.
 */
static void *mtx_engine_probe_patch(void)
{
	uint8_t *p = (uint8_t *)(uintptr_t)mtx_hs.probe_addr;

	if(!mtx_hs.probe_addr)
		return 0;

	mtx_hs.probe_wrote = 0xCCu;
	*p = (uint8_t)mtx_hs.probe_wrote;
	mtx_hs.probe_read = *p;		/* prove the write landed, at this depth */

	return p;
}

/*
 * Back at the root: the byte must be the one that was there before the depth wrote.
 * `probe_read` proves the write happened at depth 1; this proves it did not survive the
 * switch back. Both halves are needed - a write that never happened would otherwise
 * look exactly like isolation.
 */
static void mtx_engine_probe_check(void)
{
	uint8_t buf[176];
	uint32_t now;

	if(!mtx_hs.probe_addr || mtx_hs.probe_logged)
		return;
	if(!mtx_hs.probe_read)		/* the depth has not run its write yet */
		return;

	mtx_hs.probe_logged = 1;
	now = *(uint8_t *)(uintptr_t)mtx_hs.probe_addr;

	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] hook isolation: depth1 wrote %u at %u (read back %u); "
	             "root now %u, was %u => %s\n",
	             mtx_hs.probe_wrote, mtx_hs.probe_addr, mtx_hs.probe_read,
	             now, mtx_hs.probe_orig,
	             (now == mtx_hs.probe_orig) ? "ISOLATED" : "LEAKED");
	mtx_log((const char *)buf);
}

// A child depth's entry. It loads a code image of its own out of the WAD and runs it.
//
// The image is a real WAD lump, read through the engine's WAD layer, and it lands
// in this depth's own arena slot - so the bytes that execute here belong to this
// depth alone. That matters: ACE patches code at run time (its hook tables), so
// two depths sharing one code page would fight over the same bytes.
//
// WHICH DEPTH IS NOT AN ARGUMENT. The scheduler knows - it is the depth this
// context was created for - and taking it from there is what lets ONE entry boot
// every level of the ring. The literal `1` that used to be scattered through this
// function is the same literal the ring replaced everywhere else: correct while
// there was exactly one child, and wrong the moment there are two. Note that the
// host object read here is the HOST's: this entry runs in the root's context,
// before the instance's own image is entered.
static void mtx_demo_child(void *arg)
{
	uint8_t buf[176];
	uint32_t entry = 0, total = 0;
	int32_t r;
	uint8_t d = (uint8_t)mtx_depth();

	(void)arg;
	doom_sprintf(buf, (const uint8_t *)"[MTX] depth%u entered\n", (uint32_t)d);
	mtx_log((const char *)buf);

	/*
	 * THIS DEPTH'S OWN LEVEL.
	 *
	 * Every level's WAD is loaded once, by the root, with a repeated `-file`; the
	 * maps are under DIFFERENT names (MAP02 in level1.wad, MAP03 in level2.wad),
	 * so nothing overrides anything else and each depth can choose. What chooses
	 * is Doom's own `-warp` state, which is a plain variable in Doom's data:
	 * `do_autostart_game()` (map.c) builds the map name from `startmap` when no
	 * `-map` was given - "MAP%02u" for Doom 2 - and this instance's own
	 * `map_lump` is empty, because its .bss was cleared at its entry and the
	 * command line has no `-map`.
	 *
	 * So setting startmap HERE, while this depth is the running one, is the whole
	 * mechanism: Doom's data is per-depth state through the snapshot, and this
	 * write belongs to depth d's copy of it. Measured before this: all three
	 * levels opened MAP01, i.e. `-warp 1` outranked nothing because nothing else
	 * set it. This is also why the root keeps startmap 1 and stays on MAP01.
	 */
	startmap = (uint32_t)d + 1u;
	autostart = 1;

	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] depth%u level: startmap set to %u (map MAP%02u), autostart %u\n",
	             (uint32_t)d, startmap, startmap, autostart);
	mtx_log((const char *)buf);

#if MTX_CHILD_ENGINE_IMAGE
	/*
	 * The milestone: the REAL engine image, in this depth's own slot, entered with
	 * the engine's own register convention (ECX = entry, ESI/EDI = Doom's segments).
	 *
	 * Its `_start` relocates itself against that address, rewrites the code-address
	 * tables, clears ITS OWN .bss - this depth's image slot, not the root's - and
	 * calls ace_main. So what runs here is a second instance's initialisation, on
	 * this depth's heap (256 KiB, mtx_engine_zone_init) and this depth's stack.
	 */
	r = mtx_ldr_load(MTX_ACE_LUMP, d, ace_git_version, &entry, &total);
	if(r != 0)
	{
		doom_sprintf(buf, (const uint8_t *)
		             "[MTX] depth%u: engine image load FAILED (%d)\n",
		             (uint32_t)d, r);
		mtx_log((const char *)buf);
		mtx_finish();
	}

	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] depth%u: engine image %u B at %u entry %u bss %u\n",
	             (uint32_t)d, total, (uint32_t)(uintptr_t)mtx_hs.images[d], entry,
	             ((uint32_t *)mtx_hs.images[d])[0]);
	mtx_log((const char *)buf);

	/* The instance's parameter block, filled by the host and read by the
	   instance. The instance's own .bss is empty (it was never booted) and its
	   `mtx_hs` is a different object, so this block is the only thing that can
	   tell it its depth, its zone slot, its screen, its raw pool and the log
	   descriptor. It travels in %ebp (see mtx_params.h), and the block itself
	   lives in mtx_hs - HOST memory - so the accounting the instance updates is
	   the same accounting the host reports. */
	mtx_params_fill(d);
	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] depth%u params at %u: depth %u zone %u screen %u raw %u log %d\n",
	             (uint32_t)d, (uint32_t)(uintptr_t)&mtx_hs.params[d],
	             mtx_hs.params[d].depth,
	             (uint32_t)(uintptr_t)mtx_hs.params[d].zone,
	             (uint32_t)(uintptr_t)mtx_hs.params[d].screen,
	             (uint32_t)(uintptr_t)mtx_hs.params[d].raw,
	             mtx_hs.params[d].log_fd);
	mtx_log((const char *)buf);

	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] depth%u: entering, ECX=%u ESI=%u EDI=%u EBP=%u, free DPMI %u B\n",
	             (uint32_t)d, entry, doom_code_segment, doom_data_segment,
	             (uint32_t)(uintptr_t)&mtx_hs.params[d], dpmi_get_ram());
	mtx_log((const char *)buf);

	mtx_hs.ldr_guest_entry = entry;
	mtx_hs.ldr_guest_total = total;

	mtx_ldr_enter_engine(entry, (uint32_t)(uintptr_t)&mtx_hs.params[d]);	// never returns
#else
	r = mtx_ldr_load(MTX_GUEST_LUMP, 1, MTX_LDR_GUEST_VERSION, &entry, &total);
	if(r != 0)
	{
		doom_sprintf(buf, (const uint8_t *)
		             "[MTX] depth1: guest image load FAILED (%d)\n", r);
		mtx_log((const char *)buf);
		mtx_finish();
	}
	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] depth1: guest alloc %u B at %u, entering\n", total, entry);
	mtx_log((const char *)buf);

	mtx_hs.ldr_guest_entry = entry;
	mtx_hs.ldr_guest_total = total;
	mtx_hs.ldr_report[0] = 0;
	mtx_hs.ldr_report[1] = 0;
	mtx_hs.ldr_report[2] = 0;
	mtx_hs.ldr_report[3] = 0;
	mtx_hs.ldr_report[4] = 0;

	/* The whole authority the loaded image has over the machine: leave evidence,
	   ask for a zone of its own, draw on its OWN screen, overwrite a patch site,
	   yield, finish. No free, no close, no arbitrary allocation - the same
	   reasoning as ldr1n's service table, so a guest cannot damage the parent. */
	mtx_hs.ldr_svc[0] = (uint32_t)(uintptr_t)mtx_hs.ldr_report;
	mtx_hs.ldr_svc[1] = (uint32_t)(uintptr_t)mtx_yield;
	mtx_hs.ldr_svc[2] = (uint32_t)(uintptr_t)mtx_finish;
	mtx_hs.ldr_svc[3] = (uint32_t)(uintptr_t)mtx_engine_zone_init;
	mtx_hs.ldr_svc[4] = (uint32_t)(uintptr_t)mtx_engine_screen_fill;
	mtx_hs.ldr_svc[5] = (uint32_t)(uintptr_t)mtx_engine_doom_screen;
	mtx_hs.ldr_svc[6] = (uint32_t)(uintptr_t)mtx_engine_probe_patch;

	mtx_ldr_enter(entry);		// hands off through ldr0N; never returns
#endif

	mtx_log("[MTX] depth1: enter returned (cannot happen)\n");
	mtx_finish();
}

/*
 * THE SWITCH IS NOT INTERRUPTIBLE.
 *
 * Doom's keyboard handler writes its queue (and the timer its tic count) into Doom's
 * DATA, i.e. into whichever depth's copy is live when the interrupt arrives. A save
 * compares and copies block by block, so a key event that lands after its block was
 * saved is in neither the outgoing snapshot nor, once the load has overwritten it,
 * the incoming depth: it is simply gone. Two passes over ~577 KB are a real share of
 * the wall time at 12 switches a second, and a lost KEYUP is a key held forever -
 * measured, the switch key reported down in every depth for ~40 s of a human's run,
 * and a turn that never stopped.
 *
 * So interrupts are off from the first byte saved to the last byte loaded. The
 * keyboard controller holds the scancode and the PIC the request, and the handler
 * runs as soon as the incoming depth is live, so the event lands in a copy that is
 * kept. mtx_switch always pairs the two calls (save, then load), which is what lets
 * one turn them off and the other back on. Here and not in mtx_core.c: the core is
 * engine-agnostic and its tests run as a Linux process, where `cli` is a fault.
 */
static void mtx_switch_save(mtx_context_t *outgoing)
{
	__asm__ __volatile__("cli" ::: "memory");
	mtx_dos_save_state(outgoing);
}

static void mtx_switch_load(mtx_context_t *incoming)
{
	mtx_dos_load_state(incoming);
	__asm__ __volatile__("sti" ::: "memory");
}

static void mtx_engine_boot(void)
{
	mtx_boot_t bt;
	mtx_host_ops_t ops;	// taken by value by mtx_init, so a local is fine
	uint8_t buf[176];
	uint32_t entry = 0, total = 0;

	mtx_booted = 1;
	mtx_log("[MTX] first frame\n");

	if(!mtx_arena)
	{
		mtx_log("[MTX] no reserved arena; host disabled\n");
		mtx_boot_failed = 1;
		return;
	}

	// depth 0 keeps what the engine already has; only children get fresh zone
	// and framebuffer from the arena
	mtx_heaps[0]   = mainzone;
	mtx_screens[0] = screen_buffer;

	/* WHERE THE VIEWER STARTS: in the root, which is the instance the game boots
	   into. `transport` is the one answer every depth's blit source is set from
	   (mtx_engine_video), so this line is what decides which frame is on screen
	   before any key is pressed. */
	mtx_hs.transport = MTX_ROOT_DEPTH;

	/* THE TELEPORT EFFECT'S OWN BUFFER. From the ROOT's zone, because it is host
	   memory that every depth's blit gets pointed at - and it must not be one of the
	   depths' frames: the composite is a MIX of two of them, and the frame being
	   entered is being rendered into while the effect runs. One frame is 64000 B
	   against an 8 MiB zone, and the failure is reported rather than assumed
	   (mtx_fx_build early-outs, so a missing buffer means a switch with no
	   transition instead of a fault). */
	mtx_hs.fx_buf = (uint32_t)(uintptr_t)Z_Malloc(SCREENSIZE, PU_STATIC, NULL);
	if(!mtx_hs.fx_buf)
		mtx_log("[MTX] no effect buffer: switches will have no transition\n");

	/* TEMPORARY (diagnosis): is the sound device actually ON, and which sound is the
	   teleport? `snd_sfxdevice` must be 3 (Sound Blaster) or the engine's sound path
	   early-outs (sound.c) - so a SILENT capture has two very different causes and
	   this line separates them: the device is off, or the device is on and the sound
	   is not reaching the recorder. */
	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] sound: sfx device %u, music %u, channels %u, teleport id %u\n",
	             (uint32_t)snd_sfxdevice, (uint32_t)snd_musicdevice,
	             (uint32_t)numChannels,
	             (uint32_t)sfx_id_by_name((const uint8_t *)"telept"));
	mtx_log((const char *)buf);

	/* Size each depth's image slot from the image it will actually hold - the
	   engine's own lump. Reading its .bss dword beats guessing, so the planner is
	   handed the real requirement and the depth ceiling stays honest. */
	mtx_hs.image_bytes = mtx_ldr_image_bytes(MTX_ACE_LUMP);
	if(!mtx_hs.image_bytes)
		mtx_log("[MTX] no code image lump: depths get no image slot\n");

	if(mtx_dos_boot(mtx_arena, mtx_arena_size, MTX_ZONE_PER_DEPTH,
	                mtx_hs.image_bytes, MTX_RAW_PER_DEPTH,
	                mtx_dos_wire_register, mtx_heaps, mtx_screens,
	                mtx_hs.images, mtx_hs.raw, &bt) != 0)
	{
		mtx_log("[MTX] boot failed (arena too small for two depths)\n");
		mtx_boot_failed = 1;
		return;
	}

	// mtx_init takes the table by value; see the note in mtx_host.h about why a
	// retained pointer to a caller local would be a wild jump.
	ops.save_state = mtx_switch_save;
	ops.load_state = mtx_switch_load;
	mtx_init(bt.depth, &ops, bt.stack_base, bt.stack_bytes);

	/* A crash in a nested depth must not end the program: the CPU-exception half
	   of that (the error-screen half is in bluescreen()). Before any depth exists,
	   so every depth's copy of the root's state carries the same pointer. */
	mtx_fault_install();

	/* Depth 1's own stack slot, for the high-water measurement below and in the
	   policy: slot d is [base + d*MTX_STACK_SIZE, base + (d+1)*MTX_STACK_SIZE). */
	mtx_stack_lo = (uint32_t)(uintptr_t)bt.stack_base + MTX_STACK_SIZE;
	mtx_stack_hi = mtx_stack_lo + MTX_STACK_SIZE;

	doom_sprintf(buf, (const uint8_t *)"[MTX] host up: depths %u snap %u img %u\n",
	             (uint32_t)bt.depth, bt.snapshot_per_depth, mtx_hs.image_bytes);
	mtx_log((const char *)buf);

	doom_sprintf(buf, (const uint8_t *)\
	             "[MTX] stack pool %u B at %u, %u B per depth (depth 1 at %u)\n",
	             bt.stack_bytes, (uint32_t)(uintptr_t)bt.stack_base,
	             MTX_STACK_SIZE,
	             (uint32_t)(uintptr_t)bt.stack_base + MTX_STACK_SIZE);
	mtx_log((const char *)buf);

	doom_sprintf(buf, (const uint8_t *)\
	             "[MTX] screen region %u B/depth (frame %u + loader %u + parse %u)\n",
	             MTX_SCREEN_BYTES, MTX_SCREEN_FRAME_BYTES,
	             MTX_SCREEN_LOADER_BYTES, MTX_SCREEN_PARSE_BYTES);
	mtx_log((const char *)buf);

	/* The pool's own arithmetic, in the log: what a child was given, where it
	   is, and how much of the arena the ask actually took. */
	doom_sprintf(buf, (const uint8_t *)\
	             "[MTX] raw pool %u B/depth (child 1 at %u), arena used %u of %u\n",
	             MTX_RAW_PER_DEPTH, (uint32_t)(uintptr_t)mtx_hs.raw[1].base,
	             mtx_hs.raw[1].size, mtx_arena_size);
	mtx_log((const char *)buf);

	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] isolation: %u regions, %u patches, snapshot %u B\n",
	             mtx_dos_region_count(), mtx_dos_hook_count(),
	             bt.snapshot_per_depth);
	mtx_log((const char *)buf);

	/* TEMPORARY: what the .bss split actually registered, and what the snapshot
	   total adds up to. The split exists so the scheduler's own state object is
	   never restored over itself; the totals below say whether it is in effect at
	   runtime, which is a different question from whether the code looks right. */
	{
		extern uint8_t _bss_start[], _bss_end[];
		uint32_t b0 = (uint32_t)(uintptr_t)_bss_start;
		uint32_t b1 = (uint32_t)(uintptr_t)_bss_end;
		uint32_t h0 = (uint32_t)(uintptr_t)&mtx_hs;
		uint32_t h1 = h0 + (uint32_t)sizeof(mtx_hs);

		doom_sprintf(buf, (const uint8_t *)
		             "[MTX] bss [%u, %u) size %u | mtx_hs [%u, %u) size %u | "
		             "halves %u + %u | snapshot %u\n",
		             b0, b1, b1 - b0, h0, h1, h1 - h0,
		             (h0 > b0) ? h0 - b0 : 0u,
		             (h1 < b1) ? b1 - h1 : 0u,
		             bt.snapshot_per_depth);
		mtx_log((const char *)buf);
	}

	/* TEMPORARY: does any registered region cover the LIVE stack? Measured
	   NO (regions end at 274B60, the stack sits at 284B40), so the resume is not
	   being clobbered by a snapshot restore. Kept because it is the check that
	   answered it, and cheap. */
	{
		uint32_t sp = (uint32_t)(uintptr_t)&sp;
		uint32_t k;

		for(k = 0; k < (uint32_t)mtx_hs.nrgn; k++)
		{
			uint32_t b = (uint32_t)(uintptr_t)mtx_hs.rgn[k].base;
			uint32_t e = b + mtx_hs.rgn[k].size;

			doom_sprintf(buf, (const uint8_t *)
			             "[MTX] region %u: [%u, %u) size %u | esp %u -> %s\n",
			             k, b, e, mtx_hs.rgn[k].size, sp,
			             (sp >= b && sp < e) ? "STACK INSIDE THIS REGION"
			                                 : "outside");
			mtx_log((const char *)buf);
		}
	}

	/* What is left of DPMI after the root's own Z_Init. The root's Z_Init walks
	   dpmi_get_ram() down until an allocation succeeds - it consumes everything but a
	   32 KiB reserve - so this number is the budget a depth's engine init has to work
	   with for its raw (non-zone) allocations. Worth having in the log. */
	doom_sprintf(buf, (const uint8_t *)"[MTX] free DPMI after root Z_Init: %u B\n",
	             dpmi_get_ram());
	mtx_log((const char *)buf);

	/* What the engine's entry actually managed to write into its own three
	   segment globals, and where this copy of the code really lives. Needed
	   because the entry's own %ecx-relative stores are recorded as relocations
	   and therefore get the image base added TWICE: these numbers say whether
	   that corrupts them here, rather than leaving it to be inferred. */
	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] root: ace_seg %u code_seg %u data_seg %u boot_fn %u\n",
	             ace_segment, doom_code_segment, doom_data_segment,
	             (uint32_t)(uintptr_t)&mtx_engine_reserve);
	mtx_log((const char *)buf);

	/* Record a patch site and what is there BEFORE any depth runs, so the probe has
	   a "what it was" to compare against afterwards. */
	mtx_engine_probe_setup();
	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] probe site %u, byte there now %u\n",
	             mtx_hs.probe_addr, mtx_hs.probe_orig);
	mtx_log((const char *)buf);

	/* Measure, before pinning: Doom's own screen pointer and the copy ACE took of
	   it at init must be the same address. If they are not, the pin is aimed at
	   the wrong variable and this says so at boot rather than at the first
	   corrupted frame. */
	{
		uint32_t *var = (uint32_t *)(uintptr_t)(doom_data_segment + MTX_DOOM_SCREEN_VAR);
		doom_sprintf(buf, (const uint8_t *)
		             "[MTX] doom screens[0] at %u = %u; ace screen_buffer = %u\n",
		             (uint32_t)(uintptr_t)var, *var,
		             (uint32_t)(uintptr_t)screen_buffer);
		mtx_log((const char *)buf);
	}

	/* The same loader path, against the REAL engine image. A depth can fetch,
	   allocate for and prepare its own copy of ACE - verified by the version
	   dword, which is what tells a real image from an unrelated lump.

	   Entering it is deliberately NOT done yet, and it is worth being exact about
	   why: ACE's entry relocates itself, clears .bss and calls ace_main, which
	   allocates the whole of remaining RAM as its zone and re-initialises video.
	   Both are per-depth work that does not exist yet - see the README. So this is
	   load-and-verify, not run. */
	mtx_hs.ldr_ace_ok = 0;
	{
		int32_t r = mtx_ldr_load(MTX_ACE_LUMP, 0, ace_git_version, &entry, &total);
		if(r == 0)
		{
			doom_sprintf(buf, (const uint8_t *)
			             "[MTX] ace image: %u B at %u entry %u bss %u\n",
			             total, (uint32_t)(uintptr_t)mtx_hs.images[0], entry,
			             ((uint32_t *)mtx_hs.images[0])[0]);
			mtx_hs.ldr_ace_ok = 1;
		}
		else
			doom_sprintf(buf, (const uint8_t *)
			             "[MTX] ace image: load FAILED (%d) want %u slot %u\n",
			             r, ace_git_version, mtx_hs.image_bytes);
		mtx_log((const char *)buf);
	}

	/* TEMPORARY (measurement): how much of a depth's reserved stack does a real
	   nested Doom instance actually use?
	   The slot is painted with a pattern before the depth is first entered, and
	   the first word from the top that is no longer the pattern is the high-water
	   mark. This is what should size MTX_STACK_SIZE with a number instead of a
	   guess: that a depth's stack had to become PRIVATE is a separate fact from
	   how big it has to be, and the 64 KiB -> 256 KiB rise was precautionary. */
	if(mtx_stack_lo)
	{
		uint32_t i;
		for(i = 0; i < MTX_STACK_SIZE / 4u; i++)
			((uint32_t *)(uintptr_t)mtx_stack_lo)[i] = MTX_STACK_PAINT;
		mtx_stack_painted = 1;
		doom_sprintf(buf, (const uint8_t *)
		             "[MTX] depth1 stack slot [%u, %u) painted %u B for a high-water read\n",
		             mtx_stack_lo, mtx_stack_hi, MTX_STACK_SIZE);
		mtx_log((const char *)buf);
	}

	/* THE RING'S CHILDREN. One push per level, in order. mtx_push appends the next
	   slot, and because a child hands the frame back at its own boundary (through
	   the host's service) control RETURNS here between children - so the second
	   child boots exactly the way the first did, from the root's context, and each
	   gets its own arena slot, zone, raw pool, screen and stack. A refusal is
	   reported per child: "the ring is shorter than asked for" must not look like a
	   working nest. */
	{
		uint8_t d;

		for(d = 1; d <= (uint8_t)MTX_RING_CHILDREN; d++)
		{
			if(mtx_push(mtx_demo_child, (void *)(uintptr_t)d) == MTX_OK)
				mtx_child_live = 1;
			else
			{
				uint8_t msg[112];

				doom_sprintf(msg, (const uint8_t *)
				             "[MTX] could not create depth %u - ring is %u level(s)\n",
				             (uint32_t)d, (uint32_t)d - 1u);
				mtx_log((const char *)msg);
				break;
			}
		}
	}
}

/*
 * Video policy: choose which depth the screen shows, and say whether the screen
 * agreed. Runs at a frame boundary (like everything else here), so the source
 * dword is never changed mid-blit.
 */
static void mtx_engine_video(void)
{
	uint8_t *src;
	uint8_t d;

	/* The effect's step FIRST: this frame's composite has to exist before anything
	   is pointed at it. Built here, in the host's own frame path, because the three
	   depths' frames interleave inside one host frame - building it in each of them
	   would be three builds of the same picture. */
	if(mtx_hs.fx_frames)
	{
		mtx_fx_build();
		mtx_hs.fx_frames--;
	}

	/* ONE buffer for every depth, and it is the frame of the depth the viewer is IN
	   - or the effect's composite while the teleport runs. Naming one buffer for
	   all of them is what keeps the screen stable as the depths take turns over the
	   frame, and it is also why a mid-blit sample cannot show two pictures: the
	   three blits of one host frame copy the same bytes. */
	src = mtx_hs.fx_frames ? (uint8_t *)(uintptr_t)mtx_hs.fx_buf
	                       : (uint8_t *)mtx_hs.screens[mtx_hs.transport];

	for(d = 1; d < MTX_MAX_DEPTH; d++)
		if(mtx_alive(d))
			mtx_hs.params[d].present_src = (uint32_t)(uintptr_t)src;

	mtx_hs.present_depth = mtx_hs.transport;
	mtx_present_buf(src);
}

/*
 * TEMPORARY: is the depth really painting, and whose pixels are on the screen?
 *
 * The engine's frame count says the depth reached its frame boundary; this says
 * whether its frame buffer holds a picture and whether what the VGA shows is
 * that picture. Read straight out of the arena and out of video memory, so it
 * cannot be satisfied by a counter that merely increments.
 */
static void mtx_engine_depth_check(void)
{
	uint8_t buf[192];
	uint32_t *deep = (uint32_t *)mtx_hs.screens[1];
	uint32_t nz = 0, i;
	uint32_t vga = *(uint32_t *)(uintptr_t)0xA0000;

	if(!mtx_hs.params[1].frames || !deep || (mtx_frame_no % 50u))
		return;

	for(i = 0; i < MTX_SCREEN_FRAME_BYTES / 4u; i++)
		if(deep[i])
			nz++;

	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] depth1 frames %u, frame[0..1] %u %u, non-zero %u/%u, "
	             "vga %u %s\n",
	             mtx_hs.params[1].frames, deep[0], deep[1], nz,
	             (uint32_t)(MTX_SCREEN_FRAME_BYTES / 4u), vga,
	             (vga == *(uint32_t *)mtx_hs.screens[0]) ? "= root frame" :
	             (vga == deep[0]) ? "= depth1 frame" : "matches neither");
	mtx_log((const char *)buf);

	/* How much of the snapshot a switch actually copies, and whether the cold set
	   held up. Reported here because it is the whole point of the copyless path:
	   the warm-up is judged from these numbers, not trusted. */
	{
		uint32_t sv = 0, ld = 0, ever = 0, sw = 0, bad = 0;
		uint32_t snap = mtx_dos_snapshot_bytes();
		mtx_dos_copyless(&sv, &ld, &ever, &sw, &bad);
		doom_sprintf(buf, (const uint8_t *)
		             "[MTX] copyless: last save copied %u B, last load %u B, of a %u B "
		             "snapshot (%u.%u%%); hot set %u B over %u switches; %u promoted\n",
		             sv, ld, snap,
		             snap ? (sv * 1000u) / snap / 10u : 0u,
		             snap ? (sv * 1000u) / snap % 10u : 0u,
		             ever, sw, bad);
		mtx_log((const char *)buf);
	}
}

static void mtx_engine_switch(void);	/* the key and the inset, further down */
static void mtx_dump_words(const uint8_t *what, uint32_t addr);	/* TEMPORARY */

static void mtx_engine_switch(void);	/* the key and the inset, further down */
static void mtx_dump_words(const uint8_t *what, uint32_t addr);	/* TEMPORARY */

/*
 * TEMPORARY (measurement): the depth's stack high-water mark, read from the paint.
 *
 * The slot is painted before the depth is entered, so the highest word that is no
 * longer the pattern is the deepest this depth's own frames have reached. Frames
 * are never un-written as the stack unwinds, so everything between the deepest
 * point and the top has been written at some time - which is what makes a
 * single downward scan enough. The bottom word is reported separately: if the
 * depth had run off the end of its slot, the word below it would be painted over,
 * and that is the case the number must not be silent about.
 */
static void mtx_engine_stack_water(void)
{
	uint32_t *slot = (uint32_t *)(uintptr_t)mtx_stack_lo;
	uint32_t n = MTX_STACK_SIZE / 4u, i, used;
	uint8_t buf[192];

	if(!mtx_stack_painted || !mtx_stack_lo || (mtx_frame_no % 50u))
		return;

	/* Scan UP from the bottom, not down from the top: the top of the slot is
	   written by the SEED before the depth ever runs (edi/esi/ebx/ebp, the
	   trampoline address, the entry argument), so a downward scan stops on its
	   first word and reports 0 - measured, and it looked like the depth had not
	   touched its stack at all. The lowest word that is no longer the pattern is
	   the high-water mark; everything below it has never been written. */
	i = 0;
	while(i < n && slot[i] == MTX_STACK_PAINT)
		i++;
	used = (n - i) * 4u;

	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] depth1 stack: used %u B of %u (%u.%u%%), low-water at %u; "
	             "slot bottom %s\n",
	             used, MTX_STACK_SIZE,
	             (used * 1000u) / MTX_STACK_SIZE / 10u,
	             (used * 1000u) / MTX_STACK_SIZE % 10u,
	             mtx_stack_hi - used,
	             (slot[0] == MTX_STACK_PAINT) ? "intact" : "OVERWRITTEN");
	mtx_log((const char *)buf);
}

/* THE EMULATED CLOCK, READ FROM INSIDE THE GUEST.
   The pace is measured in EMULATED time (cpu_cycles=2000000 gave exactly 1/4 of the rate),
   and it cannot be the PIT's interrupt rate (that is at least 18.2 Hz, the pace is 16 Hz,
   and two divisor patches changed nothing). What is still unknown is what the ring waits
   ON. The PIT's channel-0 counter is the emulated timebase itself - 1.193182 MHz,
   independent of the divisor, which is why patching the divisor was inert - so reading it
   at frame boundaries gives the frame period in emulated units directly, and that number
   names the pace: a count of PIT units, a count of retraces, or a count of BIOS ticks.

   Latch-then-read is the standard sequence and is read-only (no side effect on the timer).
   BUT THE PIT COUNTER ALIASES: it wraps every divisor counts, and with a 65536 divisor that
   is 54.9 ms, close to the ~62.5 ms frame period, so a mod-65536 delta cannot say how many
   wraps passed. The BIOS tick counter at 0040:006C is the same idea without that problem -
   18.2 Hz, 32-bit, monotonic - so both are logged and the monotonic one is the evidence. */
static void mtx_outb(uint16_t port, uint8_t val)
{
	__asm__ __volatile__("outb %0, %1" : : "a"(val), "Nd"(port));
}

static uint8_t mtx_inb(uint16_t port)
{
	uint8_t r;
	__asm__ __volatile__("inb %1, %0" : "=a"(r) : "Nd"(port));
	return r;
}

static uint16_t mtx_pit_counter(void)
{
	mtx_outb(0x43, 0x00);              /* latch channel 0 */
	{
		uint8_t lo = mtx_inb(0x40);
		uint8_t hi = mtx_inb(0x40);
		return (uint16_t)((hi << 8) | lo);
	}
}

static void mtx_engine_policy(void)
{
	uint8_t buf[144];
	/* THE INTRA-FRAME TICK DELTA - the last thing needed to pin the clock. The game's
	   counter advances exactly one per frame, but WHO advances it? Sampling it here, at
	   the start of the frame's work, and again at the log point below, separates the two:
	     the delta is sometimes >= 1 -> an IRQ fired while the guest was running: IRQ0 is
	        live, and it is running at ~16 Hz despite the PIT being programmed for 35 Hz
	     the delta is ALWAYS 0       -> the counter never moves while the frame's work
	        runs, so something advances it at a frame boundary, i.e. the engine itself */
	uint32_t t_frame_start = *(volatile uint32_t *)(uintptr_t)(doom_data_segment + 0x2913cu);
	/* THE WORK'S SHARE OF THE PERIOD, in the emulated timebase. The tick delta showed the
	   frame's work never overlaps a tick, but not how LONG the work is: if it is a small
	   fraction of the ~62 ms period, the pace is a WAIT and the machine is idle most of
	   the time (and the fix is to remove the wait); if it is most of the period, the ring
	   is work-bound and the fix is in the ring's own per-frame code. The PIT counter is
	   1.193182 MHz and does not alias over a few milliseconds, so this measures it. */
	uint16_t pit_work_start = mtx_pit_counter();

	mtx_frame_no++;

	/* early frames = the room the demo starts in, which is the room the effect has
	   to be visible in */
	mtx_engine_video();
	mtx_engine_switch();
	mtx_engine_stack_water();
	mtx_present_confirm();
	mtx_engine_depth_check();
	mtx_engine_doom_screen_check();
	mtx_engine_probe_check();

	// instrumentation: prove the frame path keeps running after the first switch
	/* Every 50 frames (and the first 40): a 50-frame sample cannot distinguish "the engine
	   advances the tick counter itself" from "an independent clock ticks once per frame" -
	   both average 1.0. That question was settled separately (verify/tick_delta.sh: 215 of
	   216 consecutive frames advanced exactly one tick), so the sampling is back to sparse. */
	if(mtx_frame_no <= 40u || (mtx_frame_no % 50u) == 0u)
	{
		/* I_GetTime() IS THE ENGINE'S TIME SOURCE (a trampoline into the ACE image),
		   and it belongs in this line.
		   The frame rate (16/s per instance) does not respond to the emulated CPU's
		   speed, so it is set by a clock; and it did not respond to two patches of the
		   base image's PIT divisor either, which says the divisor that matters is not
		   that one. Comparing the RATE OF CHANGE of this counter with the frame rate
		   decides it: if t and frame advance together the engine is genuinely one
		   frame per tick, and the tick rate is what to raise; if t advances faster,
		   the frames are duplicates and the engine is not tick-gated at all. */
		/* raw= IS READ STRAIGHT OUT OF THE GAME'S MEMORY, bypassing I_GetTime. The
		   engine's trampolines are rewritten at load time (asm.S says the I_FinishUpdate
		   placeholder "will be overwritten by init_draw()"), so I_GetTime may not be the
		   game's function by the time this runs. If t= and raw= advance together, I_GetTime
		   really is the game's raw tick counter; if raw= runs faster, the engine
		   substituted its own clock and the pace is the engine's own loop rate.
		   The address needs doom_data_segment: the game's image is RELOCATED at load, so
		   its link-time addresses are not its runtime addresses. Measured: reading flat
		   0x2913c returned a constant 0xCDCDCDCD (fill memory) - the wrong address, not a
		   frozen counter. The engine already does this for the game's screen variable
		   (MTX_DOOM_SCREEN_VAR = 0x74FC4, read as doom_data_segment + offset). */
		doom_sprintf(buf, (const uint8_t *)"[MTX] frame %u child=%u t=%u raw=%u pit=%u bios=%u gametic=%u lt=%u\n",
		             mtx_frame_no, (uint32_t)mtx_child_live,
		             (uint32_t)I_GetTime(),
		             *(volatile uint32_t *)(uintptr_t)(doom_data_segment + 0x2913cu),
		             (uint32_t)mtx_pit_counter(),
		             *(volatile uint32_t *)(uintptr_t)0x46cu,   /* BIOS tick counter, 18.2 Hz, monotonic */
		             gametic, leveltime);
		mtx_log((const char *)buf);

		/* the work's duration in emulated time, same sparse schedule */
		doom_sprintf(buf, (const uint8_t *)"[MTX] work frame %u counts=%u\n",
		             mtx_frame_no,
		             (uint32_t)((uint16_t)(pit_work_start - mtx_pit_counter())));
		mtx_log((const char *)buf);

		/* the intra-frame delta, on the same sparse schedule as the line above */
		doom_sprintf(buf, (const uint8_t *)"[MTX] intra frame %u d=%u\n",
		             mtx_frame_no,
		             *(volatile uint32_t *)(uintptr_t)(doom_data_segment + 0x2913cu) - t_frame_start);
		mtx_log((const char *)buf);
	}

	/* Once the loaded image has run to the end (it yields once, then finishes),
	   say what it left behind. This is the evidence that a code image fetched
	   from the WAD, parked at a depth-owned address and jumped to really ran
	   there: the guest reports the magic it wrote and the entry address it
	   computed for itself, and both must match what the loader used. */
	if(!mtx_hs.ldr_guest_ok && mtx_child_live && !mtx_alive(1)
	   && mtx_hs.ldr_report[1])
	{
		uint32_t ok = (mtx_hs.ldr_report[0] == MTX_LDR_GUEST_VERSION
		            && mtx_hs.ldr_report[1] == mtx_hs.ldr_guest_entry);
		doom_sprintf(buf, (const uint8_t *)
		             "[MTX] guest %s: magic %u addr %u loaded %u zone %u\n",
		             ok ? "OK" : "MISMATCH",
		             mtx_hs.ldr_report[0], mtx_hs.ldr_report[1],
		             mtx_hs.ldr_guest_entry, mtx_hs.ldr_report[3]);
		mtx_log((const char *)buf);
		mtx_hs.ldr_guest_ok = 1;
	}

	/* Take turns. A level hands the frame back at its own boundary (through the
	   host's service - see mtx_host_take_frame), and the root hands it over again
	   here. The gate is LIVENESS, not the old guest-demo flag: an engine instance
	   never finishes, it yields, so `mtx_child_live` (set when a pushed payload
	   returns) says nothing about it - measured, it stayed 0 while the depth was
	   running frames and handing them back. "Is there anyone to hand a frame to" is
	   the ring's own question, and from the root the answer is the root itself when
	   no child exists. */
	/* Crashed depths: their screens' countdown, and their reboot. A reboot takes
	   this frame's turn. Before the test below, which is false when every child is
	   down - and that is exactly when a reboot is most wanted. */
	if(mtx_fault_policy())
		return;

	if(mtx_depth() != MTX_ROOT_DEPTH || mtx_ring_next(MTX_ROOT_DEPTH) == MTX_ROOT_DEPTH)
		return;

	if((mtx_frame_no % 10u) == 0u)
		mtx_dump_words("depth stack (ctx[1].esp) from the root",
		               (uint32_t)(uintptr_t)mtx_hs.ctx[1].esp);

	if((mtx_frame_no % MTX_DEMO_INTERVAL) == 0u)
	{
		/* The RING turns: the root hands the frame to the next live level, exactly
		   as every level hands it back to its own next one. */
		mtx_request_switch(mtx_sched_next(MTX_ROOT_DEPTH));
	}
}

/* TEMPORARY: dump a few words at an address, for comparing a depth's stack before
   the switch that saves it with the same stack at the switch that restores it. */
static void mtx_dump_words(const uint8_t *what, uint32_t addr)
{
	uint8_t buf[176];
	const uint32_t *p = (const uint32_t *)(uintptr_t)addr;

	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] %s at %u: %08X %08X %08X %08X %08X %08X\n",
	             what, addr, p[0], p[1], p[2], p[3], p[4], p[5]);
	mtx_log((const char *)buf);
}

/*
 * The host's frame service, as a depth sees it.
 *
 * Called BY a depth through the pointer in its parameter block (mtx_params.h), at
 * the depth's own frame boundary, to hand the frame back to the root. This code is
 * the host's - the pointer points into the root's image - so `mtx_hs` inside it is
 * the ROOT's state object: the contexts, the registries and the switch all belong
 * to the root, which is exactly what a depth cannot reach with its own copy of the
 * same functions.
 *
 * It is the same request/service pair the root uses when it wants the depth, so a
 * hand-back is not a special case: request, then service at the boundary. When the
 * root later switches back, this call RETURNS, on the depth's own stack, exactly
 * where it left off - that is what makes the two instances take turns.
 */
void mtx_host_take_frame(void)
{
	/* TEMPORARY: how far a hand-back gets. The host function runs on the DEPTH's
	   stack - that is the point of it - so if the switch it performs faults, these
	   lines are the only record of which part was reached: the depth's own logging
	   is the instance's copy of this engine, and it does not come back to say. */
	mtx_log("[MTX] hand-back: entered the host service\n");
	/* The RING, from a level's side: hand the frame to the NEXT live level, which
	   at the deepest level is the wrap back to the root. Hardcoding the root here
	   is what made this a two-body ping-pong rather than a ring of N. */
	mtx_request_switch(mtx_sched_next((uint8_t)mtx_depth()));
	mtx_log("[MTX] hand-back: request set, servicing\n");
	mtx_frame_tick();
	mtx_log("[MTX] hand-back: returned (the host handed the frame back)\n");
}

/*
 * The switch, and the inset it turns on.
 *
 * The switch is a key the ROOT reads while it runs - Doom's own key state, which
 * is per-depth, so the root reading it does not disturb the depth. It toggles on
 * the LEADING edge: a key held down is one switch, not one per frame.
 *
 * What it turns on is the picture that makes the nesting legible. A depth's frames
 * already reach the screen when that depth is the active one, and then they are
 * simply a Doom frame - the same level, the same status bar, and nothing on a
 * recording to say which of the two instances produced it. So instead the root
 * composites the depth's last frame INTO its own frame, at half scale in a boxed
 * corner: the outer instance renders the inner instance, which is what "Doom
 * inside Doom" has to look like to be worth recording.
 *
 * Runs at the frame boundary, i.e. after the 3D view has been rendered into this
 * depth's buffer and before the status bar is drawn at the bottom - so the inset
 * lands in the frame that gets blitted and nothing paints over it.
 */
/* HOW LONG THE TELEPORT EFFECT LASTS, in host frames.
 *
 * There is no overlay any more (the screen is one instance's frame, full screen,
 * and the key MOVES the viewer), so a switch is a change of the whole picture -
 * which needs a transition or it reads as a jump cut. 8 host frames is a bit over
 * half a second at the measured rate: long enough to see the sweep travel, short
 * enough that it is a transition and not a pause. */
#define MTX_FX_FRAMES  8u

/*
 * THE SWITCH KEY, FROM ONE AUTHORITY.
 *
 * The measurement first, because the design follows from it and not the other way
 * round. The BIOS keyboard ring at 0040:001A - head, tail, 16 words of scancode at
 * 0040:001E - does NOT move while the key is held: sampled every frame of a press,
 * head and tail stayed equal, so nothing machine-global carries the input at all.
 * Doom 1.9 installs its own INT 9 handler and does not chain to the BIOS one. That
 * leaves Doom's own key array as the only channel, and that array is Doom's DATA: it
 * is snapshot state, so each depth has its own copy and a press lands in whichever
 * copy was loaded when the interrupt arrived.
 *
 * Which is why every earlier version of this toggled twice, and the two mechanisms
 * that were tried are the same mistake in different clothes:
 *   - a per-depth tracker CLEARED at the start of a slice. A key that is still held
 *     then re-asserts itself into the restored copy and fires a second edge:
 *     measured, `inset -> depth 1` at frame 285 and `inset -> depth 2` at 289, from
 *     ONE held key.
 *   - a dead-time window, which only delays the same second edge - and at a 4-frame
 *     slice leaves barely any frame that may see the key at all.
 * Both ask the copies what the key is doing. The copies cannot answer that question:
 * each one knows only the events that landed in IT.
 *
 * So there is ONE answer, and it lives outside the snapshots. `mtx_hs.key_state` is a
 * single word in HOST memory, reachable from the root directly and from a depth
 * through `params->key_auth`, and the rule is the same on both sides:
 *
 *   1. every frame, the copy is compared with what THIS copy said the last time it
 *      was looked at (`mtx_key_last`, which lives and is restored with the copy). If
 *      it moved, an event landed HERE: the copy is the news, and it is written to the
 *      authority - a press the authority had not seen is the edge, which the host
 *      toggles on or a depth reports as `switch_req`.
 *   2. if it did not move, nothing landed here, and the restored value is merely what
 *      this depth saw before the events went to another copy - knowably stale. The
 *      copy is FORCED to the authority, and a stale "down" is overwritten with the
 *      truth instead of being turned into a fresh edge.
 *   Either way the tracker is left equal to the authority, never cleared: clearing is
 *   what turned a still-held key into a second edge (above).
 *
 * This replaced "force the copy at the FIRST frame of a slice", which was blind to
 * events: Doom handles the tic's events before the frame boundary, so a release the
 * depth received on the first frame of its slice was overwritten with the stale
 * "down" - measured, in a human's run, the switch key down in every depth for ~40 s,
 * i.e. until a press and release happened to land in later frames. It is the same
 * rule the other keys already follow (mtx_keys_route).
 *
 * A held key is one edge because the authority reads "down" from the first frame of
 * the press to the release, and typematic repeats do not move the copy. A press and a
 * release that both land inside ONE frame of one context are still missed - a
 * sub-frame tap, which is why the recorder holds the key instead of tapping it.
 */
static uint32_t *mtx_key_auth(void)
{
	mtx_depth_params_t *me = mtx_self();

	if(me && me->key_auth)
		return (uint32_t *)(uintptr_t)me->key_auth;

	/* The root IS the host, so this is host memory too - the same word, not a copy
	   of it: that is the entire point. */
	return &mtx_hs.key_state;
}

/* What this copy of the key array said the last time it was looked at. Same section
   as mtx_keys_seen, for the same reason: it belongs to the copy. */
__attribute__((section(".data"))) static uint8_t mtx_key_last;

/* 1 on a LEADING EDGE - a press the authority had not seen - and 0 otherwise
   (including on a release, which still updates the authority: that is what re-arms
   the next press). A copy that has not moved is forced to the authority. */
static uint32_t mtx_key_observe(void)
{
	uint32_t *auth = mtx_key_auth();
	uint32_t down = gamekeydown[MTX_SWITCH_KEY] ? 1u : 0u;
	uint32_t edge = 0;

	if(down != mtx_key_last)
	{
		edge = down && !*auth;
		*auth = down;
	} else
		gamekeydown[MTX_SWITCH_KEY] = *auth ? 1u : 0u;

	mtx_key_last = *auth ? 1u : 0u;
	return edge;
}

/*
 * START THE TELEPORT: the transition AND its sound, from one depth's frame to
 * another's. `from` and `to` are DEPTHS rather than buffers, so the caller does not
 * have to know which buffer belongs to which view.
 *
 * The sound is Doom's OWN teleport sound, resolved through the engine's sound table
 * by name (`sfx_id_by_name`, sound.c) instead of written as an index - and resolved
 * once, with the failure (0) cached too, so a name the table does not carry does not
 * re-walk the table on every switch. Playing it from the HOST is deliberate: the
 * host is the one that decided the switch, and the sound device is the root's.
 */
static void mtx_fx_start(uint8_t from, uint8_t to)
{
	mtx_hs.fx_from   = (uint32_t)(uintptr_t)mtx_hs.screens[from];
	mtx_hs.fx_to     = (uint32_t)(uintptr_t)mtx_hs.screens[to];
	mtx_hs.fx_total  = MTX_FX_FRAMES;
	mtx_hs.fx_frames = MTX_FX_FRAMES;

	if(!mtx_hs.fx_played)
		mtx_hs.fx_played = (uint32_t)sfx_id_by_name((const uint8_t *)"telept");

	if(mtx_hs.fx_played)
		S_StartSound(0, mtx_hs.fx_played);
}

static void mtx_engine_switch(void)
{
	/* (A measurement lived here and its RESULT is what the key authority is built
	   on, so it is written down instead of the code that produced it: the BIOS
	   keyboard ring at 0040:001A never moved while the switch key was held - head
	   and tail stayed equal on every sampled frame of a press - so nothing
	   machine-global carries the input. Doom 1.9 installs its own INT 9 handler and
	   does not chain to the BIOS one, and the ring is dead. That leaves Doom's own
	   key array as the only channel, and that array is snapshot state.) */
	uint8_t  dl;
	/* The host is a slice too, and its own copy of Doom's key array has just been
	   restored - saved BEFORE the children consumed the events that followed.
	   mtx_key_observe tells that stale copy from a fresh event by itself (see
	   mtx_key_auth), so nothing has to be adopted here first. Note this code runs
	   only in the ROOT's copy of the engine - an instance returns earlier in the
	   frame path (its own branch) - so `mtx_alive` below is the host's answer, not
	   an empty object's. (`slice_gen` / `slice_seen` fed the adoption that used to
	   be here; the fields stay so the parameter block keeps its layout.) */

	/* The key, from either side: the root's own edge, or a press a child saw while
	   it was the active one and reported in its own block. Both go through the SAME
	   authority word, which is what keeps one physical press from being two edges -
	   the side that saw it first writes the authority, and the other side then finds
	   its copy equal to it. */
	{
		uint8_t req = 0;

		for(dl = 1; dl < MTX_MAX_DEPTH; dl++)
			if(mtx_alive(dl) && mtx_hs.params[dl].switch_req)
			{
				mtx_hs.params[dl].switch_req = 0;
				req = 1;
			}

		{
			/* The host's own edge, through the same authority the depths use. */
			uint32_t edge = mtx_key_observe();

			if(req || edge)
			{
				uint8_t old = mtx_hs.transport;
				uint8_t next = old;
				uint8_t k;

				/* THE TRANSPORT. The viewer moves INTO the next live depth, and from
				   the deepest one back to the root - which is the ring's own order,
				   the one its screen-walls already show (mtx_ring_next). So going one
				   level in is going one level along the picture, and the loop closes
				   without a special case for the deepest level. */
				for(k = 1; k <= MTX_MAX_DEPTH; k++)
				{
					uint8_t cand = (uint8_t)((old + k) % MTX_MAX_DEPTH);

					if(mtx_alive(cand))
					{
						next = cand;
						break;
					}
				}

				mtx_hs.transport = next;
				mtx_hs.present_depth = next;

				/* The transition, and its sound. Started AFTER the transport moved,
				   so `to` is the buffer the screen ends up on. */
				mtx_fx_start(old, next);

				{
					uint8_t buf[224];
					doom_sprintf(buf, (const uint8_t *)
					             "[MTX] transport depth %u -> %u at frame %u "
					             "(authority %u, child req %u, own edge %u, "
					             "effect %u frames, sound %u)\n",
					             (uint32_t)old, (uint32_t)next, mtx_frame_no,
					             (uint32_t)mtx_hs.key_state,
					             (uint32_t)req, (uint32_t)edge,
					             MTX_FX_FRAMES, mtx_hs.fx_played);
					mtx_log((const char *)buf);
				}
			}
		}
	}

	/* Tell every running depth what the picture is: the canvas, WHICH depth the
	   viewer is in, and which level its screen-walls show (mtx_params.h). Host
	   memory the instances already read, so this is only the host keeping the shared
	   description current. Every live depth, because the answers differ per depth:
	   the ring shows level d the frame of the next level, and the deepest level the
	   root's.

	   There is no composite here any more. The screen is ONE instance's frame, full
	   screen, and the host has already named it for every depth (mtx_engine_video):
	   the switch is a change of WHICH frame that is, not a rectangle drawn inside
	   another one. */
	uint32_t live = 0;

	for(dl = 0; dl < MTX_MAX_DEPTH; dl++)
		if(mtx_alive(dl) || mtx_hs.down[dl])
			live++;		/* a crashed level keeps its place in the picture */
	for(dl = 1; dl < MTX_MAX_DEPTH; dl++)
	{
		if(!mtx_alive(dl))
			continue;
		mtx_hs.params[dl].ring       = live;
		mtx_hs.params[dl].canvas     = (uint32_t)(uintptr_t)mtx_hs.screens[0];
		mtx_hs.params[dl].transport  = mtx_hs.transport;
		mtx_hs.params[dl].screen_src =
			(uint32_t)(uintptr_t)mtx_hs.screens[mtx_ring_show(dl)];
		mtx_hs.params[dl].down_mask  = mtx_down_mask();
		mtx_hs.params[dl].fault_seq  = mtx_hs.fault_total;
	}
}

/*
 * WHY THE SCREEN IS ONE INSTANCE'S FRAME AND NOT A COMPOSITE.
 *
 * The main area has to come from ONE instance, and the interesting part is that
 * this is a measurement rather than a preference. When a depth painted its own view
 * into the shared canvas, the picture alternated between instances every time
 * control changed hands - tolerable at 30-frame slices and wrong at 1-frame ones:
 * measured on adjacent captured frames (0.05 s apart), 50% of the main view and 67%
 * of the status bar differed, i.e. the status bar's numbers switched between two
 * sessions faster than anyone can read them.
 *
 * So the host names ONE buffer for every depth's blit (mtx_engine_video), and WHICH
 * buffer that is, is now the thing the switch changes: the viewer is IN one instance
 * at a time, and the key moves them to the next one round the ring. The nested views
 * are not lost - they are the screen-textured walls inside each level, which the
 * level WADs plant and mtx_screen_paint fills from the ring's next depth, so a level
 * still shows the one inside it without any overlay.
 */

/*
 * Is the depth really painting, and whose pixels are on the screen?
 *
 * Runs in the instance's own copy of the engine (its frame boundary reaches here),
 * so it compares what video memory holds with the very buffer this depth draws
 * into - and counts how many of the 16000 dwords agree. Nothing roundabout: if the
 * screen were showing the root's frame instead, the count would be small, and it is
 * the instance's own memory being compared either way.
 *
 * The three addresses say the same thing from the other side: the region the HOST
 * set aside, the engine's own screen_buffer as pinned for this depth, and Doom's
 * own screens[0] - the renderer writes through the last one. If they ever disagree,
 * the picture on the screen is not coming from where the host thinks it is.
 */
static void MTX_FRAME_TICK_ABI mtx_engine_self_check(mtx_depth_params_t *me)
{
	uint8_t buf[256];
	uint8_t *mine = (uint8_t *)me->screen;
	uint32_t *sb = (uint32_t *)screen_buffer;
	uint32_t *dv = (uint32_t *)(uintptr_t)(doom_data_segment + MTX_DOOM_SCREEN_VAR);
	uint32_t same = 0, y, x;
	const uint8_t *vga = (const uint8_t *)(uintptr_t)0xA0000;

	if(!mine || (me->frames % MTX_SELF_CHECK_EVERY) != 0u)
		return;

	/* Is THIS depth's frame the one on the screen? Since the transport change the
	   answer is all-or-nothing and about the WHOLE frame: when the viewer is in this
	   depth, every pixel of video memory is this depth's frame (the host named this
	   buffer for every depth's blit), and when the viewer is elsewhere, none of it
	   is. Sampled as a count rather than compared whole, because the depth is
	   rendering into its own buffer while this runs - the last rows can legitimately
	   differ from what the screen still shows. The expected counts are therefore
	   "nearly all" and "nearly none", and the log says which. */
	for(y = 0; y < SCREENHEIGHT; y += 2u)
		for(x = 0; x < SCREENWIDTH; x += 2u)
			if(vga[y * SCREENWIDTH + x] == mine[y * SCREENWIDTH + x])
				same++;

	/* GAMETIC AND LEVELTIME ARE IN THIS LINE ON PURPOSE, and they are the answer to
	   "what paces the frame rate?". The frame counter alone cannot say: a frame that
	   repeats the same tic looks identical to a frame that advanced one. Logging
	   Doom's own tic counter beside the frame number gives the tics-per-frame ratio,
	   and with the frame rate already measured against the wall clock that yields the
	   TIC RATE in tics per second - which is what decides whether the tic clock is the
	   gate (in which case raising it raises the frame rate) or whether the engine is
	   simply rendering slower than the clock allows (in which case it cannot). */
	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] depth %u frame %u gametic %u leveltime %u: screen region %u, engine screen_buffer %u, "
	             "doom screens[0] %u; the screen is THIS depth's frame in %u/%u "
	             "sampled pixels - transport %u, so it %s\n",
	             (uint32_t)me->depth, me->frames, gametic, leveltime,
	             (uint32_t)(uintptr_t)mine, (uint32_t)(uintptr_t)sb,
	             (uint32_t)(uintptr_t)*dv, same, (SCREENHEIGHT / 2u) * (SCREENWIDTH / 2u),
	             (uint32_t)me->transport,
	             (me->transport == me->depth) ? "SHOULD be (this depth is the one the "
	                                            "viewer is in)" : "should NOT be");
	mtx_log((const char *)buf);
}

/*
 * ONE KEYBOARD FOR THE WHOLE RING.
 *
 * Doom's key array (`gamekeydown`) is Doom DATA, so every depth has its own copy,
 * and a key event lands in whichever copy is loaded when the interrupt arrives. A
 * held "forward" therefore walked one depth only: measured, the walking clip's
 * viewer stood still as soon as it was transported into depth 1. So every depth,
 * at its frame boundary, pushes what changed in ITS copy since it last looked (an
 * event that landed here) into one shared state in host memory, then adopts that
 * state. Every depth sees one keyboard, and the views walk together. The switch
 * key is left alone: it has its own authority (mtx_key_auth) and edge logic.
 */
__attribute__((section(".data"))) static uint8_t mtx_keys_seen[256];

static void mtx_keys_route(mtx_depth_params_t *me)
{
	uint8_t *shared = me ? (uint8_t *)(uintptr_t)me->keys : mtx_hs.keys;
	uint32_t k;

	if(!shared)
		return;
	for(k = 0; k < 256u; k++)
	{
		uint8_t v = gamekeydown[k] ? 1u : 0u;

		if(k == MTX_SWITCH_KEY)
			continue;
		if(v != mtx_keys_seen[k])
			shared[k] = v;
		gamekeydown[k] = shared[k];
		mtx_keys_seen[k] = shared[k];
	}
}

/*
 * THE DEPTH BADGE: which instance a picture is, drawn into the instance's own frame.
 *
 * Into the depth's OWN framebuffer, after its screen-walls are painted, on purpose:
 * that frame is also what the previous depth's screen-walls show, so every nested
 * picture carries its own label, and a viewer can read the ring - "0 shows 1 shows
 * 2 shows 0" - off one frame. Top right (Doom's messages are top left), inside the
 * 3D view, which the renderer redraws every frame. The border is yellow on the
 * depth the viewer is in and grey on the nested ones; the dots are the ring, this
 * depth filled; the number under them is this depth's own frame rate, measured on
 * the BIOS tick (wall time).
 */
static const uint8_t mtx_glyphs[][8] =
{
	/* char, then 7 rows of 5 bits. The whole upper case and the punctuation an
	   error message uses: the crash screen prints the depth's own message. */
	{'0', 0x0E,0x11,0x13,0x15,0x19,0x11,0x0E},
	{'1', 0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},
	{'2', 0x0E,0x11,0x01,0x02,0x04,0x08,0x1F},
	{'3', 0x1F,0x02,0x04,0x02,0x01,0x11,0x0E},
	{'4', 0x02,0x06,0x0A,0x12,0x1F,0x02,0x02},
	{'5', 0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},
	{'6', 0x06,0x08,0x10,0x1E,0x11,0x11,0x0E},
	{'7', 0x1F,0x01,0x02,0x04,0x08,0x08,0x08},
	{'8', 0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E},
	{'9', 0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C},
	{'A', 0x0E,0x11,0x11,0x1F,0x11,0x11,0x11},
	{'B', 0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E},
	{'C', 0x0E,0x11,0x10,0x10,0x10,0x11,0x0E},
	{'D', 0x1C,0x12,0x11,0x11,0x11,0x12,0x1C},
	{'E', 0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F},
	{'F', 0x1F,0x10,0x10,0x1E,0x10,0x10,0x10},
	{'G', 0x0E,0x11,0x10,0x17,0x11,0x11,0x0F},
	{'H', 0x11,0x11,0x11,0x1F,0x11,0x11,0x11},
	{'I', 0x0E,0x04,0x04,0x04,0x04,0x04,0x0E},
	{'J', 0x07,0x02,0x02,0x02,0x02,0x12,0x0C},
	{'K', 0x11,0x12,0x14,0x18,0x14,0x12,0x11},
	{'L', 0x10,0x10,0x10,0x10,0x10,0x10,0x1F},
	{'M', 0x11,0x1B,0x15,0x15,0x11,0x11,0x11},
	{'N', 0x11,0x11,0x19,0x15,0x13,0x11,0x11},
	{'O', 0x0E,0x11,0x11,0x11,0x11,0x11,0x0E},
	{'P', 0x1E,0x11,0x11,0x1E,0x10,0x10,0x10},
	{'Q', 0x0E,0x11,0x11,0x11,0x15,0x12,0x0D},
	{'R', 0x1E,0x11,0x11,0x1E,0x14,0x12,0x11},
	{'S', 0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E},
	{'T', 0x1F,0x04,0x04,0x04,0x04,0x04,0x04},
	{'U', 0x11,0x11,0x11,0x11,0x11,0x11,0x0E},
	{'V', 0x11,0x11,0x11,0x11,0x11,0x0A,0x04},
	{'W', 0x11,0x11,0x11,0x15,0x15,0x15,0x0A},
	{'X', 0x11,0x11,0x0A,0x04,0x0A,0x11,0x11},
	{'Y', 0x11,0x11,0x11,0x0A,0x04,0x04,0x04},
	{'Z', 0x1F,0x01,0x02,0x04,0x08,0x10,0x1F},
	{':', 0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00},
	{'.', 0x00,0x00,0x00,0x00,0x00,0x0C,0x0C},
	{',', 0x00,0x00,0x00,0x00,0x0C,0x04,0x08},
	{'-', 0x00,0x00,0x00,0x1F,0x00,0x00,0x00},
	{'!', 0x04,0x04,0x04,0x04,0x04,0x00,0x04},
	{'?', 0x0E,0x11,0x01,0x02,0x04,0x00,0x04},
	{'/', 0x01,0x01,0x02,0x04,0x08,0x10,0x10},
	{'(', 0x02,0x04,0x08,0x08,0x08,0x04,0x02},
	{')', 0x08,0x04,0x02,0x02,0x02,0x04,0x08},
	{'\'', 0x04,0x04,0x08,0x00,0x00,0x00,0x00},
	{'_', 0x00,0x00,0x00,0x00,0x00,0x00,0x1F},
	{'%', 0x18,0x19,0x02,0x04,0x08,0x13,0x03},
	{'=', 0x00,0x00,0x1F,0x00,0x1F,0x00,0x00},
	{'[', 0x0E,0x08,0x08,0x08,0x08,0x08,0x0E},
	{']', 0x0E,0x02,0x02,0x02,0x02,0x02,0x0E},
	{'#', 0x0A,0x0A,0x1F,0x0A,0x1F,0x0A,0x0A},
	{'+', 0x00,0x04,0x04,0x1F,0x04,0x04,0x00},
	{'<', 0x02,0x04,0x08,0x10,0x08,0x04,0x02},
	{'>', 0x08,0x04,0x02,0x01,0x02,0x04,0x08},
	{'"', 0x0A,0x0A,0x00,0x00,0x00,0x00,0x00},
	{'*', 0x00,0x04,0x15,0x0E,0x15,0x04,0x00},
};

#define MTX_COL_WHITE   4u	/* PLAYPAL indices, read from DOOM2.WAD */
#define MTX_COL_BLACK   0u
#define MTX_COL_YELLOW  231u
#define MTX_COL_GREY    97u
#define MTX_COL_BLUE    200u	/* PLAYPAL: pure blue */
#define MTX_COL_RED     176u	/* PLAYPAL: bright red */

static void mtx_rect(uint8_t *fb, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t c)
{
	uint32_t i, j;

	for(j = y; j < y + h && j < SCREENHEIGHT; j++)
		for(i = x; i < x + w && i < SCREENWIDTH; i++)
			fb[j * SCREENWIDTH + i] = c;
}

static void mtx_text(uint8_t *fb, uint32_t x, uint32_t y, const char *t, uint32_t sc, uint8_t c)
{
	for(; *t; t++, x += 6u * sc)
	{
		uint32_t g, r, b;
		uint8_t ch = (uint8_t)*t;

		if(ch >= 'a' && ch <= 'z')
			ch = (uint8_t)(ch - 'a' + 'A');
		for(g = 0; g < sizeof(mtx_glyphs) / sizeof(mtx_glyphs[0]); g++)
			if(mtx_glyphs[g][0] == ch)
				break;
		if(g == sizeof(mtx_glyphs) / sizeof(mtx_glyphs[0]))
			continue;			/* a space, or a glyph we do not have */
		for(r = 0; r < 7u; r++)
			for(b = 0; b < 5u; b++)
				if(mtx_glyphs[g][1 + r] & (0x10u >> b))
					mtx_rect(fb, x + b * sc, y + r * sc, sc, sc, c);
	}
}

__attribute__((section(".data"))) static uint32_t mtx_badge_frames, mtx_badge_bios, mtx_badge_fps;

static void mtx_badge(mtx_depth_params_t *me)
{
	uint8_t *fb = (uint8_t *)screen_buffer;
	uint32_t d = me ? me->depth : MTX_ROOT_DEPTH;
	uint32_t viewed = me ? (me->transport == me->depth) : (mtx_hs.transport == MTX_ROOT_DEPTH);
	uint32_t bios = *(volatile uint32_t *)(uintptr_t)0x46cu;
	uint32_t i, x0 = 214u, y0 = 4u, ring = 1;
	char line[8];

	if(!fb)
		return;
	if(me)
		ring = me->ring;
	else
		for(i = 0; i < MTX_MAX_DEPTH; i++)
			if(mtx_alive((uint8_t)i) || mtx_hs.down[i])
				ring = i + 1u;
	if(ring < 1u || ring > MTX_MAX_DEPTH)
		ring = 1u;

	/* frames per second over about a second of wall time (18 BIOS ticks) */
	mtx_badge_frames++;
	if(!mtx_badge_bios)
		mtx_badge_bios = bios;
	else if(bios - mtx_badge_bios >= 18u)
	{
		mtx_badge_fps = (mtx_badge_frames * 182u / (bios - mtx_badge_bios) + 5u) / 10u;
		mtx_badge_frames = 0;
		mtx_badge_bios = bios;
	}

	mtx_rect(fb, x0, y0, 102u, 36u, viewed ? MTX_COL_YELLOW : MTX_COL_GREY);
	mtx_rect(fb, x0 + 2u, y0 + 2u, 98u, 32u, MTX_COL_BLACK);

	line[0] = 'D'; line[1] = 'E'; line[2] = 'P'; line[3] = 'T'; line[4] = 'H';
	line[5] = ' '; line[6] = (char)('0' + d % 10u); line[7] = 0;
	mtx_text(fb, x0 + 6u, y0 + 5u, line, 2u, MTX_COL_WHITE);

	for(i = 0; i < ring; i++)
	{
		uint32_t down = me ? (me->down_mask >> i) & 1u : mtx_hs.down[i];
		uint8_t c = (i == d) ? MTX_COL_YELLOW : down ? MTX_COL_RED : MTX_COL_GREY;

		mtx_rect(fb, x0 + 6u + i * 10u, y0 + 24u, 7u, 7u, c);
		if(i != d)
			mtx_rect(fb, x0 + 7u + i * 10u, y0 + 25u, 5u, 5u, MTX_COL_BLACK);
	}

	i = mtx_badge_fps > 99u ? 99u : mtx_badge_fps;
	line[0] = (char)(i >= 10u ? '0' + i / 10u : ' ');
	line[1] = (char)('0' + i % 10u);
	line[2] = ' '; line[3] = 'F'; line[4] = 'P'; line[5] = 'S'; line[6] = 0;
	mtx_text(fb, x0 + 58u, y0 + 24u, line, 1u, MTX_COL_WHITE);
}

/*
 * EACH DEPTH'S OWN GAME CLOCK.
 *
 * Doom's I_GetTime (load 0x19C10, `mov eax,[0x2913c]; ret`) is redirected here by
 * the hook below, so while the ring runs the game sees `mtx_vt_now`, and the frame
 * boundary decides how far it moves. Each depth installs the hook from its own copy
 * of the engine, so the patch is per-depth like every other one (hook isolation).
 *
 * Why. The tick counter is Doom DATA, so it was part of every snapshot: a depth's
 * clock only moved while that depth was loaded. Measured with rdtsc in emulated
 * time: the root, whose own work is ~1,800 kcycles a frame, spent ~4,300 a frame -
 * one 35 Hz tic - spinning in TryRunTics for its next tic, every frame. Sharing the
 * real counter instead was measured too, and is worse: every depth then simulates
 * 35 tics a second of its world, catching up 4-8 tics in one frame after a slice
 * away, and the tic logic eats the machine.
 *
 * So, per frame: the depth the viewer is IN follows wall time (0..4 tics), which is
 * what makes the picture move at Doom's speed - it waits only when it is AHEAD of
 * wall time, like stock Doom; every other depth moves exactly one tic - slow motion
 * inside the screen-walls, with no catch-up to pay for and no wait. Wall time is the BIOS tick
 * (0040:006C, 18.2065 Hz, outside every snapshot): the game counter runs fast in a
 * ring (measured ~44/s against Doom's 35), so it cannot be the reference.
 *
 * Between frame boundaries the clock is frozen, EXCEPT in a loop that waits on time
 * (the level-start wipe spins on I_GetTime): a frozen clock hangs it - measured, the
 * root stopped at its frame 2. Many reads inside one frame mean something is
 * waiting, and then time flows, forwards only.
 */
__attribute__((section(".data"))) static uint32_t mtx_vt_now, mtx_vt_on, mtx_vt_real, mtx_vt_calls;
__attribute__((section(".data"))) static uint32_t mtx_vt_bios0, mtx_vt_off, mtx_vt_was_v;

uint32_t __attribute((regparm(2),no_caller_saved_registers)) mtx_i_gettime(void)
{
	uint32_t real = *(volatile uint32_t *)(uintptr_t)(doom_data_segment + 0x2913cu);

	if(!mtx_vt_on)
		return real;
	if(++mtx_vt_calls > 256u)
	{
		uint32_t v = mtx_vt_now + (real - mtx_vt_real);

		if((int32_t)(v - mtx_vt_now) > 0)
			mtx_vt_now = v;
		mtx_vt_real = real;
	}
	return mtx_vt_now;
}

static const hook_t mtx_vt_hooks[] __attribute__((used,section(".hooks"),aligned(4))) =
{
	{0x00019C10, CODE_HOOK | HOOK_JMP_ACE, (uint32_t)mtx_i_gettime},
};

static void mtx_vtime(mtx_depth_params_t *me)
{
	uint32_t real = *(volatile uint32_t *)(uintptr_t)(doom_data_segment + 0x2913cu);
	uint32_t bios = *(volatile uint32_t *)(uintptr_t)0x46cu;
	uint32_t is_v, d = 1;

	if(me)
		is_v = (me->transport == me->depth);
	else
	{
		/* the root keeps Doom's own clock until there is a ring to share it with */
		if(!mtx_booted || mtx_ring_next(MTX_ROOT_DEPTH) == MTX_ROOT_DEPTH)
			return;
		is_v = (mtx_hs.transport == MTX_ROOT_DEPTH);
	}
	if(!mtx_vt_on)
	{
		mtx_vt_now = real;
		mtx_vt_real = real;
		mtx_vt_bios0 = bios;
		mtx_vt_on = 1;
		return;
	}
	if(is_v)
	{
		/* wall time in tics: 35 / 18.2065 = 1969 / 1024 */
		uint32_t t = ((bios - mtx_vt_bios0) * 1969u) >> 10;

		if(!mtx_vt_was_v)
			mtx_vt_off = t - mtx_vt_now;	/* just became the viewed one: no burst */
		d = (t - mtx_vt_off) - mtx_vt_now;
		/* AHEAD of wall time (a frame that is quick to draw - a wall filling the
		   view rendered at 99 frames/s, measured): no new tic, so the game waits in
		   TryRunTics like stock Doom, and the spin rule above lets time flow. A
		   minimum of one tic here would run the viewed world faster than real time. */
		if((int32_t)d < 0)
			d = 0;
		if(d > 4u)
		{
			d = 4u;
			mtx_vt_off = t - (mtx_vt_now + d);	/* drop what cannot be caught up */
		}
	}
	mtx_vt_was_v = is_v;
	mtx_vt_now += d;
	mtx_vt_real = real;
	mtx_vt_calls = 0;
}

/*
 * ============================================================================
 * FAULT CONTAINMENT: one Doom crashing must not take the others with it.
 * ============================================================================
 *
 * Every depth is a whole copy of the engine, and every copy has the engine's own
 * way of dying: a fatal error (Doom's I_Error, or ACE's engine_error on top of it)
 * ends in bluescreen(), which exits to DOS - and DOS has one process, so the exit
 * takes every depth with it. A CPU exception is the same story through the DPMI
 * host's default handler. The host now owns both exits for a NESTED depth:
 *
 *   - the error screen: bluescreen() in every copy asks mtx_engine_fault_soft()
 *     first. In a nested depth that calls the host's service through the
 *     parameter block, and does not come back.
 *   - CPU exceptions (#DE, #UD, #GP, #PF): DPMI exception handlers in the root's
 *     image (asm.S, mtx_exc_*). When a nested depth was running, the handler
 *     rewrites the exception frame so the "return" lands in mtx_exc_landing on a
 *     clean stack of that depth; the root's own faults go to the handler that was
 *     there before, unchanged.
 *
 * Either way the host then takes the depth OUT OF THE RING (mtx_fault_away: it is
 * marked finished, so nothing schedules it, transports into it or counts it live),
 * paints a blue screen into its framebuffer - which is exactly the picture the
 * previous level's screen-walls show, and the whole screen if the viewer was in
 * it - and hands the machine to the next depth. A few seconds later, from the
 * root, the depth is booted again from nothing: a fresh stack, a forgotten
 * snapshot (it seeds from the root again, as at its first entry), an empty raw
 * pool, a fresh copy of the engine image. A depth that keeps crashing before it
 * has run for a while waits twice as long each time, and is left down after
 * MTX_FAULT_MAX_STREAK crashes in a row.
 *
 * What it does NOT contain: the root. The root is the host - it owns the
 * hardware, the arena and the scheduler - so its faults end the program as they
 * always did. And a fault in host code while a depth is loaded (the switch
 * itself) is reported as that depth's: the stack the host was running on is the
 * depth's, and so is the state it would leave behind.
 */
#define MTX_FAULT_ERROR       1u	/* fatal error: I_Error / engine_error */
#define MTX_FAULT_EXC         2u	/* CPU exception */
#define MTX_CRASH_KEY         'k'	/* crashes the Doom the viewer is in */
#define MTX_FAULT_RESPAWN     55u	/* BIOS ticks before a reboot: ~3 s */
#define MTX_FAULT_STABLE      140u	/* frames a depth must run to reset its streak */
#define MTX_FAULT_MAX_STREAK  4u

/* The one pointer the exception stubs reach the host's scratch through. .data on
   purpose: written once at boot, before any depth exists, so every depth's copy
   of the root's .data carries the same value. */
__attribute__((section(".data"))) uint32_t mtx_exc_ptr;

/* asm.S addresses mtx_hs.exc by fixed offsets: keep them true. */
#define MTX_EXC_OFF(f) (__builtin_offsetof(mtx_host_state_t, exc.f) - \
                        __builtin_offsetof(mtx_host_state_t, exc))
_Static_assert(MTX_EXC_OFF(armed) == 0 && MTX_EXC_OFF(cur_addr) == 4 &&
               MTX_EXC_OFF(idx) == 8 && MTX_EXC_OFF(eip) == 12 &&
               MTX_EXC_OFF(err) == 16 && MTX_EXC_OFF(esp) == 20 &&
               MTX_EXC_OFF(landing) == 24 && MTX_EXC_OFF(land_esp) == 28 &&
               MTX_EXC_OFF(old_off) == 76 && MTX_EXC_OFF(old_sel) == 92 &&
               MTX_EXC_OFF(hits) == 108 && MTX_MAX_DEPTH == 12,
               "mtx_hs.exc layout no longer matches asm.S");
_Static_assert(sizeof(mtx_hs.cur) == 1, "asm.S reads mtx_hs.cur as a byte");

extern void mtx_exc_h0(void), mtx_exc_h6(void), mtx_exc_hd(void), mtx_exc_he(void);
extern void mtx_exc_landing(void);

static const uint8_t mtx_exc_vec[4] = {0x00, 0x06, 0x0D, 0x0E};
static const char *const mtx_exc_name[4] =
{
	"DIVIDE ERROR (#DE)", "INVALID OPCODE (#UD)",
	"GENERAL PROTECTION FAULT (#GP)", "PAGE FAULT (#PF)",
};

/* DPMI 0.9, function 0202h/0203h: get/set a processor exception handler. */
static int mtx_dpmi_exc(uint32_t fn, uint8_t vec, uint32_t *sel, uint32_t *off)
{
	uint32_t a = fn, c = *sel, d = *off, flags;

	__asm__ __volatile__("int $0x31\n\tpushf\n\tpop %3"
	                     : "+a"(a), "+c"(c), "+d"(d), "=r"(flags)
	                     : "b"((uint32_t)vec)
	                     : "cc", "memory");
	*sel = c & 0xFFFFu;
	*off = d;
	return (flags & 1u) ? -1 : 0;
}

static void mtx_fault_install(void)
{
	void (*const h[4])(void) = {mtx_exc_h0, mtx_exc_h6, mtx_exc_hd, mtx_exc_he};
	uint8_t buf[176];
	uint32_t cs, i, d;

	__asm__ __volatile__("mov %%cs, %0" : "=r"(cs));
	cs &= 0xFFFFu;

	mtx_hs.exc.cur_addr = (uint32_t)(uintptr_t)&mtx_hs.cur;
	mtx_hs.exc.landing  = (uint32_t)(uintptr_t)mtx_exc_landing;
	for(d = 1; d < MTX_MAX_DEPTH; d++)
		if(mtx_hs.stack_pool && d < mtx_hs.max)
			/* the top of the depth's own stack slot, less a margin: the depth is
			   abandoned anyway, and the fault may have been its stack running out */
			mtx_hs.exc.land_esp[d] = ((uint32_t)(uintptr_t)
				(mtx_hs.stack_pool + (d + 1u) * mtx_hs.slot_words) - 256u) & ~15u;
	mtx_exc_ptr = (uint32_t)(uintptr_t)&mtx_hs.exc;

	for(i = 0; i < 4u; i++)
	{
		uint32_t osel = 0, ooff = 0, nsel = cs, noff = (uint32_t)(uintptr_t)h[i];
		int r = mtx_dpmi_exc(0x0202u, mtx_exc_vec[i], &osel, &ooff);

		if(r == 0)
		{
			mtx_hs.exc.old_sel[i] = osel;
			mtx_hs.exc.old_off[i] = ooff;
			r = mtx_dpmi_exc(0x0203u, mtx_exc_vec[i], &nsel, &noff);
		}
		doom_sprintf(buf, (const uint8_t *)
		             "[MTX] fault: exception %02Xh handler %s (was %04X:%08X)\n",
		             (uint32_t)mtx_exc_vec[i], r == 0 ? "installed" : "REFUSED by DPMI",
		             osel, ooff);
		mtx_log((const char *)buf);
	}
	mtx_hs.exc.armed = 1;
}

/* The crash screen, painted into the dead depth's own framebuffer - which is what
   the screen-walls that showed it keep showing, so the crash is visible inside
   the levels that survived it. Repainted every host frame for the countdown. */
static void mtx_fault_screen(uint8_t d)
{
	uint8_t *fb = (uint8_t *)mtx_hs.screens[d];
	char line[64];
	const uint8_t *t = mtx_hs.fault_text[d];
	uint32_t y, n, left;

	if(!fb)
		return;

	mtx_rect(fb, 0, 0, SCREENWIDTH, SCREENHEIGHT, MTX_COL_BLUE);

	doom_sprintf((uint8_t *)line, (const uint8_t *)" DEPTH %u ", (uint32_t)d);
	n = (uint32_t)strlen(line);
	mtx_rect(fb, 160u - n * 6u - 2u, 14u, n * 12u + 2u, 18u, MTX_COL_WHITE);
	mtx_text(fb, 160u - n * 6u, 16u, line, 2u, MTX_COL_BLUE);

	mtx_text(fb, 16u, 44u, "THIS DOOM HAS CRASHED.", 1u, MTX_COL_WHITE);
	mtx_text(fb, 16u, 54u, "THE OTHERS IN THE RING ARE STILL RUNNING.", 1u, MTX_COL_WHITE);

	if(mtx_hs.fault_kind[d] == MTX_FAULT_EXC)
		doom_sprintf((uint8_t *)line, (const uint8_t *)"CPU EXCEPTION");
	else
		doom_sprintf((uint8_t *)line, (const uint8_t *)"FATAL ERROR IN %s",
		             mtx_hs.fault_module[d][0] ? mtx_hs.fault_module[d]
		                                       : (const uint8_t *)"IDTECH1");
	mtx_text(fb, 16u, 76u, line, 1u, MTX_COL_WHITE);

	/* the message itself, wrapped at 48 columns, three lines at most */
	for(y = 90u; *t && y < 90u + 3u * 11u; y += 11u)
	{
		for(n = 0; n < 48u && t[n] && t[n] != '\n'; n++)
			line[n] = (char)t[n];
		line[n] = 0;
		mtx_text(fb, 16u, y, line, 1u, MTX_COL_WHITE);
		t += n;
		if(*t == '\n')
			t++;
	}

	if(mtx_hs.gave_up[d])
		doom_sprintf((uint8_t *)line, (const uint8_t *)"%u CRASHES IN A ROW: LEFT DOWN",
		             (uint32_t)mtx_hs.streak[d]);
	else
	{
		left = mtx_hs.respawn_at[d] - *(volatile uint32_t *)(uintptr_t)0x46cu;
		if((int32_t)left < 0)
			left = 0;
		left = (left * 10u + 181u) / 182u;		/* BIOS ticks -> seconds, rounded up */
		if(left)
			doom_sprintf((uint8_t *)line, (const uint8_t *)"REBOOTING IN %u", left);
		else
			doom_sprintf((uint8_t *)line, (const uint8_t *)"REBOOTING...");
	}
	mtx_text(fb, 16u, 150u, line, 2u, MTX_COL_WHITE);

	doom_sprintf((uint8_t *)line, (const uint8_t *)"CRASH %u OF THIS DEPTH, %u IN THE RING",
	             mtx_hs.fault_count[d], mtx_hs.fault_total);
	mtx_text(fb, 16u, 182u, line, 1u, MTX_COL_WHITE);
}

static void mtx_fault_copy(uint8_t *dst, const uint8_t *src, uint32_t cap)
{
	uint32_t i = 0;

	if(src)
		for(; i + 1u < cap && src[i]; i++)
			dst[i] = src[i];
	dst[i] = 0;
}

/*
 * THE HOST'S FAULT SERVICE. Runs on the crashed depth's stack, with the crashed
 * depth's state loaded - like the frame service, it is host code reached through
 * the parameter block - and never returns.
 */
static void mtx_depth_fault(uint32_t kind, const uint8_t *module, const uint8_t *text)
{
	uint8_t buf[224];
	uint8_t d = mtx_depth();
	uint8_t next;
	uint32_t frames, delay;

	if(d == MTX_ROOT_DEPTH || d >= MTX_MAX_DEPTH)
		return;			/* the root dies the old way: its caller carries on */

	frames = mtx_hs.params[d].frames;
	mtx_hs.fault_kind[d]   = kind;
	mtx_hs.fault_frames[d] = frames;
	mtx_hs.fault_bios[d]   = *(volatile uint32_t *)(uintptr_t)0x46cu;
	mtx_hs.fault_count[d]++;
	mtx_hs.fault_total++;
	mtx_fault_copy(mtx_hs.fault_module[d], module, sizeof(mtx_hs.fault_module[d]));
	mtx_fault_copy(mtx_hs.fault_text[d], text, sizeof(mtx_hs.fault_text[d]));

	/* A depth that dies before it has run for a while is likely to die again the
	   same way: wait twice as long each time, and stop after a few. */
	if(frames < MTX_FAULT_STABLE)
		mtx_hs.streak[d]++;
	else
		mtx_hs.streak[d] = 1;
	delay = MTX_FAULT_RESPAWN << (mtx_hs.streak[d] - 1u);
	mtx_hs.respawn_at[d] = mtx_hs.fault_bios[d] + delay;
	mtx_hs.gave_up[d] = mtx_hs.streak[d] > MTX_FAULT_MAX_STREAK;
	mtx_hs.down[d] = 1;

	doom_sprintf(buf, (const uint8_t *)
	             "[MTX] FAULT depth %u at its frame %u (host frame %u): %s [%s] %s - "
	             "%s\n",
	             (uint32_t)d, frames, mtx_frame_no,
	             kind == MTX_FAULT_EXC ? "cpu exception" : "fatal error",
	             mtx_hs.fault_module[d], mtx_hs.fault_text[d],
	             mtx_hs.gave_up[d] ? "too many in a row, left down"
	                               : "out of the ring, reboot scheduled");
	mtx_log((const char *)buf);

	mtx_fault_screen(d);

	/* Who gets the machine: the scheduler's own answer, which already skips a
	   depth the viewer is in when that depth is the one asking. */
	next = mtx_sched_next(d);
	if(next == d || !mtx_alive(next))
		next = MTX_ROOT_DEPTH;
	mtx_fault_away(next);		/* never returns */
}

/* Reached from mtx_exc_landing (asm.S), on the dead depth's landing stack. */
void mtx_exc_landed(void)
{
	uint8_t msg[72];
	uint32_t i = mtx_hs.exc.idx & 3u;

	doom_sprintf(msg, (const uint8_t *)"%s\nAT EIP %08X, ERROR CODE %X\nESP WAS %08X",
	             mtx_exc_name[i], mtx_hs.exc.eip, mtx_hs.exc.err, mtx_hs.exc.esp);
	mtx_depth_fault(MTX_FAULT_EXC, (const uint8_t *)"CPU", msg);
	for(;;) { }
}

/* Called first thing by bluescreen() in EVERY copy of the engine. Returns only in
   the root (or before the host exists), where the error screen goes on as it
   always did. */
void mtx_engine_fault_soft(const uint8_t *module, const uint8_t *text)
{
	mtx_depth_params_t *me = mtx_self();

	if(me && me->depth != MTX_ROOT_DEPTH && me->host_fault)
		me->host_fault(MTX_FAULT_ERROR, module, text);
}

/* Which level a depth's screen-walls show: the next one round the ring that is
   alive OR down. A crashed level stays in the ring's picture - as its blue
   screen - while it is out of the ring's schedule. */
static uint8_t mtx_ring_show(uint8_t d)
{
	uint8_t k;

	for(k = 1; k < MTX_MAX_DEPTH; k++)
	{
		uint8_t c = (uint8_t)((d + k) % MTX_MAX_DEPTH);

		if(mtx_alive(c) || mtx_hs.down[c])
			return c;
	}
	return d;
}

static uint32_t mtx_down_mask(void)
{
	uint32_t m = 0, d;

	for(d = 1; d < MTX_MAX_DEPTH; d++)
		if(mtx_hs.down[d])
			m |= 1u << d;
	return m;
}

/*
 * The host's side, once per root frame: keep the crash screens' countdown
 * current, and boot a crashed depth again when its time has come. Returns 1 when
 * it has asked for a switch into a reborn depth - the root's frame boundary then
 * enters it, from the root's context, exactly the way the ring's boot did.
 */
static uint32_t mtx_fault_policy(void)
{
	uint32_t bios = *(volatile uint32_t *)(uintptr_t)0x46cu;
	uint8_t d;

	if(mtx_depth() != MTX_ROOT_DEPTH)
		return 0;

	for(d = 1; d < MTX_MAX_DEPTH; d++)
	{
		if(!mtx_hs.down[d])
			continue;

		mtx_fault_screen(d);

		if(mtx_hs.gave_up[d] || (int32_t)(bios - mtx_hs.respawn_at[d]) < 0)
			continue;
		/* Boot where the ring first booted: a level on screen, no menu. The new
		   instance starts as a copy of the root's state and re-runs Doom's startup
		   over it, which is what it did the first time too. */
		if(gamestate != GS_LEVEL || menuactive)
			continue;

		mtx_raw_reset(&mtx_hs.raw[d]);
		mtx_dos_forget(d);
		memset(&mtx_hs.params[d], 0, sizeof(mtx_hs.params[d]));
		mtx_hs.slice_seen[d] = 0;

		if(mtx_respawn(d, mtx_demo_child, (void *)(uintptr_t)d) != MTX_OK)
		{
			mtx_log("[MTX] fault: respawn refused by the scheduler; left down\n");
			mtx_hs.gave_up[d] = 1;
			continue;
		}
		mtx_hs.down[d] = 0;
		mtx_hs.reboots++;

		{
			uint8_t buf[144];

			doom_sprintf(buf, (const uint8_t *)
			             "[MTX] REBOOT depth %u at host frame %u, %u ticks after its "
			             "crash (reboot %u)\n",
			             (uint32_t)d, mtx_frame_no, bios - mtx_hs.fault_bios[d],
			             mtx_hs.reboots);
			mtx_log((const char *)buf);
		}

		mtx_request_switch(d);
		return 1;
	}
	return 0;
}

/*
 * Making a depth crash on purpose, so the containment can be seen and tested.
 *
 * The crash key ('K') crashes the depth the viewer is in, if it is a nested one,
 * cycling through the kinds below with each crash the ring has had. On the command
 * line, `-mtxfault <depth> <frame> <kind>` crashes that depth at that frame of its
 * own, once per boot - kind is e (fatal error), u (invalid opcode), z (divide by
 * zero) or g (general protection fault) - which is what the verify/ harness uses.
 */
static uint32_t mtx_parse_u(const uint8_t *s)
{
	uint32_t v = 0;

	while(s && *s >= '0' && *s <= '9')
		v = v * 10u + (uint32_t)(*s++ - '0');
	return v;
}

static void __attribute__((noinline)) mtx_crash_now(uint32_t kind, uint32_t d)
{
	uint8_t buf[96];

	doom_sprintf(buf, (const uint8_t *)"[MTX] depth %u: crashing on purpose (kind %c)\n",
	             d, (uint32_t)kind);
	mtx_log((const char *)buf);

	switch(kind)
	{
		case 'u':
			__asm__ __volatile__("ud2");
			break;
		case 'z':
			__asm__ __volatile__("xor %%ecx, %%ecx\n\tmov $1, %%eax\n\txor %%edx, %%edx\n\t"
			                     "div %%ecx" ::: "eax", "ecx", "edx", "cc");
			break;
		case 'g':
			/* a selector past the end of every descriptor table */
			__asm__ __volatile__("mov $0xFFF8, %%eax\n\tmov %%ax, %%fs" ::: "eax");
			break;
		default:
			engine_error("MTX", "Crash requested in depth %u. Nothing is wrong with it.", d);
	}
	engine_error("MTX", "The CPU did not fault (kind %c) in depth %u.", kind, d);
}

static void mtx_crash_inject(mtx_depth_params_t *me)
{
	static const uint8_t kinds[4] = {'e', 'u', 'z', 'g'};
	uint32_t arg;

	/* the command line: once, at a frame of this depth's own */
	arg = M_CheckParm((uint8_t *)"-mtxfault");
	if(arg && arg + 3u < (uint32_t)myargc
	   && mtx_parse_u(myargv[arg + 1u]) == me->depth
	   && mtx_parse_u(myargv[arg + 2u]) == me->frames)
		mtx_crash_now(myargv[arg + 3u][0], me->depth);

	/* the key, from one authority word in host memory: a held key is one crash,
	   also across the reboot (the new instance starts with its own key copies) */
	if(me->crash_auth)
	{
		uint32_t *auth = (uint32_t *)(uintptr_t)me->crash_auth;
		uint32_t down = gamekeydown[MTX_CRASH_KEY] ? 1u : 0u;

		if(down != *auth)
		{
			*auth = down;
			if(down && me->transport == me->depth)
				mtx_crash_now(kinds[me->fault_seq & 3u], me->depth);
		}
	}
}

/* Single entry point for the frame path (engine/vesa.c). Same call convention as
   the function that calls it, so it is safe inside swap_buffers(). */
void MTX_FRAME_TICK_ABI mtx_engine_frame(void)
{
	/* An INSTANCE is not a host, and it reaches this same line every frame: a
	   depth installs the same Doom patches, so Doom's frame boundary calls the
	   depth's own copy of this function. Booting a host from in there is
	   nonsense - it has no arena and must never claim one (its own boot said so:
	   "no reserved arena; host disabled").
	   What it can do instead is count its frames where the host can see them.
	   The parameter block it was entered with lives in the HOST's memory, so one
	   increment here is the host's evidence that this depth is not merely
	   booted: it is drawing. */
	mtx_depth_params_t *me = mtx_self();

	mtx_vtime(me);
	mtx_keys_route(me);

	if(me)
	{
		me->frames++;

		/* TEMPORARY: the first frame this depth draws, said out loud. Everything
		   else about a stuck depth is guesswork - the screen looks the same
		   whether it never reached its frame path or reached it and did nothing -
		   so this is the line that separates the two. */
		if(me->frames == 1u)
		{
			uint8_t msg[160];
			doom_sprintf(msg, (const uint8_t *)
			             "[MTX] depth %u drew its first frame: screen %u, present_src "
			             "%u, host_yield %u\n",
			             (uint32_t)me->depth, (uint32_t)(uintptr_t)me->screen,
			             me->present_src, (uint32_t)(uintptr_t)me->host_yield);
			mtx_log((const char *)msg);
		}

		/* TEMPORARY: ESP at the frame boundary, and where the depth's own stack
		   slot is. The boot trace shows ESP staying in the arena from the entry
		   through init_map, so whatever moves it does so between the engine's
		   entry and this line - and this line says which side of that it is. */
		if(me->frames <= 2u)
			mtx_esp_probe((const uint8_t *)"frame_hook");

		mtx_engine_self_check(me);
		mtx_crash_inject(me);

		/* The HOST owns the presentation. This depth blits from whatever buffer the
		   host named - its own copy of the code, so it can do it itself, and no
		   address arithmetic is needed to find it. Both depths naming the root's
		   frame is what keeps the screen from flickering between two views while
		   they take turns: the running depth renders into its own buffer and
		   presents the root's, and the nested picture reaches the screen where the
		   host puts it - in the inset. */
		/* This depth's own screen is a world too: its screen-textured walls show
		   its parent's frame, so the nesting is visible inside the nested view as
		   well as around it. They are painted by the renderer (render_player_view,
		   before the sprites), so by this point they are already in the frame. */
		mtx_badge(me);

		if(me->present_src)
			*((uint32_t *)((uint8_t *)(void *)I_FinishUpdate + 4)) = me->present_src;

		/* The switch key: Doom's key state is per-depth, so a press that lands
		   during THIS depth's slice is invisible to the host. Record it here, in
		   host memory, for the host to apply - and track this depth's own previous
		   state so one press is one switch, not one per frame it is held.

		   The guard is not decoration. Doom's key array is Doom's DATA, so it is
		   part of every depth's snapshot and the switch restores it: the first
		   frames of each slice therefore show whatever this depth last saw, which
		   reads as a fresh press - measured, one held key toggling the inset once
		   per slice (ON 372, OFF 391, ON 421, OFF 451...), i.e. a flicker instead
		   of a switch. A real press lasts far longer than the guard window. */
		/* What was just restored is what THIS depth last saw, and the events since
		   may have gone to another depth's copy - mtx_key_observe tells a stale
		   value from an event that landed here, and leaves the copy true. It runs
		   BEFORE the sighting below, so a stale copy is not reported as a press.
		   (This used to force the authority at the first frame of a slice, which
		   also overwrote a release received on that frame: the stuck key.)

		   One authority, one edge. A press this depth is the first to see becomes a
		   REQUEST in host memory for the host to apply - the depth cannot toggle the
		   inset itself, the inset belongs to the host's composite. The authority is
		   what stops the other side from reporting the same press again. */
		if(mtx_key_observe())
			me->switch_req = 1u;
		me->key_down = *mtx_key_auth() ? 1u : 0u;	/* mirror, for the log */

		if(gamekeydown[MTX_SWITCH_KEY])
		{
			/* TEMPORARY (diagnosis): does the press reach an INSTANCE at all? The
			   host reads its own copy of Doom's key array and the array is per
			   depth, so "the key switched nothing" has two very different causes -
			   nobody saw it, or somebody saw it and the result was dropped.
			   Counted in this depth's own block, sampled. */
			me->key_seen++;
			if((me->key_seen % 4u) == 1u)
			{
				uint8_t msg[128];

				doom_sprintf(msg, (const uint8_t *)
				             "[MTX] key: depth %u SEES the key down (seen %u) at frame %u\n",
				             (uint32_t)me->depth, me->key_seen, me->frames);
				mtx_log((const char *)msg);
			}
		}

		/* Hand the frame back, every MTX_DEMO_INTERVAL frames, through the HOST's
		   own service (see the parameter block). This is what makes the two
		   instances take turns instead of one of them winning forever - and taking
		   turns is what keeps the outer instance's view animating while the inset
		   shows the inner one. A depth cannot switch with its own copy of the
		   scheduler: the contexts are in the host's state object. */
		if(me->host_yield && (me->frames % MTX_DEMO_INTERVAL) == 0u)
		{
			/* TEMPORARY: what a hand-back looks like from inside the depth. The
			   instance's own frame counter is invisible to a host that is not
			   running, so without this there is no way to tell "the depth never
			   reached its frame path" from "the depth reached it and the hand-back
			   did nothing" - and the screen looks the same either way. */
			uint8_t msg[96];
			uint32_t sp;

			doom_sprintf(msg, (const uint8_t *)
			             "[MTX] instance hand-back at frame %u\n", me->frames);
			mtx_log((const char *)msg);

			/* TEMPORARY: the LIVE stack of the depth, taken here so it can be
			   compared with ctx[1].esp as the root sees it a moment later. If the
			   saved frame is intact, these agree; the root's own frames grow down
			   from a nearby address, so this is the check that says whether the two
			   depths are sharing stack memory. */
			__asm__ __volatile__("mov %%esp, %0" : "=r"(sp));
			mtx_dump_words("instance live esp", sp);

			me->host_yield();

			doom_sprintf(msg, (const uint8_t *)
			             "[MTX] instance resumed, frame %u\n", me->frames);
			mtx_log((const char *)msg);
		}

		return;
	}

	if(!mtx_booted)
	{
		/* Boot where the host has always booted: the first frame of a LEVEL. This
		   hook now fires in every gamestate (see draw_c.c), and booting from a title
		   screen was measured to leave a nested instance's own boot stuck - it
		   reached count_textures() and never reached tex_init_data(), with no error
		   anywhere. The frame PATH must not depend on the gamestate, which is the
		   whole reason for hooking here; only the boot waits for the state the rest
		   of this file was measured in. */
		if(gamestate != GS_LEVEL)
			return;

		mtx_engine_boot();
	}

	if(!mtx_boot_failed)
	{
		mtx_engine_policy();
		mtx_badge(0);
	}

	mtx_frame_tick();
}
