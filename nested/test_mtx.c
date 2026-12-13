/*
 * matryoshka/test_mtx.c
 *
 * Host-side proof that the context switch and scheduler actually run: a
 * 32-bit freestanding binary (no libc, raw int 0x80 syscalls) that exercises
 * nesting, yield/go-back, per-depth state isolation, the depth ceiling and the
 * save/load ordering - then reports PASS/FAIL on stdout.
 *
 * This is the same mtx_core.c + mtx_switch.S that will be linked into ACE; only
 * the runtime shim at the top is host-specific.
 */
#include "context.h"
#include "dos_state.h"
#include "dos_alloc.h"
#include "ldr0n.h"
#include "ldr1n.h"
#include "mtx_sched.h"
#include "mtx_zone.h"
#include "mtx_hooks.h"

/* ---------------------------------------------------------------- runtime */
/* int 0x80 clobbers ecx and edx (Linux i386 ABI), so declare them modified or
   gcc will keep live values in them across the syscall. ebx/esi/edi/ebp are
   preserved by the kernel and need no clobber. */
static int sys_write(int fd, const char *b, unsigned n)
{
	int r;
	__asm__ volatile ("int $0x80"
	                  : "=a"(r), "+c"(b), "+d"(n)
	                  : "a"(4), "b"(fd)
	                  : "memory", "cc");
	return r;
}
static void sys_exit(int c)
{
	__asm__ volatile ("int $0x80" :: "a"(1), "b"(c) : "memory", "cc");
}
static void putc_(char c)       { sys_write(1, &c, 1); }
static void puts_(const char *s){ unsigned n = 0; while(s[n]) n++; sys_write(1, s, n); }
static void putu(unsigned v)
{
	char b[12]; int i = 0;
	if(!v){ putc_('0'); return; }
	while(v){ b[i++] = (char)('0' + (v % 10)); v /= 10; }
	while(i) putc_(b[--i]);
}

/* ------------------------------------------------------------------ trace */
#define MAXT 512
static char TR[MAXT];
static int  TN;
static void tr_reset(void)          { TN = 0; }
static void t(char c)               { if(TN < MAXT) TR[TN++] = c; }
static int  tr_eq(const char *exp)
{
	int i = 0;
	while(exp[i]) { if(i >= TN || TR[i] != exp[i]) return 0; i++; }
	return i == TN;
}

/* ------------------------------------------------ test 1: plain nesting ---- */
static void t1_grand(void *a) { (void)a; t('E'); mtx_finish(); }
static void t1_child(void *a) { (void)a; t('C'); mtx_push(t1_grand, 0); t('D'); mtx_finish(); }
static int  test1(void)
{
	tr_reset();
	t('A');
	mtx_push(t1_child, 0);      /* child runs E, D, then returns here */
	t('B');
	return tr_eq("ACEDB");
}

/* ---------------------------- test 2: switch_to both ways + state kept ---- */
static void t2_b(void *a)
{
	int n = 0, i;
	(void)a;
	for(i = 0; i < 3; i++) { n++; t('b'); t((char)('0' + n)); mtx_switch_to(1); }
	mtx_finish();
}
static void t2_a(void *a)
{
	int n = 0, i;
	(void)a;
	mtx_push(t2_b, 0);          /* b starts, then immediately switches back */
	for(i = 0; i < 3; i++) { n++; t('a'); t((char)('0' + n)); mtx_switch_to(2); }
	mtx_finish();
}
static int test2(void)
{
	char sa[8], sb[8];
	int ia = 0, ib = 0, i, ok;
	tr_reset();
	mtx_push(t2_a, 0);
	for(i = 0; i < TN; i++)
	{
		if(TR[i] == 'a' && i + 1 < TN) sa[ia++] = TR[i + 1];
		if(TR[i] == 'b' && i + 1 < TN) sb[ib++] = TR[i + 1];
	}
	sa[ia] = 0; sb[ib] = 0;
	ok = ia == 3 && ib == 3
	  && sa[0] == '1' && sa[1] == '2' && sa[2] == '3'
	  && sb[0] == '1' && sb[1] == '2' && sb[2] == '3';
	return ok;
}

/* ------------------------------------------------- test 3: depth ceiling -- */
static int maxd_seen;
static void t3_deep(void *a)
{
	(void)a;
	if(mtx_depth() > maxd_seen) maxd_seen = mtx_depth();
	if(mtx_push(t3_deep, 0) != MTX_OK)
		t('L');                 /* refused at the ceiling */
	mtx_finish();
}
static int test3(void)
{
	int i, lc = 0;
	maxd_seen = 0;
	tr_reset();
	mtx_push(t3_deep, 0);
	for(i = 0; i < TN; i++)
		if(TR[i] == 'L') lc++;
	return maxd_seen == (int)mtx_max_depth() - 1 && lc == 1;
}

/* ------------------------------------------- test 4: save/load ordering --- */
static char OT[64];
static int  ON;
static void ops_save(mtx_context_t *o) { if(ON < 62) { OT[ON++] = 'S'; OT[ON++] = (char)('0' + o->depth); } }
static void ops_load(mtx_context_t *i) { if(ON < 62) { OT[ON++] = 'L'; OT[ON++] = (char)('0' + i->depth); } }
static const mtx_host_ops_t OPS = { ops_save, ops_load };

static void t4_child(void *a) { (void)a; mtx_finish(); }
static int test4(void)
{
	ON = 0;
	mtx_init(MTX_MAX_DEPTH, &OPS, 0, 0);
	mtx_push(t4_child, 0);
	/* down: save(0) load(1); on the child's return: save(1) load(0) */
	return ON == 8
	    && OT[0] == 'S' && OT[1] == '0' && OT[2] == 'L' && OT[3] == '1'
	    && OT[4] == 'S' && OT[5] == '1' && OT[6] == 'L' && OT[7] == '0';
}

/* --------------------------------------- test 5: genuinely separate stacks */
static unsigned esp_of(void)
{
	unsigned e;
	__asm__ volatile ("mov %%esp, %0" : "=r"(e));
	return e;
}
static unsigned e_child, e_grand;
static void t5_grand(void *a) { (void)a; e_grand = esp_of(); mtx_finish(); }
static void t5_child(void *a) { (void)a; e_child = esp_of(); mtx_push(t5_grand, 0); t('K'); mtx_finish(); }
static int test5(void)
{
	unsigned e_root;
	tr_reset();
	e_root = esp_of();
	mtx_push(t5_child, 0);
	return e_root != e_child && e_child != e_grand && e_root != e_grand && tr_eq("K");
}

/* --------------------------- test 6: DOS state snapshot + real isolation -- */
static uint8_t  fake_doomdata[64];
static void    *fake_mainzone;
static void    *fake_screen;
static void    *fake_doomscreen;	/* Doom's own screens[0]: a THIRD pin */
static uint32_t fake_hookA, fake_hookB;

static uint8_t heap_root[16], heap_1[16], heap_2[16];
static uint8_t fb_root[16],   fb_1[16],   fb_2[16];
static uint8_t ds_root[16],   ds_1[16],   ds_2[16];

static int s6_fail;
static void chk(int cond, char tag)
{
	if(!cond) { s6_fail++; t('!'); t(tag); }
}

static void t6_child2(void *a)
{
	(void)a;
	chk(fake_doomdata[0] == 0xB1, 'a');	/* clone of parent (child1) */
	chk(fake_mainzone   == heap_2, 'b');	/* but its OWN heap ... */
	chk(fake_screen     == fb_2,   'c');	/* ... and its OWN framebuffer */
	chk(fake_doomscreen == ds_2,   'q');	/* ... and its own Doom screen */
	chk(fake_hookA      == 0xBBBB, 'd');	/* cloned patch bytes */
	fake_doomdata[0] = 0xC2;
	fake_hookA = 0xCCCC;
	mtx_finish();
}

