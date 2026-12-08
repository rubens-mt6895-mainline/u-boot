/*
 * Copyright (c) 2009, Google Inc.
 * All rights reserved.
 *
 * Copyright (c) 2009-2014, The Linux Foundation. All rights reserved.
 * Portions Copyright 2014 Broadcom Corporation.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *     * Redistributions of source code must retain the above copyright
 *       notice, this list of conditions and the following disclaimer.
 *     * Redistributions in binary form must reproduce the above copyright
 *       notice, this list of conditions and the following disclaimer in the
 *       documentation and/or other materials provided with the distribution.
 *     * Neither the name of The Linux Foundation nor
 *       the names of its contributors may be used to endorse or promote
 *       products derived from this software without specific prior written
 *       permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NON-INFRINGEMENT ARE DISCLAIMED.  IN NO EVENT SHALL THE COPYRIGHT OWNER OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS;
 * OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
 * WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR
 * OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF
 * ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 * NOTE:
 *   Although it is very similar, this license text is not identical
 *   to the "BSD-3-Clause", therefore, DO NOT MODIFY THIS LICENSE TEXT!
 */

#include <config.h>
#include <blk.h>
#include <image-sparse.h>
#include <log.h>
#include <malloc.h>
#include <part.h>
#include <sparse_format.h>
#include <asm/cache.h>

#include <linux/err.h>

/* Device blocks staged between two writes. A DONT_CARE always ends a run. */
struct sparse_writer {
	struct sparse_storage *info;
	lbaint_t offset;
	lbaint_t capacity;
	lbaint_t pending;
	u8 *buf;
	bool uniform;
	u32 fill;
};

static int sparse_advance(struct sparse_writer *w, lbaint_t blocks,
			  const void *buf)
{
	struct sparse_storage *info = w->info;
	lbaint_t remaining = info->size - w->offset;
	lbaint_t used;

	if (blocks > remaining)
		return -EFBIG;

	if (!blocks)
		return 0;
	if (buf)
		used = info->write(info, info->start + w->offset, blocks, buf);
	else
		used = info->reserve(info, info->start + w->offset, blocks);
	/* NAND may consume additional physical blocks for bad blocks. */
	if (IS_ERR_VALUE(used) || used < blocks || used > remaining) {
		printf("Sparse %s at block " LBAFU ": requested " LBAFU
		       ", backend returned %lld\n", buf ? "write" : "reserve",
		       info->start + w->offset, blocks, (long long)used);
		return -EIO;
	}
	w->offset += used;
	return 0;
}

static int sparse_flush(struct sparse_writer *w)
{
	int ret;

	if (!w->pending)
		return 0;

	ret = sparse_advance(w, w->pending, w->buf);
	w->pending = 0;
	return ret;
}

/* Cache a whole buffer of one FILL word across consecutive long runs. */
static void sparse_stage(struct sparse_writer *w, lbaint_t blocks,
			 const u8 *raw, u32 fill)
{
	size_t blksz = w->info->blksz;
	size_t bytes = blocks * blksz;
	u32 *dst = (u32 *)(w->buf + w->pending * blksz);

	if (!raw && w->uniform && w->fill == fill)
		return;
	if (raw) {
		memcpy(dst, raw, bytes);
	} else if (!fill) {
		memset(dst, 0, bytes);
	} else {
		for (size_t i = 0; i < bytes / sizeof(fill); i++)
			dst[i] = fill;
	}
	w->uniform = !raw && blocks == w->capacity;
	w->fill = fill;
}

static int sparse_append(struct sparse_writer *w, lbaint_t blocks,
			 const u8 *raw, u32 fill)
{
	size_t blksz = w->info->blksz;

	while (blocks) {
		lbaint_t n = min(blocks, w->capacity - w->pending);
		int ret;

		/* Whole aligned RAW batches can go directly to the device. */
		if (raw && !w->pending && n == w->capacity &&
		    (CONFIG_IS_ENABLED(SYS_DCACHE_OFF) ||
		     (IS_ALIGNED((uintptr_t)raw, ARCH_DMA_MINALIGN) &&
		      IS_ALIGNED(n * blksz, ARCH_DMA_MINALIGN)))) {
			ret = sparse_advance(w, n, raw);
		} else {
			if (!w->buf) {
				w->buf = memalign(ARCH_DMA_MINALIGN,
						  ALIGN(w->capacity * blksz,
							ARCH_DMA_MINALIGN));
				if (!w->buf) {
					if (w->capacity == 1)
						return -ENOMEM;
					w->capacity /= 2;
					continue;
				}
			}

			sparse_stage(w, n, raw, fill);
			w->pending += n;
			ret = w->pending == w->capacity ? sparse_flush(w) : 0;
		}
		if (ret)
			return ret;
		if (raw)
			raw += n * blksz;
		blocks -= n;
	}
	return 0;
}

