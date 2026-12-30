// SPDX-License-Identifier: GPL-2.0
/*
 * Software Bayer (RAW10 packed) -> YUV conversion for the MTK CAMSV
 * driver.  The sensor delivers RAW10 Bayer, CAMSV stores it packed as
 * pRAA in per-buffer DMA staging memory and a small pool of unbound
 * workers converts horizontal slices of the frame in parallel to the
 * requested YUV format.
 */

#include <linux/completion.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/minmax.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/videodev2.h>
#include <linux/workqueue.h>
#include <media/videobuf2-core.h>
#include <media/videobuf2-v4l2.h>

#include "mtk_camsv.h"

static inline u32 avg2_val(u32 a, u32 b)
{
	return (a + b + 1) >> 1;
}

static inline u32 avg4_val(u32 a, u32 b, u32 c, u32 d)
{
	return (a + b + c + d + 2) >> 2;
}

/* Decode RAW10 packed LSB-first (pRAA): 4 pixels in 5 bytes per row. */
static void decode_raw10_row(const u8 *src, u32 width, u16 *dst)
{
	const u8 *p = src;
	u32 x = 0;

	for (; x + 4 <= width; x += 4, p += 5) {
		u32 b0 = p[0], b1 = p[1], b2 = p[2], b3 = p[3], b4 = p[4];
		u64 v = (u64)b0 | ((u64)b1 << 8) | ((u64)b2 << 16) |
			((u64)b3 << 24) | ((u64)b4 << 32);

		dst[x] = v & 0x3ff;
		dst[x + 1] = (v >> 10) & 0x3ff;
		dst[x + 2] = (v >> 20) & 0x3ff;
		dst[x + 3] = (v >> 30) & 0x3ff;
	}

	if (x < width) {
		u32 bitbuf = 0;
		int bits = 0;

		while (x < width) {
			while (bits < 10) {
				bitbuf |= ((u32)*p++) << bits;
				bits += 8;
			}
			dst[x++] = bitbuf & 0x3ff;
			bitbuf >>= 10;
			bits -= 10;
		}
	}
}

/*
 * pat[y&1][x&1]: 0 = R, 1 = G, 2 = B.
 */
static bool bayer_pattern_from_code(u32 code, u8 pat[2][2])
{
	switch (code) {
	case MEDIA_BUS_FMT_SRGGB10_1X10:
		pat[0][0] = 0; pat[0][1] = 1;
		pat[1][0] = 1; pat[1][1] = 2;
		return true;
	case MEDIA_BUS_FMT_SGRBG10_1X10:
		pat[0][0] = 1; pat[0][1] = 0;
		pat[1][0] = 2; pat[1][1] = 1;
		return true;
	case MEDIA_BUS_FMT_SGBRG10_1X10:
		pat[0][0] = 1; pat[0][1] = 2;
		pat[1][0] = 0; pat[1][1] = 1;
		return true;
	case MEDIA_BUS_FMT_SBGGR10_1X10:
		pat[0][0] = 2; pat[0][1] = 1;
		pat[1][0] = 1; pat[1][1] = 0;
		return true;
	default:
		return false;
	}
}

static inline void rgb10_to_ycbcr8(u32 r10, u32 g10, u32 b10,
				   u8 *y, u8 *cb, u8 *cr)
{
	int r = (r10 + 2) >> 2;
	int g = (g10 + 2) >> 2;
	int b = (b10 + 2) >> 2;
	int yy = (77 * r + 150 * g + 29 * b + 128) >> 8;
	int uu = (-43 * r - 85 * g + 128 * b + 128) >> 8;
	int vv = (128 * r - 107 * g - 21 * b + 128) >> 8;

	if (yy < 0)
		yy = 0;
	else if (yy > 255)
		yy = 255;
	uu += 128;
	if (uu < 0)
		uu = 0;
	else if (uu > 255)
		uu = 255;
	vv += 128;
	if (vv < 0)
		vv = 0;
	else if (vv > 255)
		vv = 255;

	*y = (u8)yy;
	*cb = (u8)uu;
	*cr = (u8)vv;
}

