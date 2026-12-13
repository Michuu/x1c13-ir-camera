// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Intel Corporation
 * CVS driver - CSI/V4L2 subdev support
 */

#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>

#include <media/mipi-csi2.h>
#include <media/v4l2-async.h>
#include <media/v4l2-common.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-event.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-mc.h>
#include <media/v4l2-subdev.h>

#include "icvs.h"

/*
 * Helpers
 */
static inline struct icvs *notifier_to_csi(struct v4l2_async_notifier *n)
{
	return container_of(n, struct icvs, notifier);
}

static inline struct icvs *sd_to_csi(struct v4l2_subdev *sd)
{
	return container_of(sd, struct icvs, subdev);
}

/* async connection of one bridge input */
struct icvs_async_input {
	struct v4l2_async_connection asc;
	unsigned int pad;
};

static inline struct icvs_async_input *to_icvs_input(struct v4l2_async_connection *asc)
{
	return container_of(asc, struct icvs_async_input, asc);
}

static inline bool cvs_csi_is_sink(unsigned int pad)
{
	return pad != ICVS_CSI_PAD_SOURCE;
}

/*
 * Default formats
 */
static const struct v4l2_mbus_framefmt cvs_csi_format_mbus_default = {
	.width = 1,
	.height = 1,
	.code = MEDIA_BUS_FMT_Y8_1X8,
	.field = V4L2_FIELD_NONE,
};

/**
 * csi_set_link_cfg - Program default CSI-2 link parameters
 * @ctx: CVS device context
 *
 * Populates a HOST_SET_MIPI_CONFIG command using current lane count and
 * link frequency, then submits it to the device.
 * Rest of the link parameters are left at firmware defaults.
 *
 * Return: 0 on success or negative errno.
 */
static int csi_set_link_cfg(struct icvs *ctx)
{
	struct icvs_cmd cmd = {
		.cmd_id = cpu_to_be16(ICVS_HOST_SET_MIPI_CONFIG),
		.param.conf.nr_of_lanes = ctx->nr_of_lanes,
		.param.conf.link_freq = ctx->link_freq,
	};
	size_t cmd_size = sizeof(cmd.cmd_id) + sizeof(cmd.param.conf);

	guard(mutex)(&ctx->lock);
	return cvs_send(ctx, &cmd, cmd_size);
}

/*
 * Streaming
 */

/**
 * cvs_csi_enable_streams - Start streaming through the bridge
 * @sd: Sub-device pointer
 * @state: Active state
 * @pad: Pad identifier (must be ICVS_CSI_PAD_SOURCE)
 * @streams_mask: Streams to enable (bit 0 supported)
 *
 * Runtime-resumes the bridge (triggering cvs_runtime_resume() to claim CSI-2
 * link ownership), fetches the link frequency, programs the MIPI configuration,
 * and forwards the enable request to the sensor on the active input.
 *
 * Return: 0 on success or negative errno.
 */
static int cvs_csi_enable_streams(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  u32 pad, u64 streams_mask)
{
	struct icvs *ctx = sd_to_csi(sd);
	struct device *dev = cvs_dev(ctx);
	struct v4l2_subdev *remote_sd;
	s64 freq;
	int ret;

	if (!ctx->remote)
		return -ENOLINK;
	remote_sd = media_entity_to_v4l2_subdev(ctx->remote->entity);

	/* cvs_set_link_owner(ICVS_CSI_LINK_HOST) */
	ret = pm_runtime_resume_and_get(dev);
	if (ret < 0)
		return ret;

	freq = v4l2_get_link_freq(ctx->remote, 0, 0);
	if (freq < 0) {
		ret = freq;
		goto err_rpm_put;
	}
	ctx->link_freq = freq;

	if (ctx->i2c_client) {
		ret = csi_set_link_cfg(ctx);
		if (ret < 0)
			goto err_rpm_put_sync;
	}

	ret = v4l2_subdev_enable_streams(remote_sd, ctx->remote->index,
					 streams_mask);
	if (ret)
		goto err_rpm_put_sync;

	ctx->streaming++;

	return 0;

err_rpm_put_sync:
	/* Bypass autosuspend to immediately release ownership on error */
	pm_runtime_put_sync(dev);
	return ret;
err_rpm_put:
	pm_runtime_put_autosuspend(dev);
	return ret;
}