static void t6_child1(void *a)
{
	(void)a;
	chk(fake_doomdata[0] == 0xA0, 'e');
	chk(fake_mainzone   == heap_1, 'f');
	chk(fake_screen     == fb_1,   'g');
	chk(fake_doomscreen == ds_1,   'r');
	chk(fake_hookA      == 0xAAAA, 'h');
	fake_doomdata[0] = 0xB1;
	fake_hookA = 0xBBBB;

	mtx_push(t6_child2, 0);

	/* child2 must not have leaked into us */
	chk(fake_doomdata[0] == 0xB1, 'i');
	chk(fake_mainzone   == heap_1, 'j');
	chk(fake_screen     == fb_1,   'k');
	chk(fake_doomscreen == ds_1,   's');
	chk(fake_hookA      == 0xBBBB, 'l');
	mtx_finish();
}

static int test6(void)
{
	mtx_host_ops_t ops;

	s6_fail = 0;
	tr_reset();

	mtx_dos_init(MTX_MAX_DEPTH, 0, 0);
	mtx_dos_add_region(fake_doomdata, sizeof(fake_doomdata));
	mtx_dos_add_hook(&fake_hookA, 4);
	mtx_dos_add_hook(&fake_hookB, 4);
	mtx_dos_set_pin(&fake_mainzone, MTX_PIN_MAINZONE);
	mtx_dos_set_pin(&fake_screen,   MTX_PIN_SCREEN);
	mtx_dos_set_pin(&fake_doomscreen, MTX_PIN_DOOMSCREEN);
	mtx_dos_set_value(0, MTX_PIN_MAINZONE, heap_root);
	mtx_dos_set_value(1, MTX_PIN_MAINZONE, heap_1);
	mtx_dos_set_value(2, MTX_PIN_MAINZONE, heap_2);
	mtx_dos_set_value(0, MTX_PIN_SCREEN, fb_root);
	mtx_dos_set_value(1, MTX_PIN_SCREEN, fb_1);
	mtx_dos_set_value(2, MTX_PIN_SCREEN, fb_2);
	mtx_dos_set_value(0, MTX_PIN_DOOMSCREEN, ds_root);
	mtx_dos_set_value(1, MTX_PIN_DOOMSCREEN, ds_1);
	mtx_dos_set_value(2, MTX_PIN_DOOMSCREEN, ds_2);

	/* root establishes the state the children will inherit */
	fake_doomdata[0] = 0xA0;
	fake_hookA   = 0xAAAA;
	fake_mainzone = heap_root;
	fake_screen   = fb_root;
	fake_doomscreen = ds_root;

	ops.save_state = mtx_dos_save_state;
	ops.load_state = mtx_dos_load_state;
	mtx_init(MTX_MAX_DEPTH, &ops, 0, 0);

	mtx_push(t6_child1, 0);

	/* back at the root: nothing the children did may survive */
	chk(fake_doomdata[0] == 0xA0, 'm');
	chk(fake_mainzone   == heap_root, 'n');
	chk(fake_screen     == fb_root,   'o');
	chk(fake_doomscreen == ds_root,   't');
	chk(fake_hookA      == 0xAAAA, 'p');

	return s6_fail == 0;
}

/* --------------------- test 7: arena + budget plan + one-call boot -------- */
#define T7_ARENA (8u * 1024u * 1024u)
#define T7_IMAGE (4u * 1024u)
static uint8_t arena7[T7_ARENA];
static uint8_t region7[2048];
static void   *heaps7[MTX_MAX_DEPTH], *screens7[MTX_MAX_DEPTH], *images7[MTX_MAX_DEPTH];
static mtx_raw_t raws7[MTX_MAX_DEPTH];

static uint32_t wire7(void)
{
	mtx_dos_add_region(region7, sizeof(region7));
	mtx_dos_add_hook(&fake_hookA, 4);
	mtx_dos_set_pin(&fake_mainzone, MTX_PIN_MAINZONE);
	mtx_dos_set_pin(&fake_screen, MTX_PIN_SCREEN);
	return mtx_dos_snapshot_bytes();
}

static int test7(void)
{
	mtx_boot_t   bt;
	mtx_budget_t b, exp;
	mtx_arena_t  ar;
	uint8_t     *p1, *p2, *p3;
	uint32_t     snap;
	int          i, j, ok = 1;

	/* planner arithmetic, checked against hand figures. `image` and `raw` are
	   both folded in: a depth that runs code of its own needs its own copy of
	   that code AND its own source of non-zone memory.
	   (a) 8 MiB arena, 256 KiB zone, 1000 B image, 256 KiB raw
	       -> per_depth 599532 -> 13 fit
	   (b) 1 MiB arena, 538 KiB snapshot, no raw -> per_depth 873860 -> 1 fits */
	b = mtx_plan(8u * 1024u * 1024u, 2048u + 4u, 262144u, 320u * 200u, 8192u,
	             1000u, 262144u);
	ok &= (b.per_depth == 599532u);
	ok &= (b.image == 1000u);
	ok &= (b.raw == 262144u);
	ok &= (b.depths_fit == 13u);
	ok &= (b.depth == (uint8_t)MTX_MAX_DEPTH);

	b = mtx_plan(1u * 1024u * 1024u, 538524u, 262144u, 64000u, 8192u, 1000u, 0u);
	ok &= (b.per_depth == 873860u);
	ok &= (b.depths_fit == 1u);
	ok &= (b.depth == 1u);

	/* arena: alignment respected, no overlap, overflow refused */
	mtx_arena_init(&ar, arena7, 4096u);
	p1 = (uint8_t *)mtx_arena_alloc(&ar, 100u, 16);
	p2 = (uint8_t *)mtx_arena_alloc(&ar, 100u, 32);
	p3 = (uint8_t *)mtx_arena_alloc(&ar, 100u, 1);
	ok &= (((uintptr_t)p1 & 15u) == 0u);
	ok &= (((uintptr_t)p2 & 31u) == 0u);
	ok &= (p1 && p2 && p3 && p1 < p2 && p2 < p3);
	ok &= ((uintptr_t)p2 - (uintptr_t)p1 >= 100u);
	ok &= (mtx_arena_alloc(&ar, 4000u, 1) == 0);
	ok &= (mtx_arena_used(&ar) <= 4096u);

	/* an arena too small to hold two depths must be refused outright */
	ok &= (mtx_dos_boot(arena7, 1u * 1024u * 1024u, MTX_ZONE_DEFAULT, T7_IMAGE,
	                    MTX_RAW_DEFAULT, wire7,
	                    heaps7, screens7, images7, raws7, &bt) == -1);

	/* real boot: carve and wire, then check the layout */
	mtx_dos_init(MTX_MAX_DEPTH, 0, 0);
	snap = wire7();
	exp = mtx_plan(T7_ARENA, snap, MTX_ZONE_DEFAULT, MTX_SCREEN_BYTES, MTX_STACK_SIZE,
	               T7_IMAGE, MTX_RAW_DEFAULT);

	if(mtx_dos_boot(arena7, T7_ARENA, MTX_ZONE_DEFAULT, T7_IMAGE, MTX_RAW_DEFAULT,
	                wire7, heaps7, screens7, images7, raws7, &bt) != 0)
		return 0;

	ok &= (bt.depth == exp.depth);
	ok &= (bt.budget.per_depth == exp.per_depth);
	ok &= (bt.budget.raw == MTX_RAW_DEFAULT);
	ok &= (bt.budget.snapshot == snap);
	for(i = 0; i < bt.depth; i++)
	{
		ok &= (heaps7[i] && screens7[i] && heaps7[i] != screens7[i]);
		ok &= (images7[i] != 0);			/* every depth owns a code slot */
		for(j = 0; j < i; j++)
			ok &= (heaps7[i] != heaps7[j] && screens7[i] != screens7[j]
			       && images7[i] != images7[j]);
	}
	/* raw pools: the ROOT has none (it allocates from DPMI) and every CHILD
	   has one of exactly the budgeted size, carved out of the arena rather
	   than overlapping anything else. */
	ok &= (raws7[0].base == 0 && raws7[0].size == 0u);
	for(i = 1; i < bt.depth; i++)
	{
		ok &= (raws7[i].base != 0 && raws7[i].size == MTX_RAW_DEFAULT);
		ok &= (raws7[i].used == 0u);
		ok &= ((uint8_t *)raws7[i].base >= arena7);
		ok &= ((uint8_t *)raws7[i].base + raws7[i].size <= arena7 + T7_ARENA);
		for(j = 0; j < i; j++)
			ok &= (raws7[i].base != raws7[j].base);
		ok &= (raws7[i].base != heaps7[i] && raws7[i].base != screens7[i]
		       && raws7[i].base != images7[i]);
	}
	/* an image slot must not overlap the region it is carved beside */
	{
		uintptr_t i0 = (uintptr_t)images7[1];
		uintptr_t s0 = (uintptr_t)screens7[1];
		ok &= (i0 >= s0 + MTX_SCREEN_BYTES || i0 + T7_IMAGE <= s0);
	}

	/* depth 0 may keep the caller's existing zone/screen (the root's live ones) */
	{
		static uint8_t root_z[16], root_s[16];
		void *h2[MTX_MAX_DEPTH], *s2[MTX_MAX_DEPTH], *i2[MTX_MAX_DEPTH];
		mtx_raw_t r2[MTX_MAX_DEPTH];
		int k;

		for(k = 0; k < MTX_MAX_DEPTH; k++) { h2[k] = 0; s2[k] = 0; i2[k] = 0; }
		h2[0] = root_z;
		s2[0] = root_s;
		if(mtx_dos_boot(arena7, T7_ARENA, MTX_ZONE_DEFAULT, T7_IMAGE, MTX_RAW_DEFAULT,
		                wire7, h2, s2, i2, r2, &bt) != 0)
			ok = 0;
		ok &= (h2[0] == root_z && s2[0] == root_s);	/* kept, not replaced */
		ok &= (h2[1] && h2[1] != (void *)root_z);
		ok &= (s2[1] && s2[1] != (void *)root_s);
		ok &= (i2[0] && i2[0] != i2[1]);	/* the root gets one too */
		ok &= (r2[0].base == 0);		/* and no raw pool */
		ok &= (r2[1].base != 0 && r2[1].size == MTX_RAW_DEFAULT);
	}
	ok &= ((uint8_t *)bt.stack_base >= arena7);
	ok &= ((uint8_t *)bt.stack_base + bt.stack_bytes <= arena7 + T7_ARENA);
	ok &= ((uint8_t *)bt.snapshot_base >= (uint8_t *)bt.stack_base + bt.stack_bytes);
	return ok;
}

