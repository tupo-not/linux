// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2025 MediaTek Inc.
 */

#include <linux/version.h>
#include <linux/dma-mapping.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-mediabus.h>
#include <media/videobuf2-vmalloc.h>

#include "mtk_camsv.h"

static inline struct mtk_cam_video_device *
file_to_mtk_cam_video_device(struct file *__file)
{
	return container_of(video_devdata(__file),
			    struct mtk_cam_video_device, vdev);
}

static inline struct mtk_cam_video_device *
vb2_queue_to_mtk_cam_video_device(struct vb2_queue *vq)
{
	return container_of(vq, struct mtk_cam_video_device, vbq);
}

static inline struct mtk_cam_dev_buffer *
to_mtk_cam_dev_buffer(struct vb2_buffer *buf)
{
	return container_of(buf, struct mtk_cam_dev_buffer, v4l2_buf.vb2_buf);
}

/* -----------------------------------------------------------------------------
 * Format Information
 */

static const struct mtk_cam_format_info mtk_cam_format_info[] = {
	{
		.fourcc = V4L2_PIX_FMT_SBGGR12,
		.code = MEDIA_BUS_FMT_SBGGR12_1X12,
		.packed = false,
		.bpp = 12,
	}, {
		.fourcc = V4L2_PIX_FMT_SGBRG12,
		.code = MEDIA_BUS_FMT_SGBRG12_1X12,
		.packed = false,
		.bpp = 12,
	}, {
		.fourcc = V4L2_PIX_FMT_SGRBG12,
		.code = MEDIA_BUS_FMT_SGRBG12_1X12,
		.packed = false,
		.bpp = 12,
	}, {
		.fourcc = V4L2_PIX_FMT_SRGGB12,
		.code = MEDIA_BUS_FMT_SRGGB12_1X12,
		.packed = false,
		.bpp = 12,
	}, {
		.fourcc = V4L2_PIX_FMT_SBGGR10P,
		.code = MEDIA_BUS_FMT_SBGGR10_1X10,
		.packed = true,
		.bpp = 10,
	}, {
		.fourcc = V4L2_PIX_FMT_SGBRG10P,
		.code = MEDIA_BUS_FMT_SGBRG10_1X10,
		.packed = true,
		.bpp = 10,
	}, {
		.fourcc = V4L2_PIX_FMT_SGRBG10P,
		.code = MEDIA_BUS_FMT_SGRBG10_1X10,
		.packed = true,
		.bpp = 10,
	}, {
		.fourcc = V4L2_PIX_FMT_SRGGB10P,
		.code = MEDIA_BUS_FMT_SRGGB10_1X10,
		.packed = true,
		.bpp = 10,
	}, {
		.fourcc = V4L2_PIX_FMT_SBGGR8,
		.code = MEDIA_BUS_FMT_SBGGR8_1X8,
		.packed = false,
		.bpp = 8,
	}, {
		.fourcc = V4L2_PIX_FMT_SGBRG8,
		.code = MEDIA_BUS_FMT_SGBRG8_1X8,
		.packed = false,
		.bpp = 8,
	}, {
		.fourcc = V4L2_PIX_FMT_SGRBG8,
		.code = MEDIA_BUS_FMT_SGRBG8_1X8,
		.packed = false,
		.bpp = 8,
	}, {
		.fourcc = V4L2_PIX_FMT_SRGGB8,
		.code = MEDIA_BUS_FMT_SRGGB8_1X8,
		.packed = false,
		.bpp = 8,
	}, {
		/* The YUV formats below are converted in software from the
		 * sensor's RAW10 Bayer stream by mtk_camsv_yuv.c; their code
		 * is not a sensor mbus code. */
		.fourcc = V4L2_PIX_FMT_YUYV,
		.yuv = true,
		.bpp = 16,
		.num_planes = 1,
	}, {
		.fourcc = V4L2_PIX_FMT_YVYU,
		.yuv = true,
		.bpp = 16,
		.num_planes = 1,
	}, {
		.fourcc = V4L2_PIX_FMT_UYVY,
		.yuv = true,
		.bpp = 16,
		.num_planes = 1,
	}, {
		.fourcc = V4L2_PIX_FMT_VYUY,
		.yuv = true,
		.bpp = 16,
		.num_planes = 1,
	}, {
		.fourcc = V4L2_PIX_FMT_YUV24,
		.yuv = true,
		.bpp = 24,
		.num_planes = 1,
	}, {
		.fourcc = V4L2_PIX_FMT_NV24,
		.yuv = true,
		.bpp = 24,
		.num_planes = 1,
	}, {
		.fourcc = V4L2_PIX_FMT_NV42,
		.yuv = true,
		.bpp = 24,
		.num_planes = 1,
	}, {
		.fourcc = V4L2_PIX_FMT_YUV444M,
		.yuv = true,
		.bpp = 24,
		.num_planes = 3,
	}, {
		.fourcc = V4L2_PIX_FMT_YVU444M,
		.yuv = true,
		.bpp = 24,
		.num_planes = 3,
	},
};