/**
 * cvs_csi_disable_streams - Stop streaming through the bridge
 * @sd: Sub-device pointer
 * @state: Active state
 * @pad: Pad identifier (must be ICVS_CSI_PAD_SOURCE)
 * @streams_mask: Streams to disable (bit 0 supported)
 *
 * Disables the sensor stream then drops the PM reference acquired during
 * enable. After the autosuspend delay, cvs_runtime_suspend() returns CSI-2
 * link ownership to the CVS firmware.
 *
 * Return: 0 on success or negative errno.
 */
static int cvs_csi_disable_streams(struct v4l2_subdev *sd,
				   struct v4l2_subdev_state *state,
				   u32 pad, u64 streams_mask)
{
	struct icvs *ctx = sd_to_csi(sd);
	struct device *dev = cvs_dev(ctx);
	int ret = 0;

	if (ctx->remote)
		ret = v4l2_subdev_disable_streams(media_entity_to_v4l2_subdev(ctx->remote->entity),
						  ctx->remote->index, streams_mask);
	if (ret)
		dev_err(dev, "disable streams failed: %d\n", ret);

	if (ctx->streaming)
		ctx->streaming--;

	/* cvs_set_link_owner(ICVS_CSI_LINK_CVS) */
	pm_runtime_put_autosuspend(dev);

	return ret;
}

/*
 * Pad operations / formats
 */
/**
 * cvs_csi_init_state - Initialize pad formats in subdev state
 * @sd: Sub-device
 * @state: State container
 *
 * Sets all pad formats to a minimal 1x1 default.
 *
 * Return: 0.
 */
static int cvs_csi_init_state(struct v4l2_subdev *sd,
			      struct v4l2_subdev_state *state)
{
	for (unsigned int i = 0; i < sd->entity.num_pads; i++)
		*v4l2_subdev_state_get_format(state, i) =
			cvs_csi_format_mbus_default;

	return 0;
}

