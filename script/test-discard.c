/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Exercise the kernel discard implementation with an in-memory freemap
 * and a recording GEOM provider. Run as an ordinary FreeBSD user.
 * cc -O2 -Wall -Wextra -o /tmp/test-discard script/test-discard.c
 */
#include <sys/param.h>

#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../src/sys/fs/hammer2/hammer2_disk.h"
#include "../src/sys/fs/hammer2/hammer2_mount.h"

/* Only the fields touched by hammer2_discard.c are needed. */
struct g_provider { off_t mediasize; unsigned int sectorsize; };
struct g_consumer { struct g_provider *provider; int acw, flags, can; };
struct mount { int mnt_flag, mnt_kern_flag; };
struct buf {
	off_t b_iooffset;
	int b_iocmd, b_bcount, b_resid, b_flags, b_vflags, busy;
};
struct bufobj { struct g_consumer *bo_private; int locked; };
struct vnode { struct bufobj v_bufobj; };
typedef struct { struct vnode *devvp; int open; } hammer2_devvp_t;
typedef struct {
	hammer2_devvp_t *dev;
	hammer2_off_t offset, size;
} hammer2_volume_t;
typedef struct {
	hammer2_blockref_t bref;
	hammer2_media_data_t *data;
	int lock, flags, error;
} hammer2_chain_t;
typedef struct {
	hammer2_volume_data_t voldata;
	hammer2_volume_t volumes[2];
	hammer2_chain_t fchain, vchain;
	hammer2_off_t total_size;
	int bflk, nvolumes, rdonly, hflags, discard_unsafe;
} hammer2_dev_t;

enum {
	MNT_RDONLY = 1, MNTK_UNMOUNT = 1, G_CF_ORPHAN = 1, B_DELWRI = 1,
	BV_BKGRDINPROG = 1, B_BARRIER = 2, BIO_FLUSH, BIO_DELETE,
	HAMMER2_CHAIN_VOLUMESYNC = 1,
	HAMMER2_CHAIN_DELETED = 2, HAMMER2_LOOKUP_ALWAYS = 0x800
};
#define BLOCK	HAMMER2_PBUFSIZE64
#define SEG	HAMMER2_SEGSIZE64
#define ZONE	HAMMER2_FREEMAP_LEVEL1_SIZE
#define SBT_1S	(1LL << 32)

static int hammer2_discard, hammer2_dedup_enable;
static int hammer2_discard_batch, hammer2_discard_rate;
static uint64_t hammer2_discard_blocks, hammer2_discard_cmds;
static uint64_t hammer2_discard_errors, hammer2_discard_skipped;

static struct mount mnt;
static hammer2_dev_t device;
static hammer2_chain_t leaf;
static hammer2_media_data_t data;
static struct g_consumer consumers[2];
static struct g_provider provider;
static struct buf cached;
static uint64_t map[2 * HAMMER2_FREEMAP_COUNT];
static int flush_error, delete_error, stop_after, disable_at_lookup;
static int calls, flushes, short_delete, topology_busy, topology_locked;
static struct buf *pending;
static int64_t delay;
static struct request { int volume; off_t off, len; } requests[8];

#define atomic_load_acq_int(p)		(*(p))
#define atomic_add_64(p, n)		(*(p) += (n))
#define hammer2_lk_assert_ex(p)		assert(*(p))
#define hammer2_mtx_assert_ex(p)	assert(*(p))
#define hammer2_signal_check()		(calls == stop_after)
#define BO_RLOCK(bo)			((bo)->locked++)
#define BO_RUNLOCK(bo)			((bo)->locked--)
#define BUF_LOCK(bp, flags, arg)	((bp)->busy)
#define BUF_UNLOCK(bp)			((void)(bp))
#define pause_sbt(name, t, p, f)	do { \
	assert(!leaf.lock); \
	delay += (t); \
} while (0)