static int sparse_decode(struct sparse_writer *w, const u8 *data, size_t length,
			 u64 *bytes_written)
{
	struct sparse_storage *info = w->info;
	sparse_header_t header;
	u32 sparse_blksz, left, chunks;
	u16 file_hdr_sz, chunk_hdr_sz;
	u32 ratio;
	int ret;

	if (length < sizeof(header))
		return -EINVAL;
	memcpy(&header, data, sizeof(header));
	file_hdr_sz = le16_to_cpu(header.file_hdr_sz);
	chunk_hdr_sz = le16_to_cpu(header.chunk_hdr_sz);
	sparse_blksz = le32_to_cpu(header.blk_sz);
	left = le32_to_cpu(header.total_blks);
	chunks = le32_to_cpu(header.total_chunks);
	if (le32_to_cpu(header.magic) != SPARSE_HEADER_MAGIC ||
	    le16_to_cpu(header.major_version) != 1 ||
	    file_hdr_sz < sizeof(header) || file_hdr_sz > length ||
	    chunk_hdr_sz < sizeof(chunk_header_t))
		return -EINVAL;
	if (!info->blksz || info->blksz % sizeof(u32) ||
	    !sparse_blksz || sparse_blksz % info->blksz)
		return -EINVAL;
	ratio = sparse_blksz / info->blksz;
	if ((u64)left * ratio > info->size ||
	    (info->size && info->size - 1 > (lbaint_t)-1 - info->start))
		return -EFBIG;

	w->capacity = max_t(lbaint_t, 1, CONFIG_IMAGE_SPARSE_FILLBUF_SIZE /
			    info->blksz);
	w->capacity = min_t(lbaint_t, w->capacity, FASTBOOT_MAX_BLK_WRITE);
	w->capacity = min_t(lbaint_t, w->capacity, (u64)left * ratio);
	data += file_hdr_sz;
	length -= file_hdr_sz;
	puts("Flashing Sparse Image\n");

	while (chunks--) {
		chunk_header_t chunk;
		u32 total, count, fill;
		lbaint_t blocks;
		const u8 *payload;
		u16 type;

		if (length < chunk_hdr_sz)
			return -EINVAL;
		memcpy(&chunk, data, sizeof(chunk));
		type = le16_to_cpu(chunk.chunk_type);
		total = le32_to_cpu(chunk.total_sz);
		count = le32_to_cpu(chunk.chunk_sz);
		debug("Sparse chunk %#x: %u blocks, %u encoded bytes\n",
		      type, count, total);
		if (total < chunk_hdr_sz || total > length || count > left)
			return -EINVAL;
		blocks = (lbaint_t)count * ratio;
		left -= count;
		payload = data + chunk_hdr_sz;

		switch (type) {
		case CHUNK_TYPE_RAW:
			if (total - chunk_hdr_sz != (u64)count * sparse_blksz)
				return -EINVAL;
			ret = sparse_append(w, blocks, payload, 0);
			break;
		case CHUNK_TYPE_FILL:
			if (total - chunk_hdr_sz != sizeof(fill))
				return -EINVAL;
			memcpy(&fill, payload, sizeof(fill));
			ret = sparse_append(w, blocks, NULL, fill);
			break;
		case CHUNK_TYPE_DONT_CARE:
			if (total != chunk_hdr_sz)
				return -EINVAL;
			ret = sparse_flush(w);
			if (!ret)
				ret = sparse_advance(w, blocks, NULL);
			break;
		case CHUNK_TYPE_CRC32:
			if (count || total - chunk_hdr_sz != sizeof(u32))
				return -EINVAL;
			ret = 0;
			break;
		default:
			return -EINVAL;
		}

		if (ret)
			return ret;
		if (type == CHUNK_TYPE_RAW || type == CHUNK_TYPE_FILL)
			*bytes_written += (u64)count * sparse_blksz;
		data += total;
		length -= total;
	}

	if (left)
		return -EINVAL;
	return sparse_flush(w);
}

int write_sparse_image(struct sparse_storage *info, const char *part_name,
		       const void *data, size_t length, char *response)
{
	struct sparse_writer writer = { .info = info };
	u64 bytes_written = 0;
	const char *error;
	int ret;

	ret = sparse_decode(&writer, data, length, &bytes_written);
	free(writer.buf);
	switch (ret) {
	case 0:
		printf("........ wrote %llu bytes to '%s'\n", bytes_written, part_name);
		return 0;
	case -ENOMEM:
		error = "Malloc failed for sparse write buffer";
		break;
	case -EFBIG:
		error = "Request would exceed partition size!";
		break;
	case -EIO:
		error = "flash write failure";
		break;
	default:
		error = "Invalid sparse image";
	}
	printf("%s: %s\n", __func__, error);
	if (info->mssg)
		info->mssg(error, response);
	return ret;
}