/* Accept a large list of media bus codes; default fallback to Y8 */
static void cvs_csi_fix_code(u32 *code)
{
	switch (*code) {
	/* Accept a large list; default fallback to Y8 */
	case MEDIA_BUS_FMT_RGB444_1X12:
	case MEDIA_BUS_FMT_RGB444_2X8_PADHI_BE:
	case MEDIA_BUS_FMT_RGB444_2X8_PADHI_LE:
	case MEDIA_BUS_FMT_RGB555_2X8_PADHI_BE:
	case MEDIA_BUS_FMT_RGB555_2X8_PADHI_LE:
	case MEDIA_BUS_FMT_RGB565_1X16:
	case MEDIA_BUS_FMT_BGR565_2X8_BE:
	case MEDIA_BUS_FMT_BGR565_2X8_LE:
	case MEDIA_BUS_FMT_RGB565_2X8_BE:
	case MEDIA_BUS_FMT_RGB565_2X8_LE:
	case MEDIA_BUS_FMT_RGB666_1X18:
	case MEDIA_BUS_FMT_RBG888_1X24:
	case MEDIA_BUS_FMT_RGB666_1X24_CPADHI:
	case MEDIA_BUS_FMT_BGR888_1X24:
	case MEDIA_BUS_FMT_GBR888_1X24:
	case MEDIA_BUS_FMT_RGB888_1X24:
	case MEDIA_BUS_FMT_RGB888_2X12_BE:
	case MEDIA_BUS_FMT_RGB888_2X12_LE:
	case MEDIA_BUS_FMT_ARGB8888_1X32:
	case MEDIA_BUS_FMT_RGB888_1X32_PADHI:
	case MEDIA_BUS_FMT_RGB101010_1X30:
	case MEDIA_BUS_FMT_RGB121212_1X36:
	case MEDIA_BUS_FMT_RGB161616_1X48:
	case MEDIA_BUS_FMT_Y8_1X8:
	case MEDIA_BUS_FMT_UV8_1X8:
	case MEDIA_BUS_FMT_UYVY8_1_5X8:
	case MEDIA_BUS_FMT_VYUY8_1_5X8:
	case MEDIA_BUS_FMT_YUYV8_1_5X8:
	case MEDIA_BUS_FMT_YVYU8_1_5X8:
	case MEDIA_BUS_FMT_UYVY8_2X8:
	case MEDIA_BUS_FMT_VYUY8_2X8:
	case MEDIA_BUS_FMT_YUYV8_2X8:
	case MEDIA_BUS_FMT_YVYU8_2X8:
	case MEDIA_BUS_FMT_Y10_1X10:
	case MEDIA_BUS_FMT_UYVY10_2X10:
	case MEDIA_BUS_FMT_VYUY10_2X10:
	case MEDIA_BUS_FMT_YUYV10_2X10:
	case MEDIA_BUS_FMT_YVYU10_2X10:
	case MEDIA_BUS_FMT_Y12_1X12:
	case MEDIA_BUS_FMT_UYVY12_2X12:
	case MEDIA_BUS_FMT_VYUY12_2X12:
	case MEDIA_BUS_FMT_YUYV12_2X12:
	case MEDIA_BUS_FMT_YVYU12_2X12:
	case MEDIA_BUS_FMT_UYVY8_1X16:
	case MEDIA_BUS_FMT_VYUY8_1X16:
	case MEDIA_BUS_FMT_YUYV8_1X16:
	case MEDIA_BUS_FMT_YVYU8_1X16:
	case MEDIA_BUS_FMT_YDYUYDYV8_1X16:
	case MEDIA_BUS_FMT_UYVY10_1X20:
	case MEDIA_BUS_FMT_VYUY10_1X20:
	case MEDIA_BUS_FMT_YUYV10_1X20:
	case MEDIA_BUS_FMT_YVYU10_1X20:
	case MEDIA_BUS_FMT_VUY8_1X24:
	case MEDIA_BUS_FMT_YUV8_1X24:
	case MEDIA_BUS_FMT_UYYVYY8_0_5X24:
	case MEDIA_BUS_FMT_UYVY12_1X24:
	case MEDIA_BUS_FMT_VYUY12_1X24:
	case MEDIA_BUS_FMT_YUYV12_1X24:
	case MEDIA_BUS_FMT_YVYU12_1X24:
	case MEDIA_BUS_FMT_YUV10_1X30:
	case MEDIA_BUS_FMT_UYYVYY10_0_5X30:
	case MEDIA_BUS_FMT_AYUV8_1X32:
	case MEDIA_BUS_FMT_UYYVYY12_0_5X36:
	case MEDIA_BUS_FMT_YUV12_1X36:
	case MEDIA_BUS_FMT_YUV16_1X48:
	case MEDIA_BUS_FMT_UYYVYY16_0_5X48:
	case MEDIA_BUS_FMT_JPEG_1X8:
	case MEDIA_BUS_FMT_AHSV8888_1X32:
	case MEDIA_BUS_FMT_SBGGR8_1X8:
	case MEDIA_BUS_FMT_SGBRG8_1X8:
	case MEDIA_BUS_FMT_SGRBG8_1X8:
	case MEDIA_BUS_FMT_SRGGB8_1X8:
	case MEDIA_BUS_FMT_SBGGR10_1X10:
	case MEDIA_BUS_FMT_SGBRG10_1X10:
	case MEDIA_BUS_FMT_SGRBG10_1X10:
	case MEDIA_BUS_FMT_SRGGB10_1X10:
	case MEDIA_BUS_FMT_SBGGR12_1X12:
	case MEDIA_BUS_FMT_SGBRG12_1X12:
	case MEDIA_BUS_FMT_SGRBG12_1X12:
	case MEDIA_BUS_FMT_SRGGB12_1X12:
	case MEDIA_BUS_FMT_SBGGR14_1X14:
	case MEDIA_BUS_FMT_SGBRG14_1X14:
	case MEDIA_BUS_FMT_SGRBG14_1X14:
	case MEDIA_BUS_FMT_SRGGB14_1X14:
	case MEDIA_BUS_FMT_SBGGR16_1X16:
	case MEDIA_BUS_FMT_SGBRG16_1X16:
	case MEDIA_BUS_FMT_SGRBG16_1X16:
	case MEDIA_BUS_FMT_SRGGB16_1X16:
		break;
	default:
		*code = MEDIA_BUS_FMT_Y8_1X8;
		break;
	}
}

/**
 * cvs_csi_set_fmt - Negotiate pad format
 * @sd: Sub-device
 * @state: State
 * @format: Desired / returned format
 *
 * Each input keeps its own format; the source pad mirrors the active input
 * and cannot be set on its own.
 *
 * Return: 0.
 */