/* Decode one RAW10 row into a row buffer padded with 1 mirrored pixel/side.
 * Pixel x is stored at index x + 1. */
static void decode_padded_row(const struct mtk_cam_dev *cam, const u8 *raw,
			      u32 y, u32 w, u16 *dst)
{
	decode_raw10_row(raw + (size_t)y * cam->capture_bpl, w, dst + 1);
	dst[0] = dst[2];
	dst[w + 1] = dst[w - 1];
}

static void convert_row_pixels(const struct mtk_cam_dev *cam,
			       const u16 *pr, const u16 *cr, const u16 *nr,
			       u8 pat[2][2], u32 w, u32 y,
			       u8 *yline, u8 *uline, u8 *vline)
{
	u32 x;

	if (cam->yuv_bayer_code == MEDIA_BUS_FMT_SRGGB10_1X10) {
		/* Fast path for the GC02M1 RGGB pattern. */
		if (!(y & 1)) {
			for (x = 0; x + 1 < w; x += 2) {
				u32 i = x + 1;
				u32 r = cr[i];
				u32 g = avg4_val(cr[i - 1], cr[i + 1],
						 pr[i], nr[i]);
				u32 b = avg4_val(pr[i - 1], pr[i + 1],
						 nr[i - 1], nr[i + 1]);

				rgb10_to_ycbcr8(r, g, b, &yline[x],
						&uline[x], &vline[x]);
				g = cr[i + 1];
				r = avg2_val(cr[i], cr[i + 2]);
				b = avg2_val(pr[i + 1], nr[i + 1]);
				rgb10_to_ycbcr8(r, g, b, &yline[x + 1],
						&uline[x + 1], &vline[x + 1]);
			}
		} else {
			for (x = 0; x + 1 < w; x += 2) {
				u32 i = x + 1;
				u32 g = cr[i];
				u32 b = avg2_val(cr[i - 1], cr[i + 1]);
				u32 r = avg2_val(pr[i], nr[i]);

				rgb10_to_ycbcr8(r, g, b, &yline[x],
						&uline[x], &vline[x]);
				b = cr[i + 1];
				g = avg4_val(cr[i], cr[i + 2],
					     pr[i + 1], nr[i + 1]);
				r = avg4_val(pr[i], pr[i + 2],
					     nr[i], nr[i + 2]);
				rgb10_to_ycbcr8(r, g, b, &yline[x + 1],
						&uline[x + 1], &vline[x + 1]);
			}
		}
		if (x < w) {
			u32 i = x + 1;
			u32 c = pat[y & 1][x & 1];
			u32 r, g, b;

			if (c == 0) {
				r = cr[i];
				g = avg4_val(cr[i - 1], cr[i + 1],
					     pr[i], nr[i]);
				b = avg4_val(pr[i - 1], pr[i + 1],
					     nr[i - 1], nr[i + 1]);
			} else if (c == 2) {
				b = cr[i];
				g = avg4_val(cr[i - 1], cr[i + 1],
					     pr[i], nr[i]);
				r = avg4_val(pr[i - 1], pr[i + 1],
					     nr[i - 1], nr[i + 1]);
			} else {
				g = cr[i];
				if (pat[y & 1][(x + 1) & 1] == 0) {
					r = avg2_val(cr[i - 1], cr[i + 1]);
					b = avg2_val(pr[i], nr[i]);
				} else {
					b = avg2_val(cr[i - 1], cr[i + 1]);
					r = avg2_val(pr[i], nr[i]);
				}
			}
			rgb10_to_ycbcr8(r, g, b, &yline[x], &uline[x],
					&vline[x]);
		}
		return;
	}

	for (x = 0; x < w; x++) {
		u32 i = x + 1;
		u32 c = pat[y & 1][x & 1];
		u32 r, g, b;

		if (c == 0) {
			r = cr[i];
			g = avg4_val(cr[i - 1], cr[i + 1], pr[i], nr[i]);
			b = avg4_val(pr[i - 1], pr[i + 1],
				     nr[i - 1], nr[i + 1]);
		} else if (c == 2) {
			b = cr[i];
			g = avg4_val(cr[i - 1], cr[i + 1], pr[i], nr[i]);
			r = avg4_val(pr[i - 1], pr[i + 1],
				     nr[i - 1], nr[i + 1]);
		} else {
			g = cr[i];
			if (pat[y & 1][(x + 1) & 1] == 0) {
				r = avg2_val(cr[i - 1], cr[i + 1]);
				b = avg2_val(pr[i], nr[i]);
			} else {
				b = avg2_val(cr[i - 1], cr[i + 1]);
				r = avg2_val(pr[i], nr[i]);
			}
		}
		rgb10_to_ycbcr8(r, g, b, &yline[x], &uline[x], &vline[x]);
	}
}