/* ----------------------------------------- test 8: reentrant 2nd stage ---- */
static uint8_t  ldr_file[64];
static uint32_t ldr_pos;
static int      ldr_reads, ldr_allocs, ldr_entered;
static uint32_t ldr_alloc_size;
static uint8_t  ldr_mem[4096];
static int32_t  ldr_fdscratch[16];
static uint8_t  ldr_lumpinfo[8 * 20];

static void bcopy_(void *d, const void *s, uint32_t n)
{ uint8_t *a = (uint8_t *)d; const uint8_t *b = (const uint8_t *)s; while(n--) *a++ = *b++; }
static void bzero_(void *d, uint32_t n)
{ uint8_t *a = (uint8_t *)d; while(n--) *a++ = 0; }

static int32_t ldr_read(void *ctx, int32_t fd, void *dst, uint32_t n)
{
	(void)ctx; (void)fd;
	ldr_reads++;
	if(ldr_pos + n > sizeof(ldr_file))
		return -1;
	bcopy_(dst, ldr_file + ldr_pos, n);
	ldr_pos += n;
	return (int32_t)n;
}
static void *ldr_alloc(void *ctx, uint32_t n)
{ (void)ctx; ldr_allocs++; ldr_alloc_size = n; return ldr_mem; }
static void ldr_enter(void *ctx, void *code, uint32_t cb, uint32_t db, uint32_t ab)
{ (void)ctx; (void)cb; (void)db; (void)ab; ldr_entered = (code != 0); }

static void ldr_putfd(uint32_t idx, int32_t fd)
{ *(int32_t *)(void *)(ldr_lumpinfo + idx * 20u + 8u) = fd; }

static int test8(void)
{
	mtx_ldr1n_ops_t ops;
	mtx_ldr1n_src_t src;
	mtx_ldr1n_out_t out;
	uint32_t i;
	int ok = 1;

	ops.read  = ldr_read;
	ops.alloc = ldr_alloc;
	ops.enter = ldr_enter;

	/* descriptor list: consecutive dedup, leading -1 dropped */
	bzero_(ldr_lumpinfo, sizeof(ldr_lumpinfo));
	{ int32_t seq[8] = {3, 3, 3, 5, 5, 7, 7, 7};
	  for(i = 0; i < 8; i++) ldr_putfd(i, seq[i]); }
	ok &= (mtx_ldr1n_fdlist(ldr_lumpinfo, 8, ldr_fdscratch, 16) == 3);
	ok &= (ldr_fdscratch[0] == 3 && ldr_fdscratch[1] == 5
	    && ldr_fdscratch[2] == 7 && ldr_fdscratch[3] == -1);

	bzero_(ldr_lumpinfo, sizeof(ldr_lumpinfo));
	{ int32_t seq[4] = {-1, -1, 4, 4};
	  for(i = 0; i < 4; i++) ldr_putfd(i, seq[i]); }
	ok &= (mtx_ldr1n_fdlist(ldr_lumpinfo, 4, ldr_fdscratch, 16) == 1);
	ok &= (ldr_fdscratch[0] == 4 && ldr_fdscratch[1] == -1);

	/* a too-small output must be refused, not overflowed */
	ok &= (mtx_ldr1n_fdlist(ldr_lumpinfo, 4, ldr_fdscratch, 1) == 0);

	/* load: [bss_size][code...] in exactly two reads and one allocation */
	{
		uint32_t bss = 0x1000u, lump = 12u;

		*(uint32_t *)(void *)ldr_file = bss;
		for(i = 4; i < 12; i++)
			ldr_file[i] = (uint8_t)(0xA0u + i);
		ldr_pos = 0; ldr_reads = 0; ldr_allocs = 0; ldr_entered = 0;
		bzero_(ldr_mem, sizeof(ldr_mem));

		src.fd = 7; src.lump_size = lump; src.offset = 0;
		if(mtx_ldr1n_prepare(&ops, 0, &src, ldr_lumpinfo, 4,
		                     ldr_fdscratch, 16, &out) != 0)
			ok = 0;

		ok &= (ldr_reads == 2);
		ok &= (ldr_allocs == 1);
		ok &= (ldr_alloc_size == bss + lump + 32u);
		ok &= (out.code == ldr_mem);
		ok &= (out.code_size == bss + lump + 32u);
		ok &= (*(uint32_t *)out.code == bss);
		ok &= (((uint8_t *)out.code)[4]  == ldr_file[4]);
		ok &= (((uint8_t *)out.code)[11] == ldr_file[11]);
		ok &= (out.fdlist_len == 1 && out.fdlist[0] == 4 && out.fdlist[1] == -1);

		/* hand-off sets the flag */
		ops.enter(0, out.code, 0x1000u, 0x2000u, 0x3000u);
		ok &= (ldr_entered == 1);

		/* a missing service must be reported, not ignored */
		{
			mtx_ldr1n_ops_t bad = ops;
			bad.alloc = 0;
			ok &= (mtx_ldr1n_load(&bad, 0, &src, &out.code, &out.code_size) == -1);
		}
	}
	return ok;
}