static int cvs_csi_set_fmt(struct v4l2_subdev *sd,
			   struct v4l2_subdev_state *state,
			   struct v4l2_subdev_format *format)
{
	struct icvs *ctx = sd_to_csi(sd);
	struct v4l2_mbus_framefmt *src =
		v4l2_subdev_state_get_format(state, ICVS_CSI_PAD_SOURCE);
	int active = ctx->active;

	if (format->pad == ICVS_CSI_PAD_SOURCE) { /* source pad mirrors the active input */
		if (format->which == V4L2_SUBDEV_FORMAT_ACTIVE && active >= 0)
			*src = *v4l2_subdev_state_get_format(state, active);
		format->format = *src;
		return 0;
	}

	if (format->which == V4L2_SUBDEV_FORMAT_ACTIVE && ctx->streaming)
		return -EBUSY;

	v4l_bound_align_image(&format->format.width, 1, 65536, 0,
			      &format->format.height, 1, 65536, 0, 0);
	cvs_csi_fix_code(&format->format.code);

	if (format->format.field == V4L2_FIELD_ANY)
		format->format.field = V4L2_FIELD_NONE;

	*v4l2_subdev_state_get_format(state, format->pad) = format->format;
	/* a TRY format (no active input) or the active input sets the output */
	if (format->which == V4L2_SUBDEV_FORMAT_TRY || (int)format->pad == active)
		*src = format->format;

	return 0;
}

/**
 * cvs_csi_get_mbus_config - Provide the bridge output's CSI-2 bus configuration
 * @sd: Sub-device
 * @pad: Pad index
 * @cfg: Returned bus config
 *
 * Lane count of the bridge output from the firmware graph; link frequency
 * from the graph if the bridge re-transmits at its own rate, otherwise the
 * active sensor's.
 *
 * Return: 0 on success or negative errno.
 */
static int cvs_csi_get_mbus_config(struct v4l2_subdev *sd, unsigned int pad,
				   struct v4l2_mbus_config *cfg)
{
	struct icvs *ctx = sd_to_csi(sd);
	s64 freq;

	cfg->type = V4L2_MBUS_CSI2_DPHY;
	for (unsigned int i = 0; i < V4L2_MBUS_CSI2_MAX_DATA_LANES; i++)
		cfg->bus.mipi_csi2.data_lanes[i] = i + 1;
	cfg->bus.mipi_csi2.num_data_lanes = ctx->nr_of_lanes;

	if (ctx->out_link_freq) {
		freq = ctx->out_link_freq;
	} else {
		if (!ctx->remote)
			return -ENOLINK;
		freq = v4l2_get_link_freq(ctx->remote, 0, 0);
		if (freq < 0)
			return -EINVAL;
	}

	ctx->link_freq = freq;
	cfg->link_freq = freq;

	return 0;
}

static u8 cvs_csi_mbus_to_dt(u32 code)
{
	switch (code) {
	case MEDIA_BUS_FMT_Y8_1X8:
	case MEDIA_BUS_FMT_SBGGR8_1X8:
	case MEDIA_BUS_FMT_SGBRG8_1X8:
	case MEDIA_BUS_FMT_SGRBG8_1X8:
	case MEDIA_BUS_FMT_SRGGB8_1X8:
		return MIPI_CSI2_DT_RAW8;
	case MEDIA_BUS_FMT_Y10_1X10:
	case MEDIA_BUS_FMT_SBGGR10_1X10:
	case MEDIA_BUS_FMT_SGBRG10_1X10:
	case MEDIA_BUS_FMT_SGRBG10_1X10:
	case MEDIA_BUS_FMT_SRGGB10_1X10:
		return MIPI_CSI2_DT_RAW10;
	case MEDIA_BUS_FMT_Y12_1X12:
	case MEDIA_BUS_FMT_SBGGR12_1X12:
	case MEDIA_BUS_FMT_SGBRG12_1X12:
	case MEDIA_BUS_FMT_SGRBG12_1X12:
	case MEDIA_BUS_FMT_SRGGB12_1X12:
		return MIPI_CSI2_DT_RAW12;
	default:
		return 0;
	}
}