static const struct mtk_cam_format_info *
mtk_cam_format_info_by_fourcc(u32 fourcc)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(mtk_cam_format_info); ++i) {
		const struct mtk_cam_format_info *info =
			&mtk_cam_format_info[i];

		if (info->fourcc == fourcc)
			return info;
	}

	return ERR_PTR(-EINVAL);
}

static const struct mtk_cam_format_info *
mtk_cam_format_info_by_code(u32 code)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(mtk_cam_format_info); ++i) {
		const struct mtk_cam_format_info *info =
			&mtk_cam_format_info[i];

		if (!info->yuv && info->code == code)
			return info;
	}

	return NULL;
}

static bool mtk_cam_dev_find_fmt(const struct mtk_cam_vdev_desc *desc,
				 u32 format)
{
	unsigned int i;

	for (i = 0; i < desc->num_fmts; i++) {
		if (desc->fmts[i] == format)
			return true;
	}

	return false;
}

static bool mtk_cam_is_bayer10_code(u32 code)
{
	return code == MEDIA_BUS_FMT_SRGGB10_1X10 ||
	       code == MEDIA_BUS_FMT_SGRBG10_1X10 ||
	       code == MEDIA_BUS_FMT_SGBRG10_1X10 ||
	       code == MEDIA_BUS_FMT_SBGGR10_1X10;
}

static int mtk_cam_get_sensor_fmt(struct mtk_cam_dev *cam,
				  struct v4l2_mbus_framefmt *out)
{
	struct v4l2_subdev_format fmt = {
		.which = V4L2_SUBDEV_FORMAT_ACTIVE,
		.pad = MTK_CAM_CIO_PAD_VIDEO,
	};
	int ret;

	ret = v4l2_subdev_call(&cam->subdev, pad, get_fmt, NULL, &fmt);
	if (ret < 0)
		return ret == -ENOIOCTLCMD ? -EINVAL : ret;
	*out = fmt.format;
	return 0;
}

static u32 mtk_cam_fmt_num_planes(struct mtk_cam_dev *cam,
				  const struct mtk_cam_format_info *fmtinfo)
{
	if (fmtinfo->yuv && fmtinfo->num_planes)
		return fmtinfo->num_planes;

	return cam->conf->enableFH ? 2 : 1;
}

static u32 mtk_cam_calc_bpl(const struct mtk_cam_format_info *fmtinfo,
			    u32 width, unsigned char camsv_pix_mode)
{
	if (!fmtinfo->yuv)
		return ALIGN(DIV_ROUND_UP(width * fmtinfo->bpp, 8),
			     2 << camsv_pix_mode);

	switch (fmtinfo->fourcc) {
	case V4L2_PIX_FMT_YUYV:
	case V4L2_PIX_FMT_YVYU:
	case V4L2_PIX_FMT_UYVY:
	case V4L2_PIX_FMT_VYUY:
		return ALIGN(DIV_ROUND_UP(width * 16, 8), 4);
	case V4L2_PIX_FMT_YUV24:
		return ALIGN(DIV_ROUND_UP(width * 24, 8), 4);
	case V4L2_PIX_FMT_NV24:
	case V4L2_PIX_FMT_NV42:
	case V4L2_PIX_FMT_YUV444M:
	case V4L2_PIX_FMT_YVU444M:
		return ALIGN(width, 4);
	default:
		return ALIGN(DIV_ROUND_UP(width * fmtinfo->bpp, 8), 4);
	}
}

static void calc_bpl_size_pix_mp(const struct mtk_cam_format_info *fmtinfo,
				 struct v4l2_pix_format_mplane *pix_mp,
				 unsigned char camsv_pix_mode)
{
	unsigned int bpl = mtk_cam_calc_bpl(fmtinfo, pix_mp->width,
					    camsv_pix_mode);
	unsigned int i;

	for (i = 0; i < pix_mp->num_planes; ++i) {
		pix_mp->plane_fmt[i].bytesperline = bpl;
		if (fmtinfo->yuv &&
		    (fmtinfo->fourcc == V4L2_PIX_FMT_NV24 ||
		     fmtinfo->fourcc == V4L2_PIX_FMT_NV42))
			pix_mp->plane_fmt[i].sizeimage =
				bpl * pix_mp->height * 3;
		else
			pix_mp->plane_fmt[i].sizeimage =
				bpl * pix_mp->height;
	}
}