/* ------------------------------ test 9: yield point / frame-boundary ---- */
static int t9_ord[64];
static int t9_n;
static int t9_frames[MTX_MAX_DEPTH];

static void t9_child(void *a)
{
	int i;
	(void)a;
	for(i = 0; i < 4; i++)
	{
		t9_frames[mtx_depth()]++;
		t9_ord[t9_n++] = (int)mtx_depth();
		if(i == 1)
			mtx_request_yield();	/* serviced at the NEXT frame boundary */
		mtx_frame_tick();
	}
	mtx_finish();
}

static int test9(void)
{
	int ok = 1;

	t9_n = 0;
	t9_frames[0] = t9_frames[1] = 0;
	mtx_request_cancel();

	mtx_init(MTX_MAX_DEPTH, 0, 0, 0);

	/* depth 1 runs two frames, then requests an upward yield, which the next
	   frame_tick services - so control is back here after the push */
	mtx_push(t9_child, 0);
	ok &= (t9_frames[1] == 2);
	ok &= (!mtx_request_pending());		/* consumed exactly once */

	/* root frame, then ask to go back down */
	t9_frames[0]++;
	t9_ord[t9_n++] = 0;
	mtx_request_switch(1);
	ok &= (mtx_request_pending());
	mtx_frame_tick();			/* -> depth 1 resumes here */

	/* depth 1 finished its remaining two frames and returned */
	ok &= (t9_frames[1] == 4);
	t9_frames[0]++;
	t9_ord[t9_n++] = 0;
	ok &= (!mtx_request_pending());

	/* interleaving must be frame-aligned: 1,1,0,1,1,0 */
	ok &= (t9_n == 6);
	ok &= (t9_ord[0] == 1 && t9_ord[1] == 1 && t9_ord[2] == 0 &&
	       t9_ord[3] == 1 && t9_ord[4] == 1 && t9_ord[5] == 0);
	ok &= (t9_frames[0] == 2 && t9_frames[1] == 4);

	/* a request naming a depth that is not live must be dropped, not crash */
	mtx_request_switch(7);
	mtx_frame_tick();
	ok &= (!mtx_request_pending());
	ok &= (mtx_depth() == 0);

	/* a snapshot taken now must show nothing pending */
	ok &= (mtx_request_kind() == MTX_REQ_NONE);
	return ok;
}

/* ------------------------- test 10: the ops table must not dangle ---------- */
/* mtx_init copies the table it is handed. Registering from a frame that then
   dies must still give working save/load callbacks on later switches: keeping
   the caller's pointer made the switch call through recycled stack memory,
   which inside ACE is a wild jump (no MMU to catch it, unlike the host).
   Checked by inspecting the table the scheduler will actually call - NOT by
   comparing addresses, because returning a dead frame's address is undefined
   and the optimiser is free to fold it to NULL. */
static uint32_t lt_save, lt_load, lt_ran;

static void lt_s_save(mtx_context_t *o) { (void)o; lt_save++; }
static void lt_s_load(mtx_context_t *i) { (void)i; lt_load++; }
static void lt_child(void *a) { (void)a; lt_ran++; }

/* noinline: with the table inlined into the caller its storage stays live and
   the dangling case would not reproduce. */
static __attribute__((noinline)) void lt_register(void)
{
	mtx_host_ops_t ops;			/* deliberately short-lived */
	ops.save_state = lt_s_save;
	ops.load_state = lt_s_load;
	mtx_init(MTX_MAX_DEPTH, &ops, 0, 0);
}

static __attribute__((noinline)) void lt_clobber(void)
{
	volatile uint32_t junk[128];
	volatile uint32_t sink = 0;
	uint32_t i;

	for(i = 0; i < 128; i++)
		junk[i] = 0x4D4D4D4Du;		/* 'MMMM': what the DOS fault dumped */
	sink = junk[0];				/* keep the loop from being dropped */
	(void)sink;
}

static int test10(void)
{
	const mtx_host_ops_t *t;
	uint32_t sp, addr;

	lt_save = lt_load = lt_ran = 0;
	lt_register();
	lt_clobber();

	t = (const mtx_host_ops_t *)mtx_debug_ops();

	/* the scheduler must still be holding OUR table, not a clobbered frame */
	if(!t || t->save_state != lt_s_save || t->load_state != lt_s_load)
		return 0;

	/* ... and it must live off-stack entirely */
	sp   = esp_of();
	addr = (uint32_t)(uintptr_t)t;
	if(addr <= sp && addr > sp - 65536u)
		return 0;

	mtx_push(lt_child, 0);
	/* down: save(0) load(1); child returns: save(1) load(0) */
	return lt_ran == 1 && lt_save == 2 && lt_load == 2;
}

/* ------------------- test 11: reentrant first stage (ldr0N) --------------- */
/* The point of ldr0N is that it takes its bases as DATA instead of re-deriving
   them from the startup stack, and hands off with them in registers. That is
   testable without DOS: point code_base at a stand-in for Doom's printf (ldr0N
   reaches it through code_base + 0x3FE40), let it jump to a small asm stage that
   records the registers and comes back, and check both ends. */
/* non-static on purpose: the asm stage below references these by name */
uint32_t l0_esi, l0_edi, l0_ebx, l0_ecx, l0_ebp, l0_printed;
char     l0_banner[64];

static void l0_printf(const char *s)
{
	uint32_t i;

	l0_printed++;
	for(i = 0; i < sizeof(l0_banner) - 1 && s[i]; i++)
		l0_banner[i] = s[i];
	l0_banner[i] = 0;
}

/* The stage ldr0N jumps to. It records the registers it was handed and then
   `ret`s: ldr0N was reached by a call, so its return address is still on the
   stack and the test's own code continues normally afterwards. */
__asm__(
	".text\n"
	".globl l0_stage\n"
	"l0_stage:\n"
	"	mov %esi, l0_esi\n"
	"	mov %edi, l0_edi\n"
	"	mov %ebx, l0_ebx\n"
	"	mov %ecx, l0_ecx\n"
	"	mov %ebp, l0_ebp\n"
	"	ret\n"
);
extern void l0_stage(void);

/*
 * ldr0N hands off and never returns, and the registers it loads ARE the
 * hand-off - so it clobbers ESI/EDI/EBX/ECX and does not put them back. Its
 * normal caller (the engine's loader path) is abandoned and cannot care. A
 * caller that DOES expect to continue has to contain that itself, which is what
 * this wrapper is: it brackets the hand-off with the registers it must keep.
 */
__asm__(
	".text\n"
	".globl l0_call\n"
	"l0_call:\n"
	"	push %ebx\n"
	"	push %esi\n"
	"	push %edi\n"
	"	push %ebp\n"
	"	mov 20(%esp), %eax\n"		/* the desc, past the four saved registers */
	"	push %eax\n"
	"	call mtx_ldr0n_entry\n"	/* returns only because l0_stage rets */
	"	add $4, %esp\n"
	"	pop %ebp\n"
	"	pop %edi\n"
	"	pop %esi\n"
	"	pop %ebx\n"
	"	ret\n"
);
extern void l0_call(const mtx_ldr0n_desc_t *d);

