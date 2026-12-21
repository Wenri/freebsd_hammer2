/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bulkfree discard for the FreeBSD HAMMER2 freemap.  Based on the
 * two-pass discard design in bzenowich/hammer2-raid6, commit 4c9d12b.
 * No RAID layout or new on-disk state is required.
 */
#ifdef _KERNEL
#include "hammer2.h"
#include "hammer2_mount.h"

#include <sys/bufobj.h>
#include <sys/bio.h>
#include <sys/rwlock.h>
#include <geom/geom.h>
#include <geom/geom_vfs.h>
#endif

#define BLOCKS_PER_SEG	(HAMMER2_SEGSIZE / HAMMER2_PBUFSIZE)

_Static_assert(BLOCKS_PER_SEG == 64, "one discard word per segment");
_Static_assert(HAMMER2_FREEMAP_BLOCK_SIZE * 4 == HAMMER2_PBUFSIZE,
    "one byte of freemap per physical buffer");

/*
 * Ignore partly free buffers.  Exactly four staged 16 KiB units, all
 * absent from the topology scan, must transition to free in this pass.
 * Extract the pairs arithmetically, independent of host byte order.
 */
uint64_t
hammer2_discard_mask(const hammer2_bmap_data_t *live,
    const hammer2_bmap_data_t *scan)
{
	uint64_t mask = 0;
	int i, j;

	for (i = 0; i < HAMMER2_BMAP_ELEMENTS; ++i) {
		hammer2_bitmap_t l = live->bitmapq[i], m = scan->bitmapq[i];

		for (j = 0; j < 8; ++j, l >>= 8, m >>= 8) {
			if ((l & 0xff) == 0xaa && (m & 0xff) == 0)
				mask |= (uint64_t)1 << (i * 8 + j);
		}
	}
	return (mask);
}

static int
discard_enabled(hammer2_dev_t *hmp, struct mount *mp)
{
	return (hammer2_discard == 1 && !hammer2_dedup_enable &&
	    !atomic_load_acq_int(&hmp->discard_unsafe) &&
	    !hmp->rdonly && !(hmp->hflags & HMNT2_EMERG) &&
	    !(mp->mnt_flag & MNT_RDONLY) &&
	    !(mp->mnt_kern_flag & MNTK_UNMOUNT));
}

/*
 * An orphan can lose its provider even while the filesystem is mounted.
 * Take a geometry snapshot under the topology lock.  For actual I/O use
 * the VFS strategy path, which pins an active request against detach.
 * Never hold the topology lock during a flush or delete.
 */
static off_t
discard_media(struct bufobj *bo, int probe)
{
	struct g_consumer *cp;
	off_t size = 0;
	int can = 0, len = sizeof(can);

	if (!g_topology_try_lock())
		return (0);
	cp = bo->bo_private;
	if (cp && cp->acw && cp->provider && !(cp->flags & G_CF_ORPHAN) &&
	    cp->provider->sectorsize != 0 &&
	    HAMMER2_PBUFSIZE % cp->provider->sectorsize == 0 &&
	    (!probe || (g_io_getattr("GEOM::candelete", cp, &len, &can) == 0 &&
	    len == sizeof(can) && can)))
		size = cp->provider->mediasize;
	g_topology_unlock();
	return (size);
}

static int
discard_io(struct bufobj *bo, off_t off, off_t len)
{
	struct buf bp;
	int error;

	bzero(&bp, sizeof(bp));
	bp.b_iocmd = len ? BIO_DELETE : BIO_FLUSH;
	bp.b_iooffset = off;
	bp.b_bcount = len;
	if (len == 0)
		bp.b_flags = B_BARRIER;
	g_vfs_strategy(bo, &bp);
	error = bufwait(&bp);
	if (error == 0 && bp.b_resid)
		error = EIO;
	return (error);
}

/*
 * The caller holds the device flush transaction across this check and
 * the copy of volsync.  The normal flush synchronizes before writing the
 * volume header.  Make that header durable too, before retiring any data
 * that a crash could otherwise bring back into the committed topology.
 */
int
hammer2_discard_prepare(hammer2_dev_t *hmp, struct mount *mp)
{
	hammer2_devvp_t *dev;
	off_t size;
	int i;

	if (!discard_enabled(hmp, mp) ||
	    (hmp->vchain.flags & HAMMER2_CHAIN_VOLUMESYNC))
		return (0);
	for (i = 0; i < hmp->nvolumes; ++i) {
		dev = hmp->volumes[i].dev;
		if (dev == NULL || !dev->open || dev->devvp == NULL)
			return (0);
		size = discard_media(&dev->devvp->v_bufobj, 0);
		if (size <= 0)
			return (0);
		if (discard_io(&dev->devvp->v_bufobj, size, 0)) {
			atomic_add_64(&hammer2_discard_errors, 1);
			return (0);
		}
	}
	return (1);
}

/*
 * A DIO with a buffer holds its lock until the last reference drops.
 * Also check for writes queued after that drop.  Never wait for a busy
 * buffer while holding the freemap leaf.  Clean cached data is harmless
 * because the allocator initializes a wholly free physical buffer.
 */
static int
discard_busy(struct bufobj *bo, hammer2_off_t offset)
{
	struct buf *bp;
	int busy = 0;

	BO_RLOCK(bo);
	bp = gbincore(bo, offset / DEV_BSIZE);
	if (bp != NULL) {
		if (BUF_LOCK(bp, LK_EXCLUSIVE | LK_NOWAIT, NULL)) {
			busy = 1;
		} else {
			busy = (bp->b_flags & B_DELWRI) ||
			    (bp->b_vflags & BV_BKGRDINPROG);
			BUF_UNLOCK(bp);
		}
	}
	BO_RUNLOCK(bo);
	return (busy);
}