static struct buf *
gbincore(struct bufobj *bo, off_t sector)
{
	assert(bo->locked == 1 && leaf.lock);
	return (sector == 2 * SEG / DEV_BSIZE ? &cached : NULL);
}

static hammer2_volume_t *
hammer2_get_volume(hammer2_dev_t *hmp, hammer2_off_t off)
{
	assert(off < hmp->total_size);
	return (&hmp->volumes[off / ZONE]);
}

static hammer2_chain_t *
hammer2_chain_lookup_init(hammer2_chain_t *parent, int flags)
{
	assert(!parent->lock && flags == 0);
	parent->lock = 1;
	return (parent);
}

static hammer2_chain_t *
hammer2_chain_lookup(hammer2_chain_t **parent, hammer2_key_t *next,
    hammer2_key_t lo, hammer2_key_t hi, int *error, int flags)
{
	assert((*parent)->lock && !leaf.lock && flags == HAMMER2_LOOKUP_ALWAYS);
	assert(H2FMZONEBASE(lo) == lo && hi == lo + ZONE - 1);
	*next = hi + 1;
	*error = 0;
	leaf.bref.key = lo;
	leaf.lock = 1;
	if (disable_at_lookup)
		hammer2_discard = 0;
	return (&leaf);
}

static void
hammer2_chain_lookup_done(hammer2_chain_t *chain)
{
	assert(chain->lock);
	chain->lock = 0;
}

static int
g_topology_try_lock(void)
{
	assert(!topology_locked);
	topology_locked = !topology_busy;
	return (topology_locked);
}

static void
g_topology_unlock(void)
{
	assert(topology_locked);
	topology_locked = 0;
}

static int
g_io_getattr(const char *attr, struct g_consumer *cp, int *len, int *can)
{
	assert(topology_locked);
	assert(!strcmp(attr, "GEOM::candelete") && *len == sizeof(*can));
	*can = cp->can;
	return (0);
}

static void
g_vfs_strategy(struct bufobj *bo, struct buf *bp)
{
	struct g_consumer *cp = bo->bo_private;
	off_t off = bp->b_iooffset, len = bp->b_bcount;

	assert(!pending && !topology_locked && !bo->locked && cp->acw);
	pending = bp;
	if (bp->b_iocmd == BIO_FLUSH) {
		assert(bp->b_flags & B_BARRIER);
		assert(!leaf.lock && off == cp->provider->mediasize && !len);
		++flushes;
		return;
	}
	assert(bp->b_iocmd == BIO_DELETE && cp->can);
	assert(leaf.lock && !device.fchain.lock);
	assert(off >= (off_t)SEG && len > 0);
	assert(off + len <= cp->provider->mediasize);
	assert((off | len) % BLOCK == 0 && calls < (int)nitems(requests));
	requests[calls++] = (struct request){cp - consumers, off, len};
}

static int
bufwait(struct buf *bp)
{
	assert(bp == pending && !topology_locked);
	pending = NULL;
	if (bp->b_iocmd == BIO_FLUSH)
		return (flush_error);
	assert(leaf.lock && !device.fchain.lock);
	bp->b_resid = short_delete ? DEV_BSIZE : 0;
	return (delete_error);
}

#include "../src/sys/fs/hammer2/hammer2_discard.c"

/* Exercise every pair of four-slot patterns, including the high bit. */
static void
test_mask(void)
{
	hammer2_bmap_data_t live = {0}, scan = {0};
	unsigned int i, shift;
	uint64_t l, s, expected;

	for (i = 0; i < 64; ++i) {
		shift = (i % 8) * 8;
		for (l = 0; l <= 255; ++l) {
			live.bitmapq[i / 8] = l << shift;
			for (s = 0; s <= 255; ++s) {
				scan.bitmapq[i / 8] = s << shift;
				expected = l == 0xaa && s == 0 ? 1ULL << i : 0;
				assert(hammer2_discard_mask(&live, &scan) ==
				    expected);
			}
		}
		live.bitmapq[i / 8] = scan.bitmapq[i / 8] = 0;
	}
	memset(live.bitmapq, 0xaa, sizeof(live.bitmapq));
	assert(hammer2_discard_mask(&live, &scan) == UINT64_MAX);
}