static int test11(void)
{
	mtx_ldr0n_desc_t d;
	uint32_t code_base = (uint32_t)(uintptr_t)&l0_printf - 0x3FE40u;

	l0_printed = 0;
	l0_esi = l0_edi = l0_ebx = l0_ecx = l0_ebp = 0;
	l0_banner[0] = 0;

	d.banner     = "banner";
	d.code_base  = code_base;
	d.data_base  = 0x1234u;
	d.next_stage = (void *)&l0_stage;
	d.arg        = 0x5678u;
	/* the parameter block for the next stage; 0x9ABC is not a real block, it
	   is a value that could not survive by accident */
	d.params     = 0x9ABCu;

	l0_call(&d);

	/* banner printed through the base it was given, and every base handed on.
	   ECX matters particularly: loaded before the printf call it would arrive as
	   garbage, because a C function is free to clobber eax/ecx/edx. EBP matters
	   for the nested engine image, whose entry is the only reader and cannot
	   learn its depth any other way. */
	return l0_printed == 1
	    && l0_banner[0] == 'b' && l0_banner[5] == 'r' && l0_banner[6] == 0
	    && l0_esi == code_base
	    && l0_edi == 0x1234u
	    && l0_ebx == (uint32_t)(uintptr_t)&l0_stage
	    && l0_ecx == 0x5678u
	    && l0_ebp == 0x9ABCu;
}

/* ---------------------------------------------------------------- test 12 */
/*
 * A nested depth's zone (mtx_zone.c).
 *
 * Two things have to hold, and the second is the one that is easy to fake: the
 * builder must lay out a zone Doom's allocator can walk, AND the checker must
 * actually REJECT a broken one. The corruption cases below are exactly the three
 * invariants the engine's own zone_info() enforces - block size touches the next
 * block, the next block's back link, and no two consecutive free blocks - because
 * a checker that cannot see those would pass every zone ever built, corrupt ones
 * included. So the negative cases are the point of this test, not a formality.
 *
 * What this test deliberately does NOT do is re-implement Doom's Z_Malloc. The
 * authoritative "can this zone be used" answer comes from the real allocator, and
 * the live DOSBox run asks it (mtx_engine_zone_init). Guessing Z_Malloc's split
 * arithmetic here would only test this file's guess against itself.
 */
#define T12_BYTES 4096u

static uint8_t t12_mem[T12_BYTES]  __attribute__((aligned(16)));
static uint8_t t12_zero[256]       __attribute__((aligned(16)));	/* stays zeroed */

/* Split the single free block in two by hand, the way the allocator eventually
   will: first block in use, second free, ring rewired. Leaves both free so the
   "two consecutive free blocks" case can be observed. */
static void t12_split(void)
{
	mtx_memzone_t *z = (mtx_memzone_t *)t12_mem;
	mtx_memblock_t *b1 = (mtx_memblock_t *)(t12_mem + sizeof(mtx_memzone_t));
	mtx_memblock_t *b2 = (mtx_memblock_t *)((uint8_t *)b1 + 1024u);

	b2->size = (int32_t)(b1->size - 1024);
	b2->user = 0;
	b2->tag = 0;
	b2->id = 0;
	b2->next = &z->blocklist;
	b2->prev = b1;

	b1->size = 1024;
	b1->next = b2;
	z->blocklist.prev = b2;
	z->rover = b1;
}

static int test12(void)
{
	mtx_memzone_t *z = (mtx_memzone_t *)t12_mem;
	mtx_memblock_t *b1 = (mtx_memblock_t *)(t12_mem + sizeof(mtx_memzone_t));
	mtx_memblock_t *b2 = (mtx_memblock_t *)((uint8_t *)b1 + 1024u);
	int r;

	/* --- shape: one block, spanning exactly the rest of the region --- */
	mtx_zone_build(t12_mem, T12_BYTES);

	if(mtx_zone_check(t12_mem) != 0) return 0;
	if(z->size != (int32_t)T12_BYTES) return 0;
	if(z->blocklist.next != b1 || z->blocklist.prev != b1) return 0;
	if((void *)z->blocklist.user != (void *)z) return 0;
	if(z->blocklist.id != MTX_ZONEID) return 0;
	if(z->blocklist.tag != MTX_PU_STATIC) return 0;
	if(z->rover != b1) return 0;
	if(b1->prev != &z->blocklist || b1->next != &z->blocklist) return 0;
	if(b1->user || b1->tag || b1->id) return 0;
	if(b1->size != (int32_t)(T12_BYTES - (uint32_t)sizeof(mtx_memzone_t))) return 0;
	if((uint8_t *)b1 + b1->size != t12_mem + T12_BYTES) return 0;	/* nothing lost */

	/* --- a region too small to hold a zone is refused, not built --- */
	mtx_zone_build(t12_zero, 8);
	if(mtx_zone_check(t12_zero) == 0) return 0;

	/* --- header corruption must be visible --- */
	mtx_zone_build(t12_mem, T12_BYTES);
	z->blocklist.id = 0;
	if(mtx_zone_check(t12_mem) == 0) return 0;
	z->blocklist.id = MTX_ZONEID;

	z->blocklist.user = 0;
	if(mtx_zone_check(t12_mem) == 0) return 0;
	z->blocklist.user = (void **)z;

	/* --- the three heap invariants, each broken on purpose --- */
	mtx_zone_build(t12_mem, T12_BYTES);
	t12_split();

	r = mtx_zone_check(t12_mem);
	if(r != 10) return 0;			/* two consecutive free blocks */

	b1->user = (void **)1;			/* allocate the first: now legal */
	if(mtx_zone_check(t12_mem) != 0) return 0;

	b2->prev = &z->blocklist;		/* b2 loses its back link */
	r = mtx_zone_check(t12_mem);
	if(r != 9) return 0;
	b2->prev = b1;
	if(mtx_zone_check(t12_mem) != 0) return 0;

	b1->size += 1;				/* block no longer touches the next */
	r = mtx_zone_check(t12_mem);
	if(r != 8) return 0;
	b1->size -= 1;
	if(mtx_zone_check(t12_mem) != 0) return 0;

	return 1;
}

/* ---------------------------------------------------------------- test 13 */
/*
 * A depth's screen region must cover what the ENGINE puts behind `screen_buffer`.
 *
 * The engine reads 69632 bytes at screen_buffer + 64000 (main.c, the loader
 * progress bar) and 0x28000 bytes at screen_buffer + 64000 + 69632 (textpars.h,
 * TP_MEMORY_ADDR), on top of the 320x200 frame at offset 0. Sizing a depth's
 * screen at one frame therefore lets a nested engine write ~233 KiB past its own
 * buffer - into the next depth's zone.
 *
 * The total is repeated here as a literal on purpose. A test that recomputed it
 * from the same constants it is checking would pass no matter what those constants
 * became, which is exactly the failure mode being guarded against.
 */
#define T13_ENGINE_APPETITE  (64000u + 69632u + 0x28000u)	/* 297472 */

static int test13(void)
{
	/* covers the engine's whole use of the pointer */
	if(MTX_SCREEN_BYTES < T13_ENGINE_APPETITE) return 0;

	/* the three named parts really are the derivation, not a coincidence */
	if(MTX_SCREEN_BYTES != MTX_SCREEN_FRAME_BYTES + MTX_SCREEN_LOADER_BYTES
	                     + MTX_SCREEN_PARSE_BYTES) return 0;

	/* and a depth still has room for a whole frame at offset 0 */
	if(MTX_SCREEN_FRAME_BYTES < 320u * 200u) return 0;

	/* two depths' screen regions must not overlap in the plan (test 7 checks the
	   carve; this checks the arithmetic the carve is based on) */
	if(MTX_SCREEN_BYTES * 2u <= MTX_SCREEN_BYTES) return 0;

	return 1;
}