/**
 * cvs_csi_get_frame_desc - Describe the stream on the bridge output
 * @sd: Sub-device
 * @pad: Pad index (the source pad)
 * @fd: Returned frame descriptor
 *
 * The active sensor's stream, on the virtual channel the bridge gives that
 * input (e.g. the Lattice NX33 re-tags the IR stream as VC 2).
 *
 * Return: 0 on success, -ENOIOCTLCMD if the stream is described by its
 * format alone (VC 0), or another negative errno.
 */
static int cvs_csi_get_frame_desc(struct v4l2_subdev *sd, unsigned int pad,
				  struct v4l2_mbus_frame_desc *fd)
{
	struct icvs *ctx = sd_to_csi(sd);
	struct v4l2_subdev_state *state;
	const struct icvs_input *in;
	u32 code;
	int ret;

	if (pad != ICVS_CSI_PAD_SOURCE)
		return -EINVAL;
	if (ctx->active < 0 || !ctx->remote)
		return -ENOLINK;
	in = &ctx->inputs[ctx->active];

	ret = v4l2_subdev_call(media_entity_to_v4l2_subdev(ctx->remote->entity),
			       pad, get_frame_desc, ctx->remote->index, fd);
	if (ret && ret != -ENOIOCTLCMD)
		return ret;

	if (ret == -ENOIOCTLCMD) {
		if (!in->has_vc || !in->vc)
			return -ENOIOCTLCMD;

		state = v4l2_subdev_lock_and_get_active_state(sd);
		code = v4l2_subdev_state_get_format(state, ctx->active)->code;
		v4l2_subdev_unlock_state(state);

		memset(fd, 0, sizeof(*fd));
		fd->type = V4L2_MBUS_FRAME_DESC_TYPE_CSI2;
		fd->num_entries = 1;
		fd->entry[0].pixelcode = code;
		fd->entry[0].bus.csi2.dt = cvs_csi_mbus_to_dt(code);
		if (!fd->entry[0].bus.csi2.dt)
			return -EINVAL;
	} else if (fd->type != V4L2_MBUS_FRAME_DESC_TYPE_CSI2) {
		return -EINVAL;
	}

	if (in->has_vc)
		for (unsigned int i = 0; i < fd->num_entries; i++)
			fd->entry[i].bus.csi2.vc = in->vc;

	return 0;
}

static const struct v4l2_subdev_core_ops cvs_csi_subdev_core_ops = {
	.subscribe_event = v4l2_ctrl_subdev_subscribe_event,
	.unsubscribe_event = v4l2_event_subdev_unsubscribe,
};

static const struct v4l2_subdev_video_ops cvs_csi_video_ops = {
	.s_stream = v4l2_subdev_s_stream_helper,
};

static const struct v4l2_subdev_pad_ops cvs_csi_pad_ops = {
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = cvs_csi_set_fmt,
	.get_mbus_config = cvs_csi_get_mbus_config,
	.get_frame_desc = cvs_csi_get_frame_desc,
	.enable_streams = cvs_csi_enable_streams,
	.disable_streams = cvs_csi_disable_streams,
};

static const struct v4l2_subdev_ops cvs_csi_subdev_ops = {
	.core = &cvs_csi_subdev_core_ops,
	.video = &cvs_csi_video_ops,
	.pad = &cvs_csi_pad_ops,
};

static const struct v4l2_subdev_internal_ops cvs_csi_internal_ops = {
	.init_state = cvs_csi_init_state,
};

/**
 * cvs_csi_link_setup - Select the active input
 * @entity: The bridge entity
 * @local: Local pad of the link
 * @remote: Remote pad of the link
 * @flags: New link flags
 *
 * As video-mux: enabling a sensor link selects that input, which needs the
 * previously selected one to be disabled first; links of the source pad are
 * not affected.
 *
 * Return: 0 on success, -EBUSY if another input is active or streaming runs.
 */