static int pack_row(u32 fourcc, u8 *p0, u8 *p1, u8 *p2,
		    const u8 *yline, const u8 *uline, const u8 *vline,
		    u32 w, u32 h, u32 bpl, u32 y)
{
	u32 x;

	switch (fourcc) {
	case V4L2_PIX_FMT_YUYV:
	case V4L2_PIX_FMT_YVYU:
	case V4L2_PIX_FMT_UYVY:
	case V4L2_PIX_FMT_VYUY: {
		u8 *d = p0 + (size_t)y * bpl;

		for (x = 0; x < w; x += 2) {
			u32 x1 = (x + 1 < w) ? x + 1 : x;
			u8 u = (uline[x] + uline[x1] + 1) >> 1;
			u8 v = (vline[x] + vline[x1] + 1) >> 1;

			if (fourcc == V4L2_PIX_FMT_YUYV) {
				d[0] = yline[x]; d[1] = u;
				d[2] = yline[x1]; d[3] = v;
			} else if (fourcc == V4L2_PIX_FMT_YVYU) {
				d[0] = yline[x]; d[1] = v;
				d[2] = yline[x1]; d[3] = u;
			} else if (fourcc == V4L2_PIX_FMT_UYVY) {
				d[0] = u; d[1] = yline[x];
				d[2] = v; d[3] = yline[x1];
			} else {
				d[0] = v; d[1] = yline[x];
				d[2] = u; d[3] = yline[x1];
			}
			d += 4;
		}
		break;
	}
	case V4L2_PIX_FMT_YUV24: {
		u8 *d = p0 + (size_t)y * bpl;

		for (x = 0; x < w; x++) {
			d[3 * x] = yline[x];
			d[3 * x + 1] = uline[x];
			d[3 * x + 2] = vline[x];
		}
		break;
	}
	case V4L2_PIX_FMT_NV24:
	case V4L2_PIX_FMT_NV42: {
		u8 *luma = p0 + (size_t)y * bpl;
		u8 *chroma = p0 + (size_t)bpl * h + (size_t)y * bpl * 2;

		memcpy(luma, yline, w);
		for (x = 0; x < w; x++) {
			if (fourcc == V4L2_PIX_FMT_NV24) {
				chroma[2 * x] = uline[x];
				chroma[2 * x + 1] = vline[x];
			} else {
				chroma[2 * x] = vline[x];
				chroma[2 * x + 1] = uline[x];
			}
		}
		break;
	}
	case V4L2_PIX_FMT_YUV444M:
	case V4L2_PIX_FMT_YVU444M: {
		u8 *d0 = p0 + (size_t)y * bpl;
		u8 *d1 = p1 + (size_t)y * bpl;
		u8 *d2 = p2 + (size_t)y * bpl;

		memcpy(d0, yline, w);
		if (fourcc == V4L2_PIX_FMT_YUV444M) {
			memcpy(d1, uline, w);
			memcpy(d2, vline, w);
		} else {
			memcpy(d1, vline, w);
			memcpy(d2, uline, w);
		}
		break;
	}
	default:
		return -EINVAL;
	}
	return 0;
}