/* ---------------------------------------------------------------- test 14 */
/*
 * Classifying the engine's patches (mtx_hooks.c).
 *
 * The patch LENGTHS decide how many bytes a depth saves and restores, so they are the
 * whole point: too few and one depth's patch stays visible to the others, too many and
 * a restore overwrites the instruction next door. The expected numbers below are
 * written out from what the engine's installer actually writes (`utils_install_hooks`:
 * opcode + rel32 for call/jmp, the value field as a memset count for SET_NOPS, the
 * length packed in the type's high bits for MEM_COPY) - NOT derived from the function
 * under test, which would make the test agree with any bug.
 */
#define T14_CODE 0x00100000u
#define T14_DATA 0x00200000u

static uint32_t t14_addr[16], t14_len[16], t14_n;

static int t14_add(void *ctx, void *addr, uint32_t len)
{
	(void)ctx;
	if(t14_n >= 16)
		return -1;			/* registry full */
	t14_addr[t14_n] = (uint32_t)(uintptr_t)addr;
	t14_len[t14_n]  = len;
	t14_n++;
	return 0;
}

static int t14_full(void *ctx, void *addr, uint32_t len)
{
	(void)ctx; (void)addr; (void)len;
	return -1;				/* always refuses */
}

static int test14(void)
{
	/* a table shaped like the engine's: entries that patch Doom's memory, entries
	   that only READ from it, a terminator, and an entry past the terminator that
	   must never be reached */
	static const mtx_hook_t tab[] =
	{
		{0x0001000, MTX_HOOK_CODE | MTX_HOOK_CALL_ACE,  0xDEADu},
		{0x0002000, MTX_HOOK_CODE | MTX_HOOK_JMP_DOOM,  0x1D4A6u},
		{0x0003000, MTX_HOOK_DATA | MTX_HOOK_UINT32,    0xBEEFu},
		{0x0004000, MTX_HOOK_DATA | MTX_HOOK_UINT16,    0xD089u},
		{0x0005000, MTX_HOOK_CODE | MTX_HOOK_UINT8,     0xC3u},
		{0x0006000, MTX_HOOK_DATA | MTX_HOOK_SET_NOPS,  5u},		/* len from value */
		{0x0007000, MTX_HOOK_DATA | (9u << 16) | MTX_HOOK_MEM_COPY, 0x1234u}, /* len 9 */
		{0x0008000, MTX_HOOK_DATA | MTX_HOOK_IMPORT,    0u},		/* not a patch */
		{0x0009000, MTX_HOOK_DATA | MTX_HOOK_READ32,    0u},		/* not a patch */
		{0,         MTX_HOOK_CODE | MTX_HOOK_UINT8,     0u},		/* terminator */
		{0x000A000, MTX_HOOK_CODE | MTX_HOOK_UINT8,     0xC3u},		/* unreachable */
	};
	uint32_t n;

	/* lengths, one per kind the installer writes */
	if(mtx_hook_patch_len(MTX_HOOK_CODE | MTX_HOOK_CALL_ACE,  0) != 5) return 0;
	if(mtx_hook_patch_len(MTX_HOOK_CODE | MTX_HOOK_JMP_ACE,   0) != 5) return 0;
	if(mtx_hook_patch_len(MTX_HOOK_CODE | MTX_HOOK_CALL_DOOM, 0) != 5) return 0;
	if(mtx_hook_patch_len(MTX_HOOK_DATA | MTX_HOOK_UINT32,    0) != 4) return 0;
	if(mtx_hook_patch_len(MTX_HOOK_DATA | MTX_HOOK_ABSADDR_DATA, 0) != 4) return 0;
	if(mtx_hook_patch_len(MTX_HOOK_DATA | MTX_HOOK_UINT16,    0) != 2) return 0;
	if(mtx_hook_patch_len(MTX_HOOK_CODE | MTX_HOOK_UINT8,     0) != 1) return 0;
	if(mtx_hook_patch_len(MTX_HOOK_DATA | MTX_HOOK_SET_NOPS,  7) != 7) return 0;
	if(mtx_hook_patch_len(MTX_HOOK_DATA | (12u << 16) | MTX_HOOK_MEM_COPY, 0) != 12) return 0;
	/* and the ones with nothing to restore */
	if(mtx_hook_patch_len(MTX_HOOK_DATA | MTX_HOOK_IMPORT, 0) != 0) return 0;
	if(mtx_hook_patch_len(MTX_HOOK_DATA | MTX_HOOK_READ8,  0) != 0) return 0;
	if(mtx_hook_patch_len(MTX_HOOK_DATA | MTX_HOOK_READ32, 0) != 0) return 0;

	/* addresses: mirror the installer's segment arithmetic, refuse a bare address */
	if(mtx_hook_patch_addr(0x10, MTX_HOOK_CODE, T14_CODE, T14_DATA) != T14_CODE + 0x10) return 0;
	if(mtx_hook_patch_addr(0x10, MTX_HOOK_DATA, T14_CODE, T14_DATA) != T14_DATA + 0x10) return 0;
	if(mtx_hook_patch_addr(0x10, 0,             T14_CODE, T14_DATA) != 0) return 0;
	if(mtx_hook_patch_addr(0x10, MTX_HOOK_UINT8, T14_CODE, T14_DATA) != 0) return 0;

	/* the walk: 7 patches registered, the two READ/IMPORT ones skipped, the
	   post-terminator entry never reached */
	t14_n = 0;
	n = mtx_hooks_scan(tab, sizeof(tab) / sizeof(tab[0]), T14_CODE, T14_DATA, t14_add, 0);
	if(n != 7 || t14_n != 7) return 0;
	if(t14_addr[0] != T14_CODE + 0x1000 || t14_len[0] != 5) return 0;
	if(t14_addr[1] != T14_CODE + 0x2000 || t14_len[1] != 5) return 0;
	if(t14_addr[2] != T14_DATA + 0x3000 || t14_len[2] != 4) return 0;
	if(t14_addr[3] != T14_DATA + 0x4000 || t14_len[3] != 2) return 0;
	if(t14_addr[4] != T14_CODE + 0x5000 || t14_len[4] != 1) return 0;
	if(t14_addr[5] != T14_DATA + 0x6000 || t14_len[5] != 5) return 0;
	if(t14_addr[6] != T14_DATA + 0x7000 || t14_len[6] != 9) return 0;

	/* a registry that cannot take them all must be REPORTED, not silently
	   truncated: an isolation that quietly drops patches is worse than none,
	   because it looks like it works. Checked at the FIRST entry too, where a
	   "return the negative count" encoding would have collided with 0. */
	if(mtx_hooks_scan(tab, sizeof(tab) / sizeof(tab[0]), T14_CODE, T14_DATA,
	                  t14_full, 0) != MTX_HOOKS_SCAN_REFUSED) return 0;

	/* an empty table is not a crash */
	t14_n = 0;
	if(mtx_hooks_scan(tab, 0, T14_CODE, T14_DATA, t14_add, 0) != 0) return 0;

	return 1;
}

/* ---------------------------------- test 15: a depth's raw pool ----------- *
 *
 * The pool is what a nested engine instance allocates its non-zone memory from,
 * so its semantics have to be right rather than merely working once. The two
 * that matter: free() only returns memory for the NEWEST block (and says so in
 * its counters when it cannot - an honest leak counter beats a lie), and a
 * pointer this pool did not hand out is never walked as a block.
 */
#define T15_BYTES 4096
static uint8_t t15_mem[T15_BYTES] __attribute__((aligned(16)));
static uint8_t t15_foreign[64];

