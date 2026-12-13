/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_OSBORN_FIRMWARE_H
#define _LINUX_OSBORN_FIRMWARE_H

#include <linux/errno.h>
#include <linux/firmware.h>

/* Mapping must provide CPU-accessible RAM for the entire request, not MMIO.
 * Keep mapping callbacks and their data alive until completion. The synchronous
 * result is the byte count. Async completion owns a size-only firmware object
 * (release with release_firmware), or receives NULL on failure. The destination
 * belongs to the caller and is unmapped before the callback.
 */
typedef void *(*osborn_fw_map_t)(phys_addr_t addr, size_t size, void *data);
typedef void (*osborn_fw_unmap_t)(void *ptr, size_t size, void *data);

#ifdef CONFIG_OSBORN_FW_BUFFER
int osborn_request_firmware_into_buf(const char *name, struct device *dev,
				    phys_addr_t addr, size_t size,
				    osborn_fw_map_t map, osborn_fw_unmap_t unmap,
				    void *data);
int request_firmware_nowait_into_buf(struct module *module, bool uevent,
				    const char *name, struct device *dev,
				    gfp_t gfp, void *context,
				    void (*cont)(const struct firmware *, void *),
				    phys_addr_t addr, size_t size,
				    osborn_fw_map_t map, osborn_fw_unmap_t unmap,
				    void *data);
#else
static inline int osborn_request_firmware_into_buf(const char *name, struct device *dev,
				    phys_addr_t addr, size_t size,
				    osborn_fw_map_t map, osborn_fw_unmap_t unmap,
				    void *data)
{
	return -EINVAL;
}
static inline int request_firmware_nowait_into_buf(struct module *module, bool uevent,
				    const char *name, struct device *dev,
				    gfp_t gfp, void *context,
				    void (*cont)(const struct firmware *, void *),
				    phys_addr_t addr, size_t size,
				    osborn_fw_map_t map, osborn_fw_unmap_t unmap,
				    void *data)
{
	return -EINVAL;
}
#endif
#endif