static int mtk_cam_dev_load_default_fmt(struct mtk_cam_dev *cam)
{
	struct mtk_cam_video_device *vdev = &cam->vdev;
	struct v4l2_pix_format_mplane *fmt = &vdev->format;

	fmt->pixelformat = vdev->desc->fmts[0];
	fmt->width = vdev->desc->def_width;
	fmt->height = vdev->desc->def_height;

	vdev->fmtinfo = mtk_cam_format_info_by_fourcc(fmt->pixelformat);
	if (IS_ERR(vdev->fmtinfo)) {
		dev_err(cam->dev, "invalid format 0x%x\n", fmt->pixelformat);
		return PTR_ERR(vdev->fmtinfo);
	}
	fmt->num_planes = mtk_cam_fmt_num_planes(cam, vdev->fmtinfo);

	fmt->colorspace = V4L2_COLORSPACE_SRGB;
	fmt->field = V4L2_FIELD_NONE;
	fmt->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	fmt->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	fmt->xfer_func = V4L2_XFER_FUNC_DEFAULT;

	calc_bpl_size_pix_mp(vdev->fmtinfo, fmt,
			     (*cam->hw_functions->mtk_cam_get_pixel_mode)(cam));

	return 0;
}

/* -----------------------------------------------------------------------------
 * VB2 Queue Operations
 */

static int mtk_cam_vb2_queue_setup(struct vb2_queue *vq,
				   unsigned int *num_buffers,
				   unsigned int *num_planes,
				   unsigned int sizes[],
				   struct device *alloc_devs[])
{
	struct mtk_cam_video_device *vdev =
		vb2_queue_to_mtk_cam_video_device(vq);
	unsigned int max_buffer_count = vdev->desc->max_buf_count;
	const struct v4l2_pix_format_mplane *fmt = &vdev->format;
	struct mtk_cam_dev *cam = vb2_get_drv_priv(vq);
	unsigned int np_conf;
	unsigned int i;

	/* Check the limitation of buffer size */
	if (max_buffer_count)
		*num_buffers = clamp_val(*num_buffers, 1, max_buffer_count);

	np_conf = mtk_cam_fmt_num_planes(cam, vdev->fmtinfo);

	if (*num_planes == 0) {
		*num_planes = np_conf;
		for (i = 0; i < np_conf; ++i)
			sizes[i] = fmt->plane_fmt[i].sizeimage;
	} else {
		if (*num_planes != np_conf)
			return -EINVAL;
		for (i = 0; i < np_conf; ++i) {
			if (sizes[i] < fmt->plane_fmt[i].sizeimage)
				return -EINVAL;
		}
	}

	return 0;
}

static int mtk_cam_vb2_buf_init(struct vb2_buffer *vb)
{
	struct mtk_cam_dev_buffer *buf = to_mtk_cam_dev_buffer(vb);

	buf->daddr = 0ULL;
	buf->raw_daddr = 0;
	buf->raw_vaddr = NULL;
	buf->raw_size = 0;
	INIT_LIST_HEAD(&buf->list);

	return 0;
}

static int mtk_cam_vb2_buf_prepare(struct vb2_buffer *vb)
{
	struct mtk_cam_video_device *vdev =
		vb2_queue_to_mtk_cam_video_device(vb->vb2_queue);
	struct mtk_cam_dev *cam = vb2_get_drv_priv(vb->vb2_queue);
	struct mtk_cam_dev_buffer *buf = to_mtk_cam_dev_buffer(vb);
	const struct v4l2_pix_format_mplane *fmt = &vdev->format;
	u32 size;
	int i, ret;

	for (i = 0; i < vb->num_planes; i++) {
		size = fmt->plane_fmt[i].sizeimage;
		if (vb2_plane_size(vb, i) < size) {
			dev_err(cam->dev, "plane size is too small:%lu<%u\n",
				vb2_plane_size(vb, i), size);
			return -EINVAL;
		}
	}

	buf->v4l2_buf.field = V4L2_FIELD_NONE;

	for (i = 0; i < vb->num_planes; i++) {
		size = fmt->plane_fmt[i].sizeimage;
		vb2_set_plane_payload(vb, i, size);
	}

	if (!vdev->fmtinfo->yuv && buf->daddr == 0ULL)
		buf->daddr = vb2_dma_contig_plane_dma_addr(vb, 0);

	if (vdev->fmtinfo->yuv) {
		struct v4l2_mbus_framefmt sd_fmt;
		const struct mtk_cam_format_info *cap_fmt;
		u32 raw_bpl;
		size_t raw_size;

		ret = mtk_cam_get_sensor_fmt(cam, &sd_fmt);
		if (ret)
			return ret;
		if (sd_fmt.width != fmt->width ||
		    sd_fmt.height != fmt->height ||
		    !mtk_cam_is_bayer10_code(sd_fmt.code)) {
			dev_err(cam->dev,
				"YUV output needs a RAW10 Bayer sensor format\n");
			return -EINVAL;
		}
		cap_fmt = mtk_cam_format_info_by_code(sd_fmt.code);
		if (IS_ERR_OR_NULL(cap_fmt) || cap_fmt->yuv) {
			dev_err(cam->dev, "no RAW10 capture format for 0x%x\n",
				sd_fmt.code);
			return -EINVAL;
		}
		raw_bpl = mtk_cam_calc_bpl(cap_fmt, sd_fmt.width,
				(*cam->hw_functions->mtk_cam_get_pixel_mode)(cam));
		raw_size = (size_t)raw_bpl * sd_fmt.height;

		if (buf->raw_vaddr && buf->raw_size != raw_size) {
			dma_free_noncoherent(cam->dev, buf->raw_size,
					     buf->raw_vaddr, buf->raw_daddr,
					     DMA_FROM_DEVICE);
			buf->raw_vaddr = NULL;
			buf->raw_daddr = 0;
			buf->raw_size = 0;
		}
		if (!buf->raw_vaddr) {
			buf->raw_vaddr = dma_alloc_noncoherent(cam->dev,
					raw_size, &buf->raw_daddr,
					DMA_FROM_DEVICE, GFP_KERNEL);
			if (!buf->raw_vaddr) {
				dev_err(cam->dev,
					"failed to allocate %zu byte RAW staging buffer\n",
					raw_size);
				return -ENOMEM;
			}
			buf->raw_size = raw_size;
			dma_sync_single_for_device(cam->dev, buf->raw_daddr,
						   buf->raw_size,
						   DMA_FROM_DEVICE);
		}
	}

	return 0;
}