static int test15(void)
{
	mtx_raw_t p;
	uint8_t *a, *b, *c, *z;
	void *moved;
	uint32_t u1;
	int i, ok = 1;

	mtx_raw_init(&p, t15_mem, T15_BYTES);
	ok &= (p.base == t15_mem && p.size == T15_BYTES && p.used == 0u);

	/* nothing is owned before anything is handed out */
	ok &= (!mtx_raw_owns(&p, t15_mem));
	ok &= (!mtx_raw_owns(&p, 0));

	a = (uint8_t *)mtx_raw_alloc(&p, 100u);
	ok &= (a != 0);
	ok &= (((uintptr_t)a & (MTX_RAW_ALIGN - 1u)) == 0u);	/* 8-aligned */
	ok &= (mtx_raw_owns(&p, a));
	ok &= (p.used == MTX_RAW_HDR + 104u);			/* align8(100) */
	ok &= (p.served == 1u && p.refusals == 0u);
	ok &= (mtx_raw_avail(&p) == T15_BYTES - p.used);

	/* a ZERO-size request is served, like Doom's own malloc(0): the engine's
	   loaders really do ask for zero, and refusing it made a working call
	   fatal (measured live: "Texture memory allocation failed! (0B)"). The
	   block is its header and nothing else - and the pool's own accounting
	   must say so, so the following allocation still gets fresh bytes. */
	u1 = p.used;
	z = (uint8_t *)mtx_raw_alloc(&p, 0u);
	ok &= (z != 0 && mtx_raw_owns(&p, z));
	ok &= (p.used == u1 + MTX_RAW_HDR + MTX_RAW_ALIGN);	/* a minimum, not 0 */
	ok &= (p.refusals == 0u);
	mtx_raw_free(&p, z);
	ok &= (p.reclaimed == 1u && p.used == u1);

	/* The engine's own lump-table pattern, and the one that broke it: a 1-byte
	   request grown into tens of kilobytes. The tip test compares against the
	   block's OCCUPANCY (8 for a 1-byte request), not the requested size - with
	   the size, this was never the tip, so the grow moved the block, leaked the
	   original, and the instance's lump table silently stopped growing. */
	{
		static uint8_t rmem[65536] __attribute__((aligned(16)));
		mtx_raw_t r;
		uint8_t *one, *big;

		mtx_raw_init(&r, rmem, sizeof(rmem));
		one = (uint8_t *)mtx_raw_alloc(&r, 1u);
		ok &= (one != 0 && r.used == MTX_RAW_HDR + MTX_RAW_ALIGN);
		big = (uint8_t *)mtx_raw_realloc(&r, one, 58380u);
		ok &= (big == one);			/* grown in place */
		ok &= (r.used == MTX_RAW_HDR + 58384u);
		ok &= (r.served == 1u);			/* no second allocation */
		ok &= (r.leaked == 0u);
		mtx_raw_free(&r, big);
		ok &= (r.reclaimed == 1u && r.used == 0u);
	}

	b = (uint8_t *)mtx_raw_alloc(&p, 100u);
	ok &= (b != 0 && b != a && b >= a + 100u);
	ok &= (mtx_raw_owns(&p, a) && mtx_raw_owns(&p, b));

	/* PROVENANCE. Four different ways to be wrong, all of which must be
	   refused: outside the pool on either side, misaligned, and a pointer
	   whose block magic was overwritten (a buffer overrun on a neighbouring
	   block looks exactly like this, and walking it as a block would take the
	   size from whatever bytes happen to be there). The out-of-range ones go
	   through an integer so this stays a runtime test rather than a
	   compile-time array-bounds warning. */
	{
		uintptr_t base = (uintptr_t)t15_mem;

		ok &= (!mtx_raw_owns(&p, t15_foreign));
		ok &= (!mtx_raw_owns(&p, (void *)(base - 8u)));
		ok &= (!mtx_raw_owns(&p, (void *)(base + T15_BYTES + 8u)));
		ok &= (!mtx_raw_owns(&p, a + 1u));
	}

	/* A pool handed a MISALIGNED base still hands out aligned blocks: the base
	   is what everything is measured from, and the ownership test requires
	   aligned payloads (that is what makes free() safe against a foreign
	   pointer). Measured in DOSBox, where Doom's allocator returned a base 4
	   bytes off 8 and the pool then disowned its own memory: realloc fell
	   through to the DPMI heap, which returned the pointer untouched. */
	{
		static uint8_t off_mem[T15_BYTES + 8];
		mtx_raw_t q;
		uint8_t *x, *y;

		mtx_raw_init(&q, off_mem + 4, T15_BYTES);	/* 4-aligned, not 8 */
		ok &= (((uintptr_t)q.base & (MTX_RAW_ALIGN - 1u)) == 0u);
		x = (uint8_t *)mtx_raw_alloc(&q, 24u);
		y = (uint8_t *)mtx_raw_alloc(&q, 8u);
		ok &= (x && y);
		ok &= (((uintptr_t)x & (MTX_RAW_ALIGN - 1u)) == 0u);
		ok &= (((uintptr_t)y & (MTX_RAW_ALIGN - 1u)) == 0u);
		ok &= (mtx_raw_owns(&q, x) && mtx_raw_owns(&q, y));
		ok &= (mtx_raw_realloc(&q, y, 64u) == y);	/* tip, in place */
		mtx_raw_free(&q, y);
		ok &= (q.reclaimed == 1u && q.invalid == 0u);
	}

	/* The arena has the same duty, one level up: its base comes from Doom's
	   allocator, which does not promise more than 4-byte alignment, and
	   `mtx_arena_alloc` aligns offsets RELATIVE to that base - so a misaligned
	   base silently produced misaligned blocks, which is how the raw pool ended
	   up 4 bytes off. Handed a misaligned base, it must still carve aligned
	   blocks. */
	{
		static uint8_t odd[512];
		mtx_arena_t ar;
		void *p1, *p2;

		mtx_arena_init(&ar, odd + 4, 256u);
		p1 = mtx_arena_alloc(&ar, 100u, 8);
		p2 = mtx_arena_alloc(&ar, 100u, 32);
		ok &= (p1 && p2);
		ok &= (((uintptr_t)p1 & 7u) == 0u);
		ok &= (((uintptr_t)p2 & 31u) == 0u);
		ok &= ((uint8_t *)p1 >= odd && (uint8_t *)p2 + 100u <= odd + sizeof(odd));
		ok &= (ar.size <= 256u && ar.size >= 200u);	/* only the padding is lost */
	}

	u1 = p.used;
	mtx_raw_free(&p, t15_foreign);
	ok &= (p.invalid == 1u && p.used == u1);	/* counted, and inert */

	c = (uint8_t *)mtx_raw_alloc(&p, 16u);
	ok &= (c != 0 && mtx_raw_owns(&p, c));
	*((uint32_t *)c - 1) = 0xDEADBEEFu;		/* clobber the block magic */
	ok &= (!mtx_raw_owns(&p, c));
	mtx_raw_free(&p, c);
	ok &= (p.invalid == 2u && p.used == u1 + MTX_RAW_HDR + 16u);
	*((uint32_t *)c - 1) = MTX_RAW_MAGIC;		/* put it back */
	ok &= (mtx_raw_owns(&p, c));

	/* freeing the TIP really does return memory - and the reclaimed bytes are
	   no longer handed out. Counted as a DELTA: the pool has already reclaimed
	   once (the zero-size block above), so an absolute count here would be
	   asserting the test's own history rather than the behaviour. */
	u1 = p.used;
	{
		uint32_t rc = p.reclaimed;

		mtx_raw_free(&p, c);
		ok &= (p.reclaimed == rc + 1u && p.leaked == 0u);
	}
	ok &= (p.used == u1 - (MTX_RAW_HDR + 16u));
	ok &= (!mtx_raw_owns(&p, c));

	/* realloc at the tip: grown in place, contents intact */
	c = (uint8_t *)mtx_raw_alloc(&p, 32u);
	ok &= (c != 0);
	for(i = 0; i < 32; i++)
		c[i] = (uint8_t)(i + 1);
	u1 = p.used;
	moved = mtx_raw_realloc(&p, c, 64u);
	ok &= (moved == c);				/* in place, not a move */
	ok &= (p.used == u1 - (MTX_RAW_HDR + 32u) + MTX_RAW_HDR + 64u);
	for(i = 0; i < 32; i++)
		ok &= (c[i] == (uint8_t)(i + 1));

	/* realloc at the tip, shrunk: gives the excess back */
	u1 = p.used;
	moved = mtx_raw_realloc(&p, c, 16u);
	ok &= (moved == c);
	ok &= (p.used == u1 - (MTX_RAW_HDR + 64u) + MTX_RAW_HDR + 16u);
	for(i = 0; i < 16; i++)
		ok &= (c[i] == (uint8_t)(i + 1));

	/* realloc of a block that is NOT the tip has to move it, must copy what
	   the two sizes have in common, and must count the old block as leaked
	   rather than pretend it came back */
	for(i = 0; i < 100; i++)
		b[i] = (uint8_t)(0xA0 + (i & 15));
	moved = mtx_raw_realloc(&p, b, 200u);
	ok &= (moved != 0 && moved != (void *)b);
	for(i = 0; i < 100; i++)
		ok &= (((uint8_t *)moved)[i] == (uint8_t)(0xA0 + (i & 15)));
	ok &= (p.leaked == 1u && p.leaked_bytes == 100u);
	ok &= (p.invalid == 2u);	/* a move is not a foreign free */

	/* exhaustion: refused, and the SIZE is recorded - that number is what
	   says whether the pool is too small or the code asked for something
	   absurd */
	u1 = p.used;
	ok &= (mtx_raw_realloc(&p, 0, T15_BYTES * 4u) == 0);
	ok &= (p.want_bytes == T15_BYTES * 4u);
	ok &= (p.used == u1);

	/* the accounting stays self-consistent through all of it */
	ok &= (p.used <= p.size);
	ok &= (mtx_raw_used(&p) == p.used);
	ok &= (mtx_raw_avail(&p) == p.size - p.used);
	ok &= (mtx_raw_owns(&p, moved));	/* the moved block is still live */

	/* a pool with no memory refuses everything and owns nothing: the engine
	   calls these on the ROOT's behalf too, where there is no pool */
	mtx_raw_init(&p, 0, 0);
	ok &= (mtx_raw_alloc(&p, 16u) == 0);
	ok &= (!mtx_raw_owns(&p, moved));
	mtx_raw_free(&p, moved);			/* inert, not a crash */

	return ok;
}