static int cvs_csi_link_setup(struct media_entity *entity,
			      const struct media_pad *local,
			      const struct media_pad *remote, u32 flags)
{
	struct v4l2_subdev *sd = media_entity_to_v4l2_subdev(entity);
	struct icvs *ctx = sd_to_csi(sd);
	struct v4l2_subdev_state *state;
	int pad = local->index;

	if (!cvs_csi_is_sink(pad))
		return 0;

	if (flags & MEDIA_LNK_FL_ENABLED) {
		if (ctx->active == pad)
			return 0;
		if (ctx->active >= 0 || ctx->streaming)
			return -EBUSY;

		state = v4l2_subdev_lock_and_get_active_state(sd);
		*v4l2_subdev_state_get_format(state, ICVS_CSI_PAD_SOURCE) =
			*v4l2_subdev_state_get_format(state, pad);
		ctx->active = pad;
		ctx->remote = ctx->inputs[pad].remote;
		v4l2_subdev_unlock_state(state);
		dev_dbg(cvs_dev(ctx), "input %d active\n", pad);
	} else if (ctx->active == pad) {
		if (ctx->streaming)
			return -EBUSY;
		ctx->active = -1;
		ctx->remote = NULL;
		dev_dbg(cvs_dev(ctx), "no input active\n");
	}

	return 0;
}

static const struct media_entity_operations cvs_csi_entity_ops = {
	.link_setup = cvs_csi_link_setup,
	.link_validate = v4l2_subdev_link_validate,
};

/*
 * Async notifier
 */
/**
 * cvs_csi_notify_bound - Sensor bound callback
 * @notifier: Async notifier
 * @sd: Sensor subdev
 * @asc: Async match connection
 *
 * Links the sensor's source pad to its bridge input: immutable for a single
 * input, otherwise switchable with the first input enabled. Ties the camera
 * ownership to the sensor's runtime PM.
 *
 * Return: 0 on success or negative errno.
 */
static int cvs_csi_notify_bound(struct v4l2_async_notifier *notifier,
				struct v4l2_subdev *sd,
				struct v4l2_async_connection *asc)
{
	struct icvs *ctx = notifier_to_csi(notifier);
	unsigned int sink = to_icvs_input(asc)->pad;
	struct icvs_input *in = &ctx->inputs[sink];
	bool enable;
	u32 flags;
	int pad, ret;

	pad = media_entity_get_fwnode_pad(&sd->entity, asc->match.fwnode,
					  MEDIA_PAD_FL_SOURCE);
	if (pad < 0)
		return pad;

	in->remote = &sd->entity.pads[pad];

	if (ctx->num_inputs == 1) {
		enable = true;
		flags = MEDIA_LNK_FL_ENABLED | MEDIA_LNK_FL_IMMUTABLE;
	} else {
		enable = sink == ICVS_CSI_PAD_SINK && ctx->active < 0;
		flags = enable ? MEDIA_LNK_FL_ENABLED : 0;
	}

	ret = media_create_pad_link(&sd->entity, pad, &ctx->subdev.entity,
				    sink, flags);
	if (ret)
		return ret;

	if (enable) {
		ctx->active = sink;
		ctx->remote = in->remote;
	}

	/* powering the sensor (probe aside) claims the cameras for the host */
	in->pm_link = device_link_add(sd->dev, cvs_dev(ctx),
				      DL_FLAG_STATELESS | DL_FLAG_PM_RUNTIME |
				      (pm_runtime_active(sd->dev) ?
				       DL_FLAG_RPM_ACTIVE : 0));
	if (!in->pm_link)
		dev_warn(cvs_dev(ctx), "no PM link to %s\n", dev_name(sd->dev));

	if (in->has_vc)
		dev_info(cvs_dev(ctx), "input %u: %s, virtual channel %u\n",
			 sink, sd->name, in->vc);
	else
		dev_info(cvs_dev(ctx), "input %u: %s\n", sink, sd->name);

	return 0;
}

/**
 * cvs_csi_notify_unbind - Sensor unbind callback
 * @notifier: Notifier
 * @sd: Sensor subdev
 * @asc: Connection
 */
static void cvs_csi_notify_unbind(struct v4l2_async_notifier *notifier,
				  struct v4l2_subdev *sd,
				  struct v4l2_async_connection *asc)
{
	struct icvs *ctx = notifier_to_csi(notifier);
	unsigned int sink = to_icvs_input(asc)->pad;
	struct icvs_input *in = &ctx->inputs[sink];

	if (in->pm_link) {
		device_link_del(in->pm_link);
		in->pm_link = NULL;
	}
	if (ctx->active == (int)sink)
		ctx->remote = NULL;
	in->remote = NULL;
}

static const struct v4l2_async_notifier_operations cvs_csi_notify_ops = {
	.bound = cvs_csi_notify_bound,
	.unbind = cvs_csi_notify_unbind,
};