static void mtk_cam_vb2_buf_cleanup(struct vb2_buffer *vb)
{
	struct mtk_cam_dev_buffer *buf = to_mtk_cam_dev_buffer(vb);
	struct mtk_cam_dev *cam = vb2_get_drv_priv(vb->vb2_queue);

	if (buf->raw_vaddr) {
		dma_free_noncoherent(cam->dev, buf->raw_size,
				     buf->raw_vaddr, buf->raw_daddr,
				     DMA_FROM_DEVICE);
		buf->raw_vaddr = NULL;
		buf->raw_daddr = 0;
		buf->raw_size = 0;
	}
}

static void mtk_cam_vb2_buf_queue(struct vb2_buffer *vb)
{
	struct mtk_cam_dev *cam = vb2_get_drv_priv(vb->vb2_queue);
	struct mtk_cam_dev_buffer *buf = to_mtk_cam_dev_buffer(vb);
	unsigned long flags = 0;

	dev_dbg(cam->dev, "%s buf_addr:%llx raw_addr:%llx\n", __func__,
		buf->daddr, buf->raw_daddr);
	/* added the buffer into the tracking list */
	spin_lock_irqsave(&cam->irqlock, flags);
	list_add_tail(&buf->list, &cam->buf_list);
	spin_unlock_irqrestore(&cam->irqlock, flags);
}

static void mtk_cam_vb2_return_all_buffers(struct mtk_cam_dev *cam,
					   enum vb2_buffer_state state)
{
	struct mtk_cam_dev_buffer *buf, *buf_prev;
	unsigned long flags = 0;

	spin_lock_irqsave(&cam->irqlock, flags);
	if (cam->buf_curr) {
		list_add_tail(&cam->buf_curr->list, &cam->buf_list);
		cam->buf_curr = NULL;
	}

	list_for_each_entry_safe(buf, buf_prev, &cam->buf_list, list) {
		buf->daddr = 0ULL;
		list_del(&buf->list);
		vb2_buffer_done(&buf->v4l2_buf.vb2_buf, state);
	}

	list_for_each_entry_safe(buf, buf_prev, &cam->yuv_done_list, list) {
		buf->daddr = 0ULL;
		list_del(&buf->list);
		vb2_buffer_done(&buf->v4l2_buf.vb2_buf, state);
	}
	spin_unlock_irqrestore(&cam->irqlock, flags);
}

static int mtk_cam_verify_format(struct mtk_cam_dev *cam)
{
	struct mtk_cam_video_device *vdev = &cam->vdev;
	struct v4l2_mbus_framefmt sfmt;
	int ret;

	ret = mtk_cam_get_sensor_fmt(cam, &sfmt);
	if (ret)
		return ret;

	dev_dbg(cam->dev, "%s: code/width/height source(subdev): 0x%x/%d/%d sink(video): 0x%x/%d/%d\n",
		 __func__, sfmt.code, sfmt.width, sfmt.height,
		 vdev->fmtinfo->yuv ? 0 : vdev->fmtinfo->code,
		 vdev->format.width, vdev->format.height);

	if (vdev->fmtinfo->yuv) {
		const struct mtk_cam_format_info *cap_fmt;
		u32 pixel_mode;

		if (sfmt.width != vdev->format.width ||
		    sfmt.height != vdev->format.height ||
		    !mtk_cam_is_bayer10_code(sfmt.code))
			return -EINVAL;

		cap_fmt = mtk_cam_format_info_by_code(sfmt.code);
		if (IS_ERR_OR_NULL(cap_fmt) || cap_fmt->yuv)
			return -EINVAL;

		pixel_mode = (*cam->hw_functions->mtk_cam_get_pixel_mode)(cam);
		cam->capture_fmt = cap_fmt;
		cam->capture_bpl = mtk_cam_calc_bpl(cap_fmt, sfmt.width,
						    pixel_mode);
		cam->yuv_output = true;
		cam->yuv_fourcc = vdev->format.pixelformat;
		cam->yuv_width = vdev->format.width;
		cam->yuv_height = vdev->format.height;
		cam->yuv_bpl = vdev->format.plane_fmt[0].bytesperline;
		cam->yuv_bayer_code = sfmt.code;

		return 0;
	}

	if (vdev->fmtinfo->code != sfmt.code ||
	    vdev->format.height != sfmt.height ||
	    vdev->format.width != sfmt.width)
		return -EINVAL;

	cam->capture_fmt = vdev->fmtinfo;
	cam->capture_bpl = vdev->format.plane_fmt[0].bytesperline;
	cam->yuv_output = false;

	return 0;
}