/* --------------------------- test 16: a depth faults, the ring survives --- */
/* A ring the way the engine builds it: the root pushes two SIBLINGS, each hands
   the machine back to the root, and the root deals turns. Depth 2 crashes on its
   second turn. The ring must route around it, the other child must keep its own
   state, and a respawned depth 2 must start from its entry again - fresh, not
   resumed where it died. */
static int t16_n1, t16_n2, t16_gen;
static void t16_one(void *a)
{
	(void)a;
	for(;;) { t16_n1++; t('a'); mtx_switch_to(MTX_ROOT_DEPTH); }
}
static void t16_two(void *a)
{
	int mine = 0;
	t16_gen = (int)(uintptr_t)a;
	for(;;)
	{
		mine++; t16_n2++; t((char)('0' + t16_gen));
		if(t16_gen == 1 && mine == 2)
		{
			t('X');				/* the crash */
			mtx_fault_away(MTX_ROOT_DEPTH);
			t('!');				/* must never run */
		}
		mtx_switch_to(MTX_ROOT_DEPTH);
	}
}
static int test16(void)
{
	int ok = 1, turn;

	mtx_init(4, 0, 0, 0);
	tr_reset();
	t16_n1 = t16_n2 = t16_gen = 0;

	ok &= mtx_fault_away(1) == MTX_EBADSLOT;		/* the root cannot fault away */
	mtx_push(t16_one, 0);
	mtx_push(t16_two, (void *)(uintptr_t)1);
	ok &= mtx_respawn(2, t16_two, 0) == MTX_EBADSLOT;	/* not while it is live */

	for(turn = 0; turn < 6; turn++)
		if(mtx_alive((uint8_t)(1 + (turn & 1))))
			mtx_switch_to((uint8_t)(1 + (turn & 1)));
	/* pushes: a 1; turns: a 1X (crash), then only depth 1 runs */
	ok &= tr_eq("a1a1Xaa");
	ok &= !mtx_alive(2) && mtx_alive(1);

	ok &= mtx_respawn(2, t16_two, (void *)(uintptr_t)2) == MTX_OK;
	ok &= mtx_alive(2);
	tr_reset();
	mtx_switch_to(2);					/* starts at its entry */
	mtx_switch_to(1);
	mtx_switch_to(2);
	ok &= tr_eq("2a2") && t16_gen == 2;
	ok &= t16_n1 == 5;					/* depth 1 kept its own count */

	mtx_init(MTX_MAX_DEPTH, 0, 0, 0);
	return ok;
}

/* ------------------------------------------------------------------- main */
void _start(void)
{
	int ok = 1, r;

	mtx_init(MTX_MAX_DEPTH, 0, 0, 0);

	puts_("matryoshka host test\n");
	puts_("  depth ceiling: "); putu(mtx_max_depth()); puts_("\n");

	r = test1(); puts_("  [1] nesting order .......... "); puts_(r ? "PASS" : "FAIL"); puts_("\n"); ok &= r;
	r = test2(); puts_("  [2] switch_to + per-depth state "); puts_(r ? "PASS" : "FAIL"); puts_("\n"); ok &= r;
	r = test3(); puts_("  [3] depth ceiling ......... "); puts_(r ? "PASS" : "FAIL"); puts_("\n"); ok &= r;
	r = test4(); puts_("  [4] save/load ordering .... "); puts_(r ? "PASS" : "FAIL"); puts_("\n"); ok &= r;
	r = test5(); puts_("  [5] distinct stacks ....... "); puts_(r ? "PASS" : "FAIL"); puts_("\n"); ok &= r;
	r = test6(); puts_("  [6] state snapshot + isolation "); puts_(r ? "PASS" : "FAIL"); puts_("\n"); ok &= r;
	r = test7(); puts_("  [7] arena + budget + boot .. "); puts_(r ? "PASS" : "FAIL"); puts_("\n"); ok &= r;
	r = test8(); puts_("  [8] reentrant 2nd stage .... "); puts_(r ? "PASS" : "FAIL"); puts_("\n"); ok &= r;
	r = test9(); puts_("  [9] yield point (frame tick) "); puts_(r ? "PASS" : "FAIL"); puts_("\n"); ok &= r;
	r = test10(); puts_("  [10] ops table lifetime .... "); puts_(r ? "PASS" : "FAIL"); puts_("\n"); ok &= r;
	r = test11(); puts_("  [11] reentrant 1st stage ... "); puts_(r ? "PASS" : "FAIL"); puts_("\n"); ok &= r;
	r = test12(); puts_("  [12] nested depth zone ...... "); puts_(r ? "PASS" : "FAIL"); puts_("\n"); ok &= r;
	r = test13(); puts_("  [13] depth screen budget .... "); puts_(r ? "PASS" : "FAIL"); puts_("\n"); ok &= r;
	r = test14(); puts_("  [14] engine patch isolation . "); puts_(r ? "PASS" : "FAIL"); puts_("\n"); ok &= r;
	r = test15(); puts_("  [15] depth raw pool ......... "); puts_(r ? "PASS" : "FAIL"); puts_("\n"); ok &= r;
	r = test16(); puts_("  [16] fault containment ..... "); puts_(r ? "PASS" : "FAIL"); puts_("\n"); ok &= r;

	puts_(ok ? "ALL PASS\n" : "SOME FAILED\n");
	sys_exit(ok ? 0 : 1);
}