static int convert_rows(struct mtk_camsv_yuv_chunk *chunk,
			u8 pat[2][2], u8 *p0, u8 *p1, u8 *p2)
{
	struct mtk_cam_dev *cam = chunk->cam;
	struct mtk_cam_dev_buffer *buf = chunk->buf;
	const u32 w = cam->yuv_width;
	const u32 h = cam->yuv_height;
	const u32 bpl = cam->yuv_bpl;
	const u32 fourcc = cam->yuv_fourcc;
	const u32 stride = w + 2;
	const u8 *raw = buf->raw_vaddr;
	u16 *ring[3] = { chunk->rows, chunk->rows + stride,
			 chunk->rows + 2 * stride };
	u8 *yline = chunk->lines;
	u8 *uline = chunk->lines + w;
	u8 *vline = chunk->lines + 2 * w;
	u32 y;

	/* Invalidate only the Bayer rows this slice needs on this CPU. */
	{
		u32 first = chunk->y_start ? chunk->y_start - 1 : 0;
		u32 last = chunk->y_end < h ? chunk->y_end : h - 1;
		size_t off = (size_t)first * cam->capture_bpl & ~63UL;
		size_t end = (size_t)(last + 1) * cam->capture_bpl;

		end = (end + 63) & ~63UL;
		if (end > buf->raw_size)
			end = buf->raw_size;
		if (end > off)
			dma_sync_single_for_cpu(cam->dev,
						buf->raw_daddr + off,
						end - off, DMA_FROM_DEVICE);
	}

	decode_padded_row(cam, raw, chunk->y_start, w,
			  ring[chunk->y_start % 3]);
	if (chunk->y_start > 0)
		decode_padded_row(cam, raw, chunk->y_start - 1, w,
				  ring[(chunk->y_start - 1) % 3]);

	for (y = chunk->y_start; y < chunk->y_end; y++) {
		const u16 *cr, *pr, *nr;
		int ret;

		if (y + 1 < h)
			decode_padded_row(cam, raw, y + 1, w,
					  ring[(y + 1) % 3]);

		cr = ring[y % 3];
		if (y == 0) {
			pr = h > 1 ? ring[1 % 3] : cr;
			nr = h > 1 ? ring[1 % 3] : cr;
		} else {
			pr = ring[(y - 1) % 3];
			nr = (y + 1 < h) ? ring[(y + 1) % 3] : pr;
		}

		convert_row_pixels(cam, pr, cr, nr, pat, w, y,
				   yline, uline, vline);
		ret = pack_row(fourcc, p0, p1, p2, yline, uline, vline,
			       w, h, bpl, y);
		if (ret)
			return ret;
	}

	return 0;
}

static void mtk_camsv_yuv_chunk_work(struct work_struct *work)
{
	struct mtk_camsv_yuv_chunk *chunk =
		container_of(work, struct mtk_camsv_yuv_chunk, work);
	struct mtk_cam_dev *cam = chunk->cam;
	struct mtk_cam_dev_buffer *buf = chunk->buf;
	struct vb2_buffer *vb = &buf->v4l2_buf.vb2_buf;
	bool planar = (cam->yuv_fourcc == V4L2_PIX_FMT_YUV444M ||
		       cam->yuv_fourcc == V4L2_PIX_FMT_YVU444M);
	u8 pat[2][2];
	u8 *p0, *p1 = NULL, *p2 = NULL;
	int ret;

	if (!bayer_pattern_from_code(cam->yuv_bayer_code, pat)) {
		ret = -EINVAL;
		goto out;
	}

	p0 = vb2_plane_vaddr(vb, 0);
	if (!p0) {
		ret = -EINVAL;
		goto out;
	}
	if (planar) {
		p1 = vb2_plane_vaddr(vb, 1);
		p2 = vb2_plane_vaddr(vb, 2);
		if (!p1 || !p2) {
			ret = -EINVAL;
			goto out;
		}
	}

	ret = convert_rows(chunk, pat, p0, p1, p2);
out:
	if (ret)
		atomic_cmpxchg(chunk->error, 0, ret);
	if (atomic_dec_and_test(chunk->remaining))
		complete(chunk->done);
}