static int mtk_cam_vb2_start_streaming(struct vb2_queue *vq,
				       unsigned int count)
{
	struct mtk_cam_dev *cam = vb2_get_drv_priv(vq);
	struct mtk_cam_dev_buffer *buf;
	struct mtk_cam_video_device *vdev =
		vb2_queue_to_mtk_cam_video_device(vq);
	struct device *dev = cam->dev;
	const struct v4l2_pix_format_mplane *fmt = &vdev->format;
	int ret;
	unsigned long flags = 0;

	dev_dbg(dev, "%s: start streaming\n", __func__);

	if (pm_runtime_get_sync(dev) < 0) {
		dev_err(dev, "failed to get pm_runtime\n");
		pm_runtime_put_autosuspend(dev);
		return -1;
	}

	mutex_lock(&cam->op_lock);
	ret = mtk_cam_verify_format(cam);
	if (ret < 0) {
		dev_err(dev, "%s: format mismatch: %d\n", __func__, ret);
		goto fail_unlock;
	}

	if (cam->yuv_output) {
		ret = mtk_camsv_yuv_alloc_scratch(cam, fmt->width);
		if (ret) {
			dev_err(dev, "failed to allocate YUV conversion scratch\n");
			goto fail_unlock;
		}
	}

	(*cam->hw_functions->mtk_cam_setup)(cam, fmt->width, fmt->height,
			cam->capture_bpl);

	/* update first buffer address */
	spin_lock_irqsave(&cam->irqlock, flags);
	cam->buf_curr = NULL;
	if (!list_empty(&cam->buf_list)) {
		buf = list_first_entry_or_null(&cam->buf_list,
					       struct mtk_cam_dev_buffer,
					       list);
		(*cam->hw_functions->mtk_cam_update_buffers_add)(cam, buf);
		list_del(&buf->list);
		cam->buf_curr = buf;
	} else {
		dev_err(dev, "%s buf_list is empty\n", __func__);
	}
	spin_unlock_irqrestore(&cam->irqlock, flags);

	cam->sequence = (unsigned int)-1;

	/* Stream on the sub-device */
	ret = v4l2_subdev_call(&cam->subdev, video, s_stream, 1);
	if (ret) {
		dev_err(dev, "%s failed to stream on %s: %d\n",
			__func__, cam->subdev.name, ret);
		goto fail_unlock;
	}

	mutex_unlock(&cam->op_lock);

	return 0;

fail_unlock:
	mtk_camsv_yuv_free_scratch(cam);
	cam->yuv_output = false;
	cam->capture_fmt = NULL;
	mutex_unlock(&cam->op_lock);
	mtk_cam_vb2_return_all_buffers(cam, VB2_BUF_STATE_QUEUED);
	pm_runtime_put_autosuspend(cam->dev);

	return ret;
}

static void mtk_cam_vb2_stop_streaming(struct vb2_queue *vq)
{
	struct mtk_cam_dev *cam = vb2_get_drv_priv(vq);
	int ret;

	mutex_lock(&cam->op_lock);
	ret = v4l2_subdev_call(&cam->subdev, video, s_stream, 0);
	if (ret) {
		dev_err(cam->dev, "%s failed to stream off %s: %d\n",
			__func__, cam->subdev.name, ret);
		mutex_unlock(&cam->op_lock);
		return;
	}

	flush_work(&cam->yuv_work);
	mtk_cam_vb2_return_all_buffers(cam, VB2_BUF_STATE_ERROR);
	mtk_camsv_yuv_free_scratch(cam);
	cam->yuv_output = false;
	cam->capture_fmt = NULL;
	mutex_unlock(&cam->op_lock);
	pm_runtime_put_autosuspend(cam->dev);
}

static const struct vb2_ops mtk_cam_vb2_ops = {
	.queue_setup = mtk_cam_vb2_queue_setup,
	.buf_init = mtk_cam_vb2_buf_init,
	.buf_prepare = mtk_cam_vb2_buf_prepare,
	.buf_cleanup = mtk_cam_vb2_buf_cleanup,
	.buf_queue = mtk_cam_vb2_buf_queue,
	.start_streaming = mtk_cam_vb2_start_streaming,
	.stop_streaming = mtk_cam_vb2_stop_streaming,
};

/* -----------------------------------------------------------------------------
 * V4L2 Video IOCTLs
 */