static void
reset(void)
{
	static struct vnode nodes[2];
	static hammer2_devvp_t devs[2];

	hammer2_discard = 1;
	hammer2_discard_batch = 256;
	hammer2_discard_rate = hammer2_dedup_enable = 0;
	hammer2_discard_blocks = hammer2_discard_cmds = 0;
	hammer2_discard_errors = hammer2_discard_skipped = 0;
	flush_error = delete_error = calls = flushes = 0;
	disable_at_lookup = short_delete = topology_busy = 0;
	stop_after = -1;
	delay = 0;
	mnt = (struct mount){0};
	cached = (struct buf){0};
	memset(map, 0, sizeof(map));
	memset(&data, 0, sizeof(data));
	memset(&device, 0, sizeof(device));
	device.bflk = 1;
	device.nvolumes = 2;
	device.total_size = 2 * ZONE;
	device.voldata.allocator_beg = 2 * SEG;
	provider = (struct g_provider){ZONE, 4096};
	for (int i = 0; i < 2; ++i) {
		consumers[i] = (struct g_consumer){&provider, 1, 0, 1};
		nodes[i].v_bufobj = (struct bufobj){&consumers[i], 0};
		devs[i] = (hammer2_devvp_t){&nodes[i], 1};
		device.volumes[i] = (hammer2_volume_t){&devs[i], i * ZONE, ZONE};
	}
	leaf = (hammer2_chain_t){.data = &data};
	leaf.bref.type = HAMMER2_BREF_TYPE_FREEMAP_LEAF;
	leaf.bref.keybits = HAMMER2_FREEMAP_LEVEL1_RADIX;
}

static void
window(hammer2_off_t base, hammer2_off_t stop)
{
	hammer2_discard_window(&device, &mnt, base, stop, map);
	assert(!topology_locked && pending == NULL);
	assert(!leaf.lock && !device.fchain.lock);
	assert(!device.volumes[0].dev->devvp->v_bufobj.locked);
	assert(!device.volumes[1].dev->devvp->v_bufobj.locked);
}

static void
check_inhibit(int *field, int value)
{
	int saved = *field;

	*field = value;
	assert(!hammer2_discard_prepare(&device, &mnt));
	assert(!topology_locked && pending == NULL);
	*field = saved;
}

static void
test_prepare(void)
{
	reset();
	assert(hammer2_discard_prepare(&device, &mnt) && flushes == 2);
	check_inhibit(&hammer2_discard, 0);
	check_inhibit(&hammer2_dedup_enable, 1);
	check_inhibit(&device.discard_unsafe, 1);
	check_inhibit(&device.rdonly, 1);
	check_inhibit(&mnt.mnt_flag, MNT_RDONLY);
	check_inhibit(&mnt.mnt_kern_flag, MNTK_UNMOUNT);
	check_inhibit(&device.hflags, HMNT2_EMERG);
	check_inhibit(&device.vchain.flags, HAMMER2_CHAIN_VOLUMESYNC);
	check_inhibit(&device.volumes[0].dev->open, 0);
	check_inhibit(&consumers[0].flags, G_CF_ORPHAN);
	check_inhibit(&consumers[0].acw, 0);
	check_inhibit(&topology_busy, 1);
	assert(flushes == 2);
	check_inhibit(&flush_error, EIO);
	assert(hammer2_discard_errors == 1);
}