/*
 * Controls
 */
/**
 * cvs_csi_init_controls - Initialize V4L2 controls
 * @ctx: CVS context
 *
 * Currently sets up a read-only privacy control placeholder.
 *
 * Return: 0 on success or negative errno.
 */
static int cvs_csi_init_controls(struct icvs *ctx)
{
	struct v4l2_ctrl *privacy_ctrl;

	v4l2_ctrl_handler_init(&ctx->ctrl_handler, 1);

	privacy_ctrl = v4l2_ctrl_new_std(&ctx->ctrl_handler, NULL,
					 V4L2_CID_PRIVACY, 0, 1, 1, 0);
	if (privacy_ctrl)
		privacy_ctrl->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	if (ctx->ctrl_handler.error) {
		v4l2_ctrl_handler_free(&ctx->ctrl_handler);
		return ctx->ctrl_handler.error;
	}

	ctx->subdev.ctrl_handler = &ctx->ctrl_handler;

	return 0;
}

/*
 * Firmware (graph) parsing
 */
/**
 * cvs_csi_parse_firmware - Parse firmware (ACPI graph) endpoints
 * @ctx: CVS context
 *
 * The output (port 1) gives the lane count and, if the bridge re-transmits
 * at its own rate, the link frequency. Every other port is an input, with an
 * async connection to its sensor and optionally the virtual channel the
 * bridge gives that sensor's stream.
 *
 * Return: 0 on success or negative errno.
 */
static int cvs_csi_parse_firmware(struct icvs *ctx)
{
	struct v4l2_fwnode_endpoint ep = { .bus_type = V4L2_MBUS_CSI2_DPHY };
	struct device *dev = cvs_dev(ctx);
	struct fwnode_handle *fwnode;
	int ret;

	v4l2_async_subdev_nf_init(&ctx->notifier, &ctx->subdev);
	ctx->notifier.ops = &cvs_csi_notify_ops;
	ctx->active = -1;
	ctx->num_pads = ICVS_CSI_NUM_PADS;

	fwnode = fwnode_graph_get_endpoint_by_id(dev_fwnode(dev),
						 ICVS_CSI_PAD_SOURCE, 0, 0);
	ret = v4l2_fwnode_endpoint_alloc_parse(fwnode, &ep);
	fwnode_handle_put(fwnode);
	if (ret)
		goto err_nf_cleanup;
	ctx->nr_of_lanes = ep.bus.mipi_csi2.num_data_lanes;
	if (ep.nr_of_link_frequencies)
		ctx->out_link_freq = ep.link_frequencies[0];
	v4l2_fwnode_endpoint_free(&ep);

	fwnode_graph_for_each_endpoint(dev_fwnode(dev), fwnode) {
		struct v4l2_fwnode_endpoint sink_ep = {
			.bus_type = V4L2_MBUS_CSI2_DPHY
		};
		struct icvs_async_input *asc;
		struct icvs_input *in;
		unsigned int port;

		ret = v4l2_fwnode_endpoint_parse(fwnode, &sink_ep);
		if (ret) {
			fwnode_handle_put(fwnode);
			goto err_nf_cleanup;
		}

		port = sink_ep.base.port;
		if (!cvs_csi_is_sink(port))
			continue;
		if (port >= ICVS_CSI_MAX_PADS) {
			dev_warn(dev, "ignoring input port %u\n", port);
			continue;
		}

		in = &ctx->inputs[port];
		in->has_vc = !fwnode_property_read_u32(fwnode,
						       "intel,virtual-channel",
						       &in->vc);

		asc = v4l2_async_nf_add_fwnode_remote(&ctx->notifier, fwnode,
						      struct icvs_async_input);
		if (IS_ERR(asc)) {
			ret = PTR_ERR(asc);
			fwnode_handle_put(fwnode);
			goto err_nf_cleanup;
		}
		asc->pad = port;

		ctx->num_inputs++;
		ctx->num_pads = max(ctx->num_pads, port + 1);
	}

	if (!ctx->num_inputs) {
		ret = -ENODEV;
		goto err_nf_cleanup;
	}

	return 0;

err_nf_cleanup:
	v4l2_async_nf_cleanup(&ctx->notifier);

	return ret;
}