static int mtk_cam_vidioc_querycap(struct file *file, void *fh,
				   struct v4l2_capability *cap)
{
	struct mtk_cam_dev *cam = video_drvdata(file);

	strscpy(cap->driver, dev_driver_string(cam->dev), sizeof(cap->driver));
	strscpy(cap->card, dev_driver_string(cam->dev), sizeof(cap->card));
	snprintf(cap->bus_info, sizeof(cap->bus_info), "platform:%s",
		 dev_name(cam->dev));

	return 0;
}

static int mtk_cam_vidioc_enum_fmt(struct file *file, void *fh,
				   struct v4l2_fmtdesc *f)
{
	struct mtk_cam_video_device *vdev = file_to_mtk_cam_video_device(file);
	const struct mtk_cam_format_info *fmtinfo;
	unsigned int i, idx;

	/* If mbus_code is not set enumerate all supported formats. */
	if (!f->mbus_code) {
		if (f->index >= vdev->desc->num_fmts)
			return -EINVAL;

		/* f->description is filled in v4l_fill_fmtdesc function */
		f->pixelformat = vdev->desc->fmts[f->index];
		f->flags = 0;

		return 0;
	}

	/*
	 * Otherwise enumerate formats available for that sensor bus code:
	 * matching raw formats plus the software Bayer->YUV outputs when the
	 * sensor provides a RAW10 Bayer stream.
	 */
	idx = 0;
	for (i = 0; i < vdev->desc->num_fmts; ++i) {
		fmtinfo = mtk_cam_format_info_by_fourcc(vdev->desc->fmts[i]);
		if (IS_ERR_OR_NULL(fmtinfo))
			continue;
		if (fmtinfo->yuv) {
			if (!mtk_cam_is_bayer10_code(f->mbus_code))
				continue;
		} else if (fmtinfo->code != f->mbus_code) {
			continue;
		}
		if (idx == f->index) {
			f->pixelformat = fmtinfo->fourcc;
			f->flags = 0;
			return 0;
		}
		idx++;
	}

	return -EINVAL;
}

static int mtk_cam_vidioc_g_fmt(struct file *file, void *fh,
				struct v4l2_format *f)
{
	struct mtk_cam_video_device *vdev = file_to_mtk_cam_video_device(file);

	f->fmt.pix_mp = vdev->format;

	return 0;
}

static int mtk_cam_vidioc_try_fmt(struct file *file, void *fh,
				  struct v4l2_format *f)
{
	struct mtk_cam_dev *cam = video_drvdata(file);
	struct mtk_cam_video_device *vdev = file_to_mtk_cam_video_device(file);
	struct v4l2_pix_format_mplane *pix_mp = &f->fmt.pix_mp;
	const struct mtk_cam_format_info *fmtinfo;

	/* Validate pixelformat */
	if (!mtk_cam_dev_find_fmt(vdev->desc, pix_mp->pixelformat))
		pix_mp->pixelformat = vdev->desc->fmts[0];

	pix_mp->width = clamp_val(pix_mp->width, IMG_MIN_WIDTH, IMG_MAX_WIDTH);
	pix_mp->height = clamp_val(pix_mp->height, IMG_MIN_HEIGHT,
				   IMG_MAX_HEIGHT);

	fmtinfo = mtk_cam_format_info_by_fourcc(pix_mp->pixelformat);
	if (IS_ERR(fmtinfo)) {
		dev_err(cam->dev, "invalid format 0x%x\n", pix_mp->pixelformat);
		return PTR_ERR(fmtinfo);
	}

	pix_mp->num_planes = mtk_cam_fmt_num_planes(cam, fmtinfo);
	calc_bpl_size_pix_mp(fmtinfo, pix_mp,
			     (*cam->hw_functions->mtk_cam_get_pixel_mode)(cam));

	/* Constant format fields */
	pix_mp->colorspace = V4L2_COLORSPACE_SRGB;
	pix_mp->field = V4L2_FIELD_NONE;
	if (fmtinfo->yuv) {
		pix_mp->ycbcr_enc = V4L2_YCBCR_ENC_601;
		pix_mp->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	} else {
		pix_mp->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
		pix_mp->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	}
	pix_mp->xfer_func = V4L2_XFER_FUNC_DEFAULT;

	return 0;
}

static int mtk_cam_vidioc_s_fmt(struct file *file, void *fh,
				struct v4l2_format *f)
{
	struct mtk_cam_dev *cam = video_drvdata(file);
	struct mtk_cam_video_device *vdev = file_to_mtk_cam_video_device(file);
	int ret;

	if (vb2_is_busy(vdev->vdev.queue)) {
		dev_dbg(cam->dev, "%s: queue is busy\n", __func__);
		return -EBUSY;
	}

