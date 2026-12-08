// SPDX-License-Identifier: GPL-2.0+
/*
 * Consume a small regular file without creating a journal transaction.
 * Only the first data sector is written. Check the metadata used to locate
 * it first, and accept only one-block directories and initialized extents.
 */
#include <blk.h>
#include <memalign.h>
#include <linux/log2.h>
#include <asm/unaligned.h>
#include <u-boot/crc.h>
#include "ext4_common.h"

/* Byte offsets of checksum fields beyond U-Boot's ext2 structures. */
#define SB_CSUM_SEED	0x270
#define SB_CHECKSUM	0x3fc
#define INODE_CSUM_LO	0x7c
#define INODE_EXTRA	0x80
#define INODE_CSUM_HI	0x82
#define DIR_TAIL_SIZE	12

struct flag_fs {
	u32 table[256];
	u32 seed;
	bool csum;
	unsigned int blksz;
	u8 *buf;
};

static u32 checksum(struct flag_fs *ctx, u32 seed, const void *buf, size_t len)
{
	return crc32c_cal(seed, buf, len, ctx->table);
}

static int flag_super(struct flag_fs *ctx)
{
	ALLOC_CACHE_ALIGN_BUFFER(u8, raw, SUPERBLOCK_SIZE);
	struct ext2_sblock *sb = (void *)raw;
	struct ext_filesystem *fs = get_fs();
	const u32 allowed = (EXT4_FEATURE_INCOMPAT_SUPP & ~EXT4_FEATURE_INCOMPAT_RECOVER) |
			    EXT4_FEATURE_INCOMPAT_CSUM_SEED;
	u32 incompat, ro, shift;

	if (!ext4_read_superblock((char *)raw))
		return -EIO;
	incompat = le32_to_cpu(sb->feature_incompat);
	ro = le32_to_cpu(sb->feature_ro_compat);
	shift = le32_to_cpu(sb->log2_block_size);
	if (le16_to_cpu(sb->magic) != EXT2_MAGIC ||
	    le16_to_cpu(sb->fs_state) != 1 || sb->last_orphan ||
	    (incompat & ~allowed) ||
	    ro & ~(EXT4_FEATURE_RO_COMPAT_SUPP | EXT4_FEATURE_RO_COMPAT_METADATA_CSUM) ||
	    shift > 6 || sb->total_blocks_high || !sb->inodes_per_group ||
	    fs->inodesz < 128 || (fs->gdsize != 32 && fs->gdsize != 64))
		return -EOPNOTSUPP;

	ctx->blksz = 1024U << shift;
	if (ctx->blksz < fs->dev_desc->blksz || fs->inodesz > ctx->blksz ||
	    !is_power_of_2(fs->inodesz) ||
	    le32_to_cpu(sb->total_blocks) > fs->total_sect /
				(ctx->blksz / fs->dev_desc->blksz))
		return -EINVAL;

	ctx->csum = ro & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM;
	if ((incompat & EXT4_FEATURE_INCOMPAT_CSUM_SEED) && !ctx->csum)
		return -EINVAL;
	if (ctx->csum) {
		crc32c_init(ctx->table, 0x82f63b78);
		if (sb->checksum_type != 1 ||
		    checksum(ctx, ~0U, raw, SB_CHECKSUM) != get_unaligned_le32(raw + SB_CHECKSUM))
			return -EBADMSG;
		ctx->seed = incompat & EXT4_FEATURE_INCOMPAT_CSUM_SEED ?
			get_unaligned_le32(raw + SB_CSUM_SEED) :
			checksum(ctx, ~0U, sb->unique_id, sizeof(sb->unique_id));
	}
	return 0;
}

/* Check the inode table address before following it. */
static int flag_group(struct flag_fs *ctx, u32 ino)
{
	struct ext2_block_group gd;
	u32 group = (ino - 1) / le32_to_cpu(ext4fs_root->sblock.inodes_per_group);
	__le32 disk_group = cpu_to_le32(group);
	u16 stored;
	u32 crc;

	if (!ext4fs_blockgroup(ext4fs_root, group, &gd))
		return -EIO;
	stored = le16_to_cpu(gd.bg_checksum);
	gd.bg_checksum = 0;
	crc = checksum(ctx, ctx->seed, &disk_group, sizeof(disk_group));
	crc = checksum(ctx, crc, &gd, get_fs()->gdsize);
	return (u16)crc == stored ? 0 : -EBADMSG;
}

