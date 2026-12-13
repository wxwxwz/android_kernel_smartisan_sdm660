/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Smartisan U3ProKernel qpnp-fg-gen3.c and qpnp-smb2.c charging policy.
 * Inputs: tenths of degrees C and microvolts. No hardware access here.
 */
#ifndef _OSBORN_CHARGE_POLICY_H
#define _OSBORN_CHARGE_POLICY_H

enum osborn_jeita {
	OSBORN_COLD, OSBORN_COOL, OSBORN_NORMAL, OSBORN_WARM, OSBORN_HOT,
};

struct osborn_charge_caps {
	unsigned int fcc_ua;
	bool inhibit;
	enum osborn_jeita state;
};

static inline enum osborn_jeita osborn_jeita_next(enum osborn_jeita last, int decic)
{
	/* The stock software state machine uses integer degrees. Hard limits
	 * remain independently controlled by the FG/PMIC hardware.
	 */
	int t = decic / 10;

	if (t >= 60)
		return OSBORN_HOT;
	if (t > 45)
		return last == OSBORN_HOT && t > 58 ? OSBORN_HOT : OSBORN_WARM;
	if (t > 15) {
		if (last == OSBORN_WARM && t > 43)
			return OSBORN_WARM;
		return last == OSBORN_COOL && t < 17 ? OSBORN_COOL : OSBORN_NORMAL;
	}
	if (t > 0)
		return last == OSBORN_COLD && t < 2 ? OSBORN_COLD : OSBORN_COOL;
	return OSBORN_COLD;
}

static inline struct osborn_charge_caps
osborn_charge_caps(enum osborn_jeita last, int temp, int ocv, bool valid)
{
	struct osborn_charge_caps c = {
		.state = osborn_jeita_next(last, temp),
		.fcc_ua = ocv >= 4095000 ? 2400000 : 3400000,
		.inhibit = !valid,
	};

	if (c.state == OSBORN_COLD || c.state == OSBORN_HOT)
		c.inhibit = true;
	else if (c.state == OSBORN_COOL)
		c.fcc_ua = 700000;
	else if (c.state == OSBORN_WARM) {
		c.fcc_ua = 1700000;
		c.inhibit |= ocv > 4095000;
	}
	return c;
}
#endif