static void
test_ranges(void)
{
	reset();
	map[0] = map[1] = 1;		/* reserved and before allocator_beg */
	map[HAMMER2_FREEMAP_COUNT - 1] = 1ULL << 63;
	map[HAMMER2_FREEMAP_COUNT] = 1;	/* second volume's reserve */
	map[HAMMER2_FREEMAP_COUNT + 1] = 1;
	window(BLOCK, ZONE);
	window(0, device.total_size + BLOCK);
	assert(calls == 0);
	window(0, device.total_size);
	assert(calls == 2 && hammer2_discard_skipped == 3);
	assert(requests[0].volume == 0 && requests[0].off == ZONE - BLOCK);
	assert(requests[1].volume == 1 && requests[1].off == SEG);

	/* Nonzero window base, a run crossing a segment, a gap and a cutoff. */
	reset();
	hammer2_discard_batch = 3;
	map[1] = 3ULL << 62;
	map[2] = 0x27;
	map[3] = 1;
	window(ZONE, ZONE + 3 * SEG);
	assert(calls == 3 && hammer2_discard_cmds == 3);
	assert(hammer2_discard_blocks == 6);
	assert(requests[0].off == 2 * SEG - 2 * BLOCK &&
	    requests[0].len == 3 * BLOCK);
	assert(requests[1].off == 2 * SEG + BLOCK &&
	    requests[1].len == 2 * BLOCK);
	assert(requests[2].off == 2 * SEG + 5 * BLOCK && requests[2].len == BLOCK);
}

static void
test_recheck(void)
{
	reset();
	map[2] = 0x17;	/* blocks 0..2 and 4 */
	/* One newly allocated 16 KiB slot invalidates the first run. */
	data.bmdata[2].bitmapq[0] = 3ULL << 14;
	window(0, ZONE);
	assert(calls == 1 && requests[0].off == 2 * SEG + 4 * BLOCK);
	assert(hammer2_discard_skipped == 3 && hammer2_discard_errors == 0);

	reset();
	map[2] = 1;
	cached.busy = 1;
	window(0, ZONE);
	cached = (struct buf){.b_flags = B_DELWRI};
	window(0, ZONE);
	cached = (struct buf){.b_vflags = BV_BKGRDINPROG};
	window(0, ZONE);
	assert(calls == 0 && hammer2_discard_skipped == 3);
	cached = (struct buf){0};
	window(0, ZONE);
	assert(calls == 1);

	/* Turning the switch off during lookup must cancel even this run. */
	disable_at_lookup = 1;
	window(0, ZONE);
	assert(!hammer2_discard && calls == 1);
}

static void
test_failures(void)
{
	reset();
	map[2] = 5;
	topology_busy = 1;
	window(0, ZONE);
	topology_busy = 0;
	consumers[0].provider = NULL;
	window(0, ZONE);
	consumers[0].provider = &provider;
	consumers[0].can = 0;
	window(0, ZONE);
	consumers[0].can = 1;
	provider.sectorsize = 0;
	window(0, ZONE);
	provider.sectorsize = 512;
	provider.mediasize = 2 * SEG;
	window(0, ZONE);
	assert(calls == 0 && hammer2_discard_skipped == 10);
	provider.mediasize = ZONE;
	leaf.error = EIO;
	window(0, ZONE);
	assert(calls == 0 && hammer2_discard_errors == 1);

	/* A detached provider or short completion stops further deletes. */
	for (int i = 0; i < 2; ++i) {
		reset();
		map[2] = 0x17;
		delete_error = i ? ENXIO : 0;
		short_delete = !i;
		window(0, ZONE);
		assert(calls == 1 && hammer2_discard_errors == 1);
		assert(!hammer2_discard_cmds && !hammer2_discard_blocks);
		assert(hammer2_discard_skipped == 4);
	}

	reset();
	map[2] = UINT64_MAX;
	hammer2_discard_rate = 2;
	stop_after = 1;
	window(0, ZONE);
	assert(calls == 1 && hammer2_discard_blocks == 2 && delay == SBT_1S);
}

int
main(void)
{
	test_mask();
	test_prepare();
	test_ranges();
	test_recheck();
	test_failures();
	assert(!topology_locked && pending == NULL);
	puts("discard tests passed");
	return (0);
}