/* The inode checksum also covers the extent that points to the data block. */
static int flag_inode(struct flag_fs *ctx, u32 ino, bool dir,
		      lbaint_t *sector, u32 *size, u32 *seed)
{
	struct ext_filesystem *fs = get_fs();
	struct ext2_inode *inode = (void *)ctx->buf;
	struct ext4_extent_header *eh = (void *)&inode->b;
	struct ext4_extent *ex = (void *)(eh + 1);
	__le32 disk_ino = cpu_to_le32(ino);
	u32 block;

	if (!ino || ino > INT_MAX || ino > le32_to_cpu(ext4fs_root->sblock.total_inodes))
		return -EINVAL;
	if (ctx->csum) {
		int ret = flag_group(ctx, ino);

		if (ret)
			return ret;
	}
	if (!ext4fs_read_inode_bytes(ext4fs_root, ino, inode, fs->inodesz))
		return -EIO;
	if (ctx->csum) {
		u32 saved = get_unaligned_le16(ctx->buf + INODE_CSUM_LO);
		bool high = fs->inodesz > 128 &&
			    get_unaligned_le16(ctx->buf + INODE_EXTRA) >= 4;
		u32 crc;

		*seed = checksum(ctx, ctx->seed, &disk_ino, sizeof(disk_ino));
		*seed = checksum(ctx, *seed, &inode->version, sizeof(inode->version));
		put_unaligned_le16(0, ctx->buf + INODE_CSUM_LO);
		if (high) {
			saved |= (u32)get_unaligned_le16(ctx->buf + INODE_CSUM_HI) << 16;
			put_unaligned_le16(0, ctx->buf + INODE_CSUM_HI);
		}
		crc = checksum(ctx, *seed, inode, fs->inodesz);
		if (saved != (high ? crc : (u16)crc))
			return -EBADMSG;
	}

	*size = le32_to_cpu(inode->size);
	if ((le16_to_cpu(inode->mode) & FILETYPE_INO_MASK) !=
	    (dir ? FILETYPE_INO_DIRECTORY : FILETYPE_INO_REG) ||
	    inode->size_high || le32_to_cpu(inode->flags) != EXT4_EXTENTS_FL ||
	    (dir ? *size != ctx->blksz : (*size != 1 && *size != 2)) ||
	    (!dir && le16_to_cpu(inode->nlinks) != 1) ||
	    le16_to_cpu(eh->eh_magic) != EXT4_EXT_MAGIC || eh->eh_depth ||
	    le16_to_cpu(eh->eh_entries) != 1 || ex->ee_block || ex->ee_start_hi ||
	    le16_to_cpu(ex->ee_len) != 1)
		return -EOPNOTSUPP;
	block = le32_to_cpu(ex->ee_start_lo);
	if (!block || block >= le32_to_cpu(ext4fs_root->sblock.total_blocks))
		return -EINVAL;
	*sector = (lbaint_t)block * (ctx->blksz / fs->dev_desc->blksz);
	return 0;
}

/* Resolve directly from the checked leaf block. Never follow a symlink. */
static int flag_lookup(struct flag_fs *ctx, u32 seed, const char *name,
		       size_t len, u32 *ino)
{
	unsigned int end = ctx->blksz, pos = 0;

	if (ctx->csum) {
		end -= DIR_TAIL_SIZE;
		if (get_unaligned_le32(ctx->buf + end) ||
		    get_unaligned_le32(ctx->buf + end + 4) != 0xde00000c ||
		    checksum(ctx, seed, ctx->buf, end) != get_unaligned_le32(ctx->buf + end + 8))
			return -EBADMSG;
	}
	while (end - pos >= sizeof(struct ext2_dirent)) {
		const struct ext2_dirent *entry = (void *)(ctx->buf + pos);
		u16 step = le16_to_cpu(entry->direntlen);

		if (step > end - pos || step % 4 || step < sizeof(*entry) + entry->namelen)
			return -EINVAL;
		if (entry->inode && entry->namelen == len && !memcmp(entry + 1, name, len)) {
			*ino = le32_to_cpu(entry->inode);
			return 0;
		}
		pos += step;
	}
	return -ENOENT;
}

int ext4fs_consume_flag(const char *path)
{
	struct blk_desc *dev = get_fs()->dev_desc;
	struct flag_fs ctx = {};
	u32 ino = EXT2_ROOT_INO, size, seed = 0;
	lbaint_t sector;
	const char *slash;
	int ret;

	if (*path++ != '/' || !*path)
		return -EINVAL;
	ret = flag_super(&ctx);
	if (ret)
		return ret;
	ctx.buf = memalign(ARCH_DMA_MINALIGN, ctx.blksz);
	if (!ctx.buf)
		return -ENOMEM;
	do {
		slash = strchr(path, '/');
		ret = flag_inode(&ctx, ino, true, &sector, &size, &seed);
		if (ret)
			goto out;
		if (!ext4fs_devread(sector, 0, size, (char *)ctx.buf)) {
			ret = -EIO;
			goto out;
		}
		ret = flag_lookup(&ctx, seed, path, slash ? slash - path : strlen(path), &ino);
		if (ret)
			goto out;
		if (slash)
			path = slash + 1;
	} while (slash);

	ret = flag_inode(&ctx, ino, false, &sector, &size, &seed);
	if (ret)
		goto out;
	if (!ext4fs_devread(sector, 0, dev->blksz, (char *)ctx.buf)) {
		ret = -EIO;
		goto out;
	}
	if (ctx.buf[0] != '1' || (size == 2 && ctx.buf[1] != '\n')) {
		ret = -ENODATA;
		goto out;
	}
	if (sector >= dev->lba || part_offset >= dev->lba - sector) {
		ret = -EINVAL;
		goto out;
	}
	ctx.buf[0] = '0';
	ret = blk_dwrite(dev, part_offset + sector, 1, ctx.buf) == 1 ? 0 : -EIO;
out:
	free(ctx.buf);
	return ret;
}