	ret = mtk_cam_vidioc_try_fmt(file, fh, f);
	if (ret)
		return ret;
	/* Configure to video device */
	vdev->format = f->fmt.pix_mp;
	vdev->fmtinfo =
		mtk_cam_format_info_by_fourcc(f->fmt.pix_mp.pixelformat);
	if (IS_ERR(vdev->fmtinfo)) {
		dev_err(cam->dev, "invalid format 0x%x\n", f->fmt.pix_mp.pixelformat);
		return PTR_ERR(vdev->fmtinfo);
	}
	/* CPU-only YUV output buffers use cached vmalloc memory; raw Bayer
	 * output keeps DMA-contiguous buffers that CAMSV writes directly. */
	vdev->vbq.mem_ops = vdev->fmtinfo->yuv ?
		&vb2_vmalloc_memops : &vb2_dma_contig_memops;

	return 0;
}

static int mtk_cam_vidioc_enum_framesizes(struct file *file, void *priv,
					  struct v4l2_frmsizeenum *sizes)
{
	struct mtk_cam_video_device *vdev = file_to_mtk_cam_video_device(file);

	if (sizes->index)
		return -EINVAL;

	if (!mtk_cam_dev_find_fmt(vdev->desc, sizes->pixel_format))
		return -EINVAL;

	sizes->type = vdev->desc->frmsizes->type;
	memcpy(&sizes->stepwise, &vdev->desc->frmsizes->stepwise,
	       sizeof(sizes->stepwise));

	return 0;
}

static const struct v4l2_ioctl_ops mtk_cam_v4l2_vcap_ioctl_ops = {
	.vidioc_querycap = mtk_cam_vidioc_querycap,
	.vidioc_enum_framesizes = mtk_cam_vidioc_enum_framesizes,
	.vidioc_enum_fmt_vid_cap = mtk_cam_vidioc_enum_fmt,
	.vidioc_g_fmt_vid_cap_mplane = mtk_cam_vidioc_g_fmt,
	.vidioc_s_fmt_vid_cap_mplane = mtk_cam_vidioc_s_fmt,
	.vidioc_try_fmt_vid_cap_mplane = mtk_cam_vidioc_try_fmt,
	.vidioc_reqbufs = vb2_ioctl_reqbufs,
	.vidioc_create_bufs = vb2_ioctl_create_bufs,
	.vidioc_prepare_buf = vb2_ioctl_prepare_buf,
	.vidioc_querybuf = vb2_ioctl_querybuf,
	.vidioc_qbuf = vb2_ioctl_qbuf,
	.vidioc_dqbuf = vb2_ioctl_dqbuf,
	.vidioc_streamon = vb2_ioctl_streamon,
	.vidioc_streamoff = vb2_ioctl_streamoff,
	.vidioc_expbuf = vb2_ioctl_expbuf,
	.vidioc_subscribe_event = v4l2_ctrl_subscribe_event,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};

static const struct v4l2_file_operations mtk_cam_v4l2_fops = {
	.unlocked_ioctl = video_ioctl2,
	.open = v4l2_fh_open,
	.release = vb2_fop_release,
	.poll = vb2_fop_poll,
	.mmap = vb2_fop_mmap,
#ifdef CONFIG_COMPAT
	.compat_ioctl32 = v4l2_compat_ioctl32,
#endif
};

/* -----------------------------------------------------------------------------
 * Init & Cleanup
 */

static const u32 stream_out_fmts[] = {
	/* The 1st entry is the default image format */
	V4L2_PIX_FMT_SGRBG12,
	V4L2_PIX_FMT_SBGGR12,
	V4L2_PIX_FMT_SGBRG12,
	V4L2_PIX_FMT_SRGGB12,
	V4L2_PIX_FMT_SGRBG10P,
	V4L2_PIX_FMT_SBGGR10P,
	V4L2_PIX_FMT_SGBRG10P,
	V4L2_PIX_FMT_SRGGB10P,
	V4L2_PIX_FMT_SBGGR8,
	V4L2_PIX_FMT_SGBRG8,
	V4L2_PIX_FMT_SGRBG8,
	V4L2_PIX_FMT_SRGGB8,
	V4L2_PIX_FMT_UYVY,
	V4L2_PIX_FMT_VYUY,
	V4L2_PIX_FMT_YUYV,
	V4L2_PIX_FMT_YVYU,
	V4L2_PIX_FMT_YUV24,
	V4L2_PIX_FMT_NV24,
	V4L2_PIX_FMT_NV42,
	V4L2_PIX_FMT_YUV444M,
	V4L2_PIX_FMT_YVU444M,
};

static const struct mtk_cam_vdev_desc video_stream = {
	.name = "video stream",
	.cap = V4L2_CAP_VIDEO_CAPTURE_MPLANE,
	.buf_type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
	.link_flags = MEDIA_LNK_FL_IMMUTABLE | MEDIA_LNK_FL_ENABLED,
	.fmts = stream_out_fmts,
	.num_fmts = ARRAY_SIZE(stream_out_fmts),
	.def_width = 1920,
	.def_height = 1080,
	.ioctl_ops = &mtk_cam_v4l2_vcap_ioctl_ops,
	.frmsizes =
		&(struct v4l2_frmsizeenum){
			.index = 0,
			.type = V4L2_FRMSIZE_TYPE_CONTINUOUS,
			.stepwise = {
				.max_width = IMG_MAX_WIDTH,
				.min_width = IMG_MIN_WIDTH,
				.max_height = IMG_MAX_HEIGHT,
				.min_height = IMG_MIN_HEIGHT,
				.step_height = 1,
				.step_width = 1,
			},
		},
};

