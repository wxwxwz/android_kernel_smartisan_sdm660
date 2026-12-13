/*
 * Copyright (C) 2013 Red Hat
 * Author: Rob Clark <robdclark@gmail.com>
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 as published by
 * the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program.  If not, see <http://www.gnu.org/licenses/>.
 */


#ifndef _OSBORN_MSM_DRM_H
#define _OSBORN_MSM_DRM_H

/* Osborn wire declarations only. Check driver capabilities before use. */
#include <drm/msm_drm.h>
#include <drm/sde_drm.h>


#define  OSBORN44_DRM_MODE_FLAG_SEAMLESS			(1<<19)

#define OSBORN44_DRM_MODE_FB_SECURE	(1<<2) /* for secure framebuffers */

/**
 * struct osborn44_drm_msm_event_req - Payload to event enable/disable ioctls.
 * @object_id: DRM object id. Ex: for crtc pass crtc id.
 * @object_type: DRM object type. Ex: for crtc set it to DRM_MODE_OBJECT_CRTC.
 * @event: Event for which notification is being enabled/disabled.
 *         Ex: for Histogram set - OSBORN44_DRM_EVENT_HISTOGRAM.
 * @client_context: Opaque pointer that will be returned during event response
 *                  notification.
 * @index: Object index(ex: crtc index), optional for user-space to set.
 *         Driver will override value based on object_id and object_type.
 */
struct osborn44_drm_msm_event_req {
	__u32 object_id;
	__u32 object_type;
	__u32 event;
	__u64 client_context;
	__u32 index;
};

/**
 * struct osborn44_drm_msm_event_resp - payload returned when read is called for
 *                            custom notifications.
 * @base: Event type and length of complete notification payload.
 * @info: Contains information about DRM that which raised this event.
 * @data: Custom payload that driver returns for event type.
 *        size of data = base.length - (sizeof(base) + sizeof(info))
 */
struct osborn44_drm_msm_event_resp {
	struct drm_event base;
	struct osborn44_drm_msm_event_req info;
	__u8 data[];
};


#define OSBORN44_DRM_SDE_WB_CONFIG              0x08
#define OSBORN44_DRM_MSM_REGISTER_EVENT         0x09
#define OSBORN44_DRM_MSM_DEREGISTER_EVENT       0x0A
#define OSBORN44_DRM_MSM_NUM_IOCTLS             0x0B

/**
 * Currently DRM framework supports only VSYNC event.
 * Starting the custom events at 0xff to provide space for DRM
 * framework to add new events.
 */
#define OSBORN44_DRM_EVENT_HISTOGRAM 0xff
#define OSBORN44_DRM_EVENT_AD 0x100

#define OSBORN44_DRM_IOCTL_SDE_WB_CONFIG \
	DRM_IOW((DRM_COMMAND_BASE + OSBORN44_DRM_SDE_WB_CONFIG), struct sde_drm_wb_cfg)
#define OSBORN44_DRM_IOCTL_MSM_REGISTER_EVENT   DRM_IOW((DRM_COMMAND_BASE + \
			OSBORN44_DRM_MSM_REGISTER_EVENT), struct osborn44_drm_msm_event_req)
#define OSBORN44_DRM_IOCTL_MSM_DEREGISTER_EVENT DRM_IOW((DRM_COMMAND_BASE + \
			OSBORN44_DRM_MSM_DEREGISTER_EVENT), struct osborn44_drm_msm_event_req)

#endif