static int mtk_camsv_convert_yuv(struct mtk_cam_dev *cam,
				 struct mtk_cam_dev_buffer *buf)
{
	struct mtk_camsv_yuv_chunk *chunks = cam->yuv_chunks;
	DECLARE_COMPLETION_ONSTACK(done);
	atomic_t remaining;
	atomic_t error;
	u32 per, i;
	int n = 0;

	if (!chunks || !buf->raw_vaddr || !buf->raw_size)
		return -EINVAL;

	atomic_set(&remaining, 0);
	atomic_set(&error, 0);
	init_completion(&done);

	per = DIV_ROUND_UP(cam->yuv_height, MTK_CAMSV_YUV_CHUNKS);
	if (!per)
		per = 1;

	for (i = 0; i < MTK_CAMSV_YUV_CHUNKS; i++) {
		struct mtk_camsv_yuv_chunk *chunk = &chunks[i];
		u32 ys = i * per;
		u32 ye;

		if (ys >= cam->yuv_height)
			break;
		ye = min(ys + per, cam->yuv_height);

		chunk->cam = cam;
		chunk->buf = buf;
		chunk->y_start = ys;
		chunk->y_end = ye;
		chunk->remaining = &remaining;
		chunk->error = &error;
		chunk->done = &done;
		atomic_inc(&remaining);
		INIT_WORK(&chunk->work, mtk_camsv_yuv_chunk_work);
		queue_work(system_dfl_wq, &chunk->work);
		n++;
	}

	if (!n)
		return -EINVAL;

	wait_for_completion(&done);
	return atomic_read(&error);
}

int mtk_camsv_yuv_alloc_scratch(struct mtk_cam_dev *cam, u32 width)
{
	struct mtk_camsv_yuv_chunk *chunks;
	u32 i;

	if (cam->yuv_chunks)
		return 0;

	chunks = kcalloc(MTK_CAMSV_YUV_CHUNKS, sizeof(*chunks), GFP_KERNEL);
	if (!chunks)
		return -ENOMEM;

	for (i = 0; i < MTK_CAMSV_YUV_CHUNKS; i++) {
		chunks[i].rows = kcalloc(3 * (width + 2), sizeof(u16),
					 GFP_KERNEL);
		chunks[i].lines = kcalloc(3 * width, sizeof(u8), GFP_KERNEL);
		if (!chunks[i].rows || !chunks[i].lines) {
			kfree(chunks[i].rows);
			kfree(chunks[i].lines);
			while (i--) {
				kfree(chunks[i].rows);
				kfree(chunks[i].lines);
			}
			kfree(chunks);
			return -ENOMEM;
		}
	}

	cam->yuv_chunks = chunks;
	return 0;
}

void mtk_camsv_yuv_free_scratch(struct mtk_cam_dev *cam)
{
	struct mtk_camsv_yuv_chunk *chunks = cam->yuv_chunks;
	u32 i;

	if (!chunks)
		return;

	for (i = 0; i < MTK_CAMSV_YUV_CHUNKS; i++) {
		kfree(chunks[i].rows);
		kfree(chunks[i].lines);
	}
	kfree(chunks);
	cam->yuv_chunks = NULL;
}

void mtk_camsv_yuv_work(struct work_struct *work)
{
	struct mtk_cam_dev *cam =
		container_of(work, struct mtk_cam_dev, yuv_work);
	struct mtk_cam_dev_buffer *buf;
	unsigned long flags;
	int ret;

	for (;;) {
		spin_lock_irqsave(&cam->irqlock, flags);
		buf = list_first_entry_or_null(&cam->yuv_done_list,
					       struct mtk_cam_dev_buffer,
					       list);
		if (buf)
			list_del_init(&buf->list);
		spin_unlock_irqrestore(&cam->irqlock, flags);
		if (!buf)
			break;

		ret = mtk_camsv_convert_yuv(cam, buf);
		if (ret)
			dev_err_ratelimited(cam->dev,
					    "YUV conversion failed: %d\n", ret);
		vb2_buffer_done(&buf->v4l2_buf.vb2_buf,
				ret ? VB2_BUF_STATE_ERROR : VB2_BUF_STATE_DONE);
	}
}
