/* SPDX-License-Identifier: GPL-2.0 */
/*
 *  include/linux/amba/mmci.h
 */
#ifndef AMBA_MMCI_H
#define AMBA_MMCI_H

#include <linux/mmc/host.h>
#include <linux/mmc/card.h>
#include <linux/mmc/sdio_func.h>

struct embedded_sdio_data {
	struct sdio_cis cis;
	struct sdio_cccr cccr;
	struct sdio_embedded_func *funcs;
	int num_funcs;
};

/**
 * struct mmci_platform_data - platform configuration for the MMCI
 * (also known as PL180) block.
 * @ocr_mask: available voltages on the 4 pins from the block, this
 * is ignored if a regulator is used, see the MMC_VDD_* masks in
 * mmc/host.h
 * @embedded_sdio: Optional board-supplied SDIO function table.
 * @status: if no GPIO line was given to the block in this function will
 * be called to determine whether a card is present in the MMC slot or not
 */
struct mmci_platform_data {
	unsigned int ocr_mask;
	unsigned int (*status)(struct device *);
	struct embedded_sdio_data *embedded_sdio;
};

#endif
