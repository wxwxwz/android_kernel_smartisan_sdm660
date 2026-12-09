// SPDX-License-Identifier: GPL-2.0-only
/* Seed fbdev from the bootloader image after the normal MDSS cold reset. */
#include <linux/crc32.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_address.h>

#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>

#include "mdp5_kms.h"

#define OSBORN_WIDTH 1080
#define OSBORN_HEIGHT 2160
#define LOGO_WIDTH 228
#define LOGO_HEIGHT 228
#define LOGO_LEFT ((OSBORN_WIDTH - LOGO_WIDTH) / 2)

/*
 * Osborn 4.1.0 XBL, image volume logo1.bmp, 228x228 BGR24. Verify the
 * whole RGB picture before copying the verified rectangle from reserved RAM.
 * The CRC is over top-down B,G,R,0 pixels, excluding firmware alpha.
 */
static int find_firmware_logo(const __le32 *scanout)
{
	__le32 row[LOGO_WIDTH];
	unsigned int x, y, top;
	const __le32 *src;

	for (top = 0; top <= OSBORN_HEIGHT - LOGO_HEIGHT; top++) {
		u32 crc = ~0U;

		src = scanout + (top + 50) * OSBORN_WIDTH + LOGO_LEFT;
		if ((le32_to_cpu(src[45]) & 0xffffff) != 0xd3d3d3 ||
		    (le32_to_cpu(src[120]) & 0xffffff) != 0x707070)
			continue;
		for (y = 0; y < LOGO_HEIGHT; y++) {
			src = scanout + (top + y) * OSBORN_WIDTH + LOGO_LEFT;
			for (x = 0; x < LOGO_WIDTH; x++)
				row[x] = src[x] & cpu_to_le32(0x00ffffff);
			crc = crc32_le(crc, row, sizeof(row));
		}
		if ((crc ^ ~0U) == 0xb8d372e3)
			return top;
	}
	return -ENOENT;
}


void mdp5_seed_fbdev(struct msm_kms *kms, struct drm_framebuffer *fb,
		     void *dst, size_t size)
{
	struct mdp5_kms *mdp = to_mdp5_kms(to_mdp_kms(kms));
	struct device *dev = &mdp->pdev->dev;
	struct device_node *node;
	struct resource mem;
	const __le32 *src;
	unsigned int x, y, pages, page;
	size_t frame;
	u32 nonblack = 0;
	int top, ret;

	if (!of_machine_is_compatible("smartisan,osborn") || mdp->splash_seeded)
		return;
	node = of_parse_phandle(dev->of_node, "smartisan,splash-region", 0);
	if (!node)
		return;
	ret = of_property_read_bool(node, "no-map") ? of_address_to_resource(node, 0, &mem) : -EINVAL;
	of_node_put(node);
	/* XBL reservation. The first frame ends well below the final DFPS page. */
	if (ret || mem.start != 0x9d400000 || resource_size(&mem) != 0x02400000) {
		dev_info(dev, "ABL splash skipped: invalid reserved framebuffer\n");
		return;
	}

	if (fb->width != OSBORN_WIDTH || fb->height < OSBORN_HEIGHT ||
	    fb->format->format != DRM_FORMAT_XRGB8888 || fb->pitches[0] < OSBORN_WIDTH * 4) {
		dev_info(dev, "ABL splash skipped: fbdev %ux%u format=%p4cc pitch=%u\n",
			 fb->width, fb->height, &fb->format->format, fb->pitches[0]);
		return;
	}
	frame = (size_t)OSBORN_HEIGHT * fb->pitches[0];
	pages = min_t(size_t, min(fb->height / OSBORN_HEIGHT, 2U), size / frame);
	if (!pages) {
		dev_info(dev, "ABL splash skipped: short fbdev allocation %zu\n", size);
		return;
	}
	/* Stock VIG0 scanout is 1080x2160, 4320 bytes/row, B,G,R,A bytes. */
	src = memremap(mem.start, OSBORN_WIDTH * OSBORN_HEIGHT * 4, MEMREMAP_WC);
	if (!src) {
		dev_info(dev, "ABL splash skipped: cannot map firmware framebuffer\n");
		return;
	}
	top = find_firmware_logo(src);
	if (top < 0) {
		dev_info(dev, "ABL splash skipped: no verified XBL logo at %pa\n", &mem.start);
		memunmap((void *)src);
		return;
	}
	memset(dst, 0, frame);
	for (y = 0; y < LOGO_HEIGHT; y++) {
		const __le32 *from = src + (top + y) * OSBORN_WIDTH + LOGO_LEFT;
		__le32 *to = (__le32 *)((u8 *)dst + (top + y) * fb->pitches[0]) + LOGO_LEFT;

		memcpy(to, from, LOGO_WIDTH * sizeof(*to));
		for (x = 0; x < LOGO_WIDTH; x++)
			nonblack += !!(le32_to_cpu(to[x]) & 0xffffff);
	}
	memunmap((void *)src);
	for (page = 1; page < pages; page++)
		memcpy((u8 *)dst + page * frame, dst, frame);
	mdp->splash_seeded = true;
	dev_info(dev, "ABL splash copied verified XBL logo x=%u y=%d addr=%pa src_pitch=%u dst=%p4cc dst_pitch=%u pages=%u nonblack=%u\n",
		 LOGO_LEFT, top, &mem.start, OSBORN_WIDTH * 4, &fb->format->format,
		 fb->pitches[0], pages, nonblack);
}