/*
 * The initial reconciliation releases the leaf, so a candidate may
 * already have been reused.  Only bulkfree can free it again, and bflk
 * excludes another pass.  Recheck every unit under the same exclusive
 * leaf lock used by freemap_try_alloc() and keep it through completion
 * of the synchronous GEOM delete.  Drop the parent before device I/O.
 */
static int
discard_run(hammer2_dev_t *hmp, struct mount *mp, hammer2_volume_t *vol,
    hammer2_off_t base, unsigned int run, off_t media)
{
	struct bufobj *bo = &vol->dev->devvp->v_bufobj;
	hammer2_off_t off, len, rel;
	hammer2_key_t key, next;
	hammer2_chain_t *parent, *leaf;
	hammer2_bmap_data_t *live;
	unsigned int i, block;
	int error;

	key = H2FMZONEBASE(base);
	len = run * HAMMER2_PBUFSIZE64;
	if ((base & ~HAMMER2_SEGMASK64) < hmp->voldata.allocator_beg ||
	    base < key + HAMMER2_ZONE_SEG64 ||
	    len > HAMMER2_FREEMAP_LEVEL1_SIZE - (base - key) ||
	    base < vol->offset || len > vol->size ||
	    base - vol->offset > vol->size - len)
		return (EBUSY);
	rel = base - vol->offset;
	if (rel + len > (hammer2_off_t)media)
		return (EBUSY);

	parent = hammer2_chain_lookup_init(&hmp->fchain, 0);
	leaf = hammer2_chain_lookup(&parent, &next, key,
	    key + HAMMER2_FREEMAP_LEVEL1_MASK, &error, HAMMER2_LOOKUP_ALWAYS);
	hammer2_chain_lookup_done(parent);
	if (error || leaf == NULL || leaf->error || leaf->data == NULL ||
	    leaf->bref.type != HAMMER2_BREF_TYPE_FREEMAP_LEAF ||
	    leaf->bref.key != key ||
	    leaf->bref.keybits != HAMMER2_FREEMAP_LEVEL1_RADIX ||
	    (leaf->flags & HAMMER2_CHAIN_DELETED)) {
		hammer2_chain_lookup_done(leaf);
		return (EIO);
	}
	hammer2_mtx_assert_ex(&leaf->lock);

	error = EBUSY;
	for (i = 0; i < run; ++i) {
		off = base - key + i * HAMMER2_PBUFSIZE64;
		live = &leaf->data->bmdata[off >> HAMMER2_SEGRADIX];
		block = (off & HAMMER2_SEGMASK) >> HAMMER2_PBUFRADIX;
		if ((live->bitmapq[block / 8] >> (block % 8 * 8)) & 0xff)
			goto out;
		if (discard_busy(bo, rel + i * HAMMER2_PBUFSIZE64))
			goto out;
	}
	if (discard_enabled(hmp, mp))
		error = discard_io(bo, rel, len);
out:
	hammer2_chain_lookup_done(leaf);
	return (error);
}

/*
 * A window is aligned to freemap leaves.  Provider boundaries are also
 * leaf-aligned.  Do not coalesce through a reserve, a hole or a leaf
 * boundary.  A failed delete never reverses the filesystem's free.
 */
void
hammer2_discard_window(hammer2_dev_t *hmp, struct mount *mp,
    hammer2_off_t base, hammer2_off_t stop, const uint64_t *map)
{
	hammer2_volume_t *vol = NULL, *owner;
	off_t media = 0;
	hammer2_off_t off, index, end;
	unsigned int run, batch;
	int rate, error;

	hammer2_lk_assert_ex(&hmp->bflk);
	if ((base & HAMMER2_FREEMAP_LEVEL1_MASK) || stop <= base ||
	    stop > hmp->total_size)
		return;
	end = ((stop & ~HAMMER2_SEGMASK64) - base) >> HAMMER2_PBUFRADIX;
	for (index = 0; index < end; index += run) {
		if (map[index / BLOCKS_PER_SEG] == 0) {
			run = BLOCKS_PER_SEG - index % BLOCKS_PER_SEG;
			continue;
		}
		run = 1;
		if (!(map[index / BLOCKS_PER_SEG] &
		    ((uint64_t)1 << (index % BLOCKS_PER_SEG))))
			continue;
		if (!discard_enabled(hmp, mp) || hammer2_signal_check())
			break;
		off = base + index * HAMMER2_PBUFSIZE64;
		batch = MIN(MAX(hammer2_discard_batch, 1), 256);
		rate = hammer2_discard_rate;
		if (rate > 0 && batch > (unsigned int)rate)
			batch = rate;
		while (run < batch && index + run < end &&
		    H2FMZONEBASE(off + run * HAMMER2_PBUFSIZE64) ==
		    H2FMZONEBASE(off) &&
		    (map[(index + run) / BLOCKS_PER_SEG] &
		    ((uint64_t)1 << ((index + run) % BLOCKS_PER_SEG))))
			++run;

		owner = hammer2_get_volume(hmp, off);
		if (vol != owner) {
			vol = owner;
			media = discard_media(&vol->dev->devvp->v_bufobj, 1);
		}
		error = media > 0 ?
		    discard_run(hmp, mp, vol, off, run, media) : EBUSY;
		if (error) {
			atomic_add_64(&hammer2_discard_skipped, run);
			if (error != EBUSY) {
				atomic_add_64(&hammer2_discard_errors, 1);
				media = 0;
			}
			continue;
		}
		atomic_add_64(&hammer2_discard_blocks, run);
		atomic_add_64(&hammer2_discard_cmds, 1);
		if (rate > 0)
			pause_sbt("h2trim", SBT_1S * run / rate, 0, 0);
	}
}