int mtk_isp6s_camsv_video_register(struct mtk_cam_dev *cam)
{
	struct device *dev = cam->dev;
	struct mtk_cam_video_device *cam_vdev = &cam->vdev;
	struct video_device *vdev = &cam_vdev->vdev;
	struct vb2_queue *vbq = &cam_vdev->vbq;
	int ret;

	vb2_dma_contig_set_max_seg_size(cam->dev, DMA_BIT_MASK(32));

	cam_vdev->desc = &video_stream;

	/* Initialize mtk_cam_video_device */
	ret = mtk_cam_dev_load_default_fmt(cam);
	if (ret) {
		dev_err(dev, "failed to load default format:%d\n", ret);
		return ret;
	}

	cam->subdev_pads[MTK_CAM_CIO_PAD_VIDEO].flags = MEDIA_PAD_FL_SOURCE;

	/* Pad flags must be set before pads_init (7.3 validates them). */
	cam_vdev->vdev_pad.flags = MEDIA_PAD_FL_SINK;

	/* Initialize media entities */
	ret = media_entity_pads_init(&vdev->entity, 1, &cam_vdev->vdev_pad);
	if (ret) {
		dev_err(dev, "failed to initialize media pad:%d\n", ret);
		return ret;
	}

	vbq->type = cam_vdev->desc->buf_type;
	vbq->io_modes = VB2_MMAP | VB2_DMABUF;
	vbq->dev = dev;
	vbq->ops = &mtk_cam_vb2_ops;
	vbq->mem_ops = &vb2_dma_contig_memops;
	vbq->buf_struct_size = sizeof(struct mtk_cam_dev_buffer);
	/*
	 * TODO: The hardware supports SOF interrupts, switch to a SOF
	 * timestamp source would give better accuracy, but first requires
	 * extending the V4L2 API to support it.
	 */
	vbq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC
			     | V4L2_BUF_FLAG_TSTAMP_SRC_EOF;

	/* No minimum buffers limitation */
	vbq->min_queued_buffers = 0;
	vbq->drv_priv = cam;

	vbq->lock = &cam_vdev->vdev_lock;
	ret = vb2_queue_init(vbq);
	if (ret) {
		dev_err(dev, "failed to init. vb2 queue:%d\n", ret);
		goto fail_media_clean;
	}

	/* Initialize vdev */
	snprintf(vdev->name, sizeof(vdev->name), "%s %s",
		 dev_name(dev), cam_vdev->desc->name);

	/* Set cap/type/ioctl_ops of the video device */
	vdev->device_caps = cam_vdev->desc->cap | V4L2_CAP_STREAMING
			  | V4L2_CAP_IO_MC;
	vdev->ioctl_ops = cam_vdev->desc->ioctl_ops;
	vdev->fops = &mtk_cam_v4l2_fops;
	vdev->release = video_device_release_empty;
	vdev->lock = &cam_vdev->vdev_lock;
	vdev->v4l2_dev = cam->subdev.v4l2_dev;
	vdev->queue = &cam_vdev->vbq;
	vdev->vfl_dir = VFL_DIR_RX;
	vdev->entity.function = MEDIA_ENT_F_IO_V4L;
	vdev->entity.ops = NULL;
	video_set_drvdata(vdev, cam);

	/* Initialize miscellaneous variables */
	mutex_init(&cam_vdev->vdev_lock);
	INIT_LIST_HEAD(&cam->buf_list);

	ret = video_register_device(vdev, VFL_TYPE_VIDEO, -1);
	if (ret) {
		dev_err(dev, "failed to register vde:%d\n", ret);
		goto fail_vb2_rel;
	}

	/* Create link between the video pad and the subdev pad. */
	ret = media_create_pad_link(&cam->subdev.entity,
				    MTK_CAM_CIO_PAD_VIDEO,
				    &vdev->entity, 0, cam_vdev->desc->link_flags);

	if (ret)
		goto fail_vdev_ureg;

	return 0;

fail_vdev_ureg:
	video_unregister_device(vdev);
fail_vb2_rel:
	mutex_destroy(&cam_vdev->vdev_lock);
	vb2_queue_release(vbq);
fail_media_clean:
	media_entity_cleanup(&vdev->entity);

	return ret;
}

void mtk_isp6s_camsv_video_unregister(struct mtk_cam_video_device *vdev)
{
	video_unregister_device(&vdev->vdev);
	vb2_queue_release(&vdev->vbq);
	media_entity_cleanup(&vdev->vdev.entity);
	mutex_destroy(&vdev->vdev_lock);
	vb2_dma_contig_clear_max_seg_size(&vdev->vdev.dev);
}