/*
 * Public CSI init/cleanup used by core probe/remove
 */
/**
 * cvs_csi_init - Initialize CSI/V4L2 sub-device side of bridge
 * @ctx: CVS context
 * @dev: Parent device
 * @i2c: I2C client (may be NULL for platform mode)
 *
 * Sets up sub-device, media entity pads, async notifier, controls and
 * registers with the V4L2 framework.
 *
 * Return: 0 on success or negative errno.
 */
int cvs_csi_init(struct icvs *ctx, struct device *dev, struct i2c_client *i2c)
{
	int ret;

	if (i2c) {
		v4l2_i2c_subdev_init(&ctx->subdev, i2c, &cvs_csi_subdev_ops);
	} else {
		v4l2_subdev_init(&ctx->subdev, &cvs_csi_subdev_ops);
		ctx->subdev.dev = dev;
	}

	ctx->subdev.internal_ops = &cvs_csi_internal_ops;
	v4l2_set_subdevdata(&ctx->subdev, ctx);
	ctx->subdev.flags = V4L2_SUBDEV_FL_HAS_DEVNODE;
	ctx->subdev.entity.ops = &cvs_csi_entity_ops;
	snprintf(ctx->subdev.name, sizeof(ctx->subdev.name), "Intel CVS");

	ret = cvs_csi_parse_firmware(ctx);
	if (ret)
		return ret;

	/* several sensors, one at a time: a video multiplexer */
	ctx->subdev.entity.function = ctx->num_inputs > 1 ?
				      MEDIA_ENT_F_VID_MUX :
				      MEDIA_ENT_F_VID_IF_BRIDGE;

	ret = cvs_csi_init_controls(ctx);
	if (ret)
		goto err_nf_cleanup;

	for (unsigned int i = 0; i < ctx->num_pads; i++)
		ctx->pads[i].flags = cvs_csi_is_sink(i) ? MEDIA_PAD_FL_SINK :
							  MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&ctx->subdev.entity, ctx->num_pads,
				     ctx->pads);
	if (ret)
		goto err_ctrl_cleanup;

	ret = v4l2_async_nf_register(&ctx->notifier);
	if (ret)
		goto err_entity_cleanup;

	ctx->subdev.state_lock = ctx->ctrl_handler.lock;
	ret = v4l2_subdev_init_finalize(&ctx->subdev);
	if (ret)
		goto err_nf_unreg;

	ret = v4l2_async_register_subdev(&ctx->subdev);
	if (ret)
		goto err_subdev_cleanup;

	dev_info(dev, "%u input%s, %u output lanes%s\n", ctx->num_inputs,
		 ctx->num_inputs > 1 ? "s" : "", ctx->nr_of_lanes,
		 ctx->out_link_freq ? ", own link frequency" : "");

	return 0;

err_subdev_cleanup:
	v4l2_subdev_cleanup(&ctx->subdev);
err_nf_unreg:
	v4l2_async_nf_unregister(&ctx->notifier);
err_entity_cleanup:
	media_entity_cleanup(&ctx->subdev.entity);
err_ctrl_cleanup:
	v4l2_ctrl_handler_free(&ctx->ctrl_handler);
err_nf_cleanup:
	v4l2_async_nf_cleanup(&ctx->notifier);

	return ret;
}

/**
 * cvs_csi_remove - Cleanup CSI/V4L2 sub-device
 * @ctx: CVS context
 */
void cvs_csi_remove(struct icvs *ctx)
{
	v4l2_async_nf_unregister(&ctx->notifier);
	v4l2_async_nf_cleanup(&ctx->notifier);
	for (unsigned int i = 0; i < ctx->num_pads; i++)
		if (ctx->inputs[i].pm_link) {
			device_link_del(ctx->inputs[i].pm_link);
			ctx->inputs[i].pm_link = NULL;
		}
	v4l2_ctrl_handler_free(&ctx->ctrl_handler);
	v4l2_async_unregister_subdev(&ctx->subdev);
	v4l2_subdev_cleanup(&ctx->subdev);
	media_entity_cleanup(&ctx->subdev.entity);
}

MODULE_AUTHOR("Miguel Vadillo <miguel.vadillo@intel.com>");
MODULE_DESCRIPTION("CSI/V4L2 support for Intel Vision Sensing Controller");
MODULE_LICENSE("GPL");
