// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2012-2017 Qualcomm Atheros, Inc.
 * Copyright (c) 2017, The Linux Foundation. All rights reserved.
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <linux/device.h>
#include <linux/etherdevice.h>
#include <linux/of.h>
#include <linux/sysfs.h>

#include "wil6210.h"
#include "wmi.h"

int wil_set_tt_cfg(struct wil6210_priv *wil, struct wmi_tt_data *tt_data)
{
	int rc;
	struct wmi_set_thermal_throttling_cfg_cmd cmd = {
		.tt_data = *tt_data,
	};
	struct {
		struct wmi_cmd_hdr wmi;
		struct wmi_set_thermal_throttling_cfg_event evt;
	} __packed reply = {};

	if (!test_bit(WMI_FW_CAPABILITY_THERMAL_THROTTLING,
		      wil->fw_capabilities))
		return -EOPNOTSUPP;

	reply.evt.status = WMI_FW_STATUS_FAILURE;
	rc = wmi_call(wil, WMI_SET_THERMAL_THROTTLING_CFG_CMDID, 0, &cmd,
		      sizeof(cmd), WMI_SET_THERMAL_THROTTLING_CFG_EVENTID,
		      &reply, sizeof(reply), 100);
	if (rc) {
		wil_err(wil, "failed to set thermal throttling\n");
		return rc;
	}
	if (reply.evt.status) {
		wil_err(wil, "set thermal throttling failed, error %d\n",
			reply.evt.status);
		return -EIO;
	}

	wil->tt_data = *tt_data;
	wil->tt_data_set = true;

	return 0;
}

static int wmi_get_tt_cfg(struct wil6210_priv *wil, struct wmi_tt_data *tt_data)
{
	int rc;
	struct {
		struct wmi_cmd_hdr wmi;
		struct wmi_get_thermal_throttling_cfg_event evt;
	} __packed reply = {};

	if (!test_bit(WMI_FW_CAPABILITY_THERMAL_THROTTLING,
		      wil->fw_capabilities))
		return -EOPNOTSUPP;

	rc = wmi_call(wil, WMI_GET_THERMAL_THROTTLING_CFG_CMDID, 0, NULL, 0,
		      WMI_GET_THERMAL_THROTTLING_CFG_EVENTID, &reply,
		      sizeof(reply), 100);
	if (rc) {
		wil_err(wil, "failed to get thermal throttling\n");
		return rc;
	}

	if (tt_data)
		*tt_data = reply.evt.tt_data;

	return 0;
}

static int wmi_link_maintain_cfg_write(struct wil6210_priv *wil,
				       const u8 *addr, bool fst_link_loss)
{
	int rc;
	int cid = wil_find_cid(wil, 0, addr);
	u32 cfg_type;
	struct wmi_link_maintain_cfg_write_cmd cmd = {};
	struct {
		struct wmi_cmd_hdr wmi;
		struct wmi_link_maintain_cfg_write_done_event evt;
	} __packed reply = {};

	if (cid < 0)
		return cid;
	if (wil->sta[cid].status != wil_sta_connected)
		return -ENOTCONN;

	switch (wil->main_ndev->ieee80211_ptr->iftype) {
	case NL80211_IFTYPE_STATION:
		cfg_type = fst_link_loss ?
			   WMI_LINK_MAINTAIN_CFG_TYPE_DEFAULT_FST_STA :
			   WMI_LINK_MAINTAIN_CFG_TYPE_DEFAULT_NORMAL_STA;
		break;
	case NL80211_IFTYPE_AP:
		cfg_type = fst_link_loss ?
			   WMI_LINK_MAINTAIN_CFG_TYPE_DEFAULT_FST_AP :
			   WMI_LINK_MAINTAIN_CFG_TYPE_DEFAULT_NORMAL_AP;
		break;
	default:
		wil_err(wil, "Unsupported for iftype %d", wil->main_ndev->ieee80211_ptr->iftype);
		return -EINVAL;
	}

	wil_dbg_misc(wil, "Setting cid:%d with cfg_type:%d\n", cid, cfg_type);

	cmd.cfg_type = cpu_to_le32(cfg_type);
	cmd.cid = cpu_to_le32(cid);

	reply.evt.status = cpu_to_le32(WMI_FW_STATUS_FAILURE);

	/* OS105 firmware predates the trailing disconnect_timeout field. */
	static_assert(offsetof(struct wmi_link_maintain_cfg_write_cmd,
			       lm_cfg.disconnect_timeout) == 44);
	rc = wmi_call(wil, WMI_LINK_MAINTAIN_CFG_WRITE_CMDID, 0,
		      &cmd, offsetof(struct wmi_link_maintain_cfg_write_cmd,
				     lm_cfg.disconnect_timeout),
		      WMI_LINK_MAINTAIN_CFG_WRITE_DONE_EVENTID, &reply,
		      sizeof(reply), 250);
	if (rc) {
		wil_err(wil, "Failed to %s FST link loss",
			fst_link_loss ? "enable" : "disable");
	} else if (!reply.evt.status && le32_to_cpu(reply.evt.cid) == cid) {
		wil->sta[cid].fst_link_loss = fst_link_loss;
	} else {
		wil_err(wil, "WMI_LINK_MAINTAIN_CFG_WRITE_CMDID returned status %d\n",
			le32_to_cpu(reply.evt.status));
		rc = -EINVAL;
	}
	return rc;
}



static ssize_t
wil_ftm_txrx_offset_sysfs_show(struct device *dev,
			       struct device_attribute *attr,
			       char *buf)
{
	struct wil6210_priv *wil = dev_get_drvdata(dev);
	struct {
		struct wmi_cmd_hdr wmi;
		struct wmi_tof_get_tx_rx_offset_event evt;
	} __packed reply;
	int rc;
	ssize_t len;

	guard(mutex)(&wil->mutex);

	if (!test_bit(WMI_FW_CAPABILITY_FTM, wil->fw_capabilities))
		return -EOPNOTSUPP;

	memset(&reply, 0, sizeof(reply));
	reply.evt.status = WMI_FW_STATUS_FAILURE;
	rc = wmi_call(wil, WMI_TOF_GET_TX_RX_OFFSET_CMDID, 0, NULL, 0,
		      WMI_TOF_GET_TX_RX_OFFSET_EVENTID,
		      &reply, sizeof(reply), 100);
	if (rc < 0)
		return rc;
	if (reply.evt.status) {
		wil_err(wil, "get_tof_tx_rx_offset failed, error %d\n",
			reply.evt.status);
		return -EIO;
	}
	len = sysfs_emit(buf, "%u %u\n",
		       le32_to_cpu(reply.evt.tx_offset),
		       le32_to_cpu(reply.evt.rx_offset));
	return len;
}

static ssize_t
wil_ftm_txrx_offset_sysfs_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct wil6210_priv *wil = dev_get_drvdata(dev);
	struct wmi_tof_set_tx_rx_offset_cmd cmd;
	struct {
		struct wmi_cmd_hdr wmi;
		struct wmi_tof_set_tx_rx_offset_event evt;
	} __packed reply;
	unsigned int tx_offset, rx_offset;
	int rc;

	guard(mutex)(&wil->mutex);

	if (sscanf(buf, "%u %u", &tx_offset, &rx_offset) != 2)
		return -EINVAL;

	if (!test_bit(WMI_FW_CAPABILITY_FTM, wil->fw_capabilities))
		return -EOPNOTSUPP;

	memset(&cmd, 0, sizeof(cmd));
	cmd.tx_offset = cpu_to_le32(tx_offset);
	cmd.rx_offset = cpu_to_le32(rx_offset);
	memset(&reply, 0, sizeof(reply));
	reply.evt.status = WMI_FW_STATUS_FAILURE;
	rc = wmi_call(wil, WMI_TOF_SET_TX_RX_OFFSET_CMDID, 0, &cmd,
		      sizeof(cmd),
		      WMI_TOF_SET_TX_RX_OFFSET_EVENTID,
		      &reply, sizeof(reply), 100);
	if (rc < 0)
		return rc;
	if (reply.evt.status) {
		wil_err(wil, "set_tof_tx_rx_offset failed, error %d\n",
			reply.evt.status);
		return -EIO;
	}
	return count;
}

static DEVICE_ATTR(ftm_txrx_offset, 0644,
		   wil_ftm_txrx_offset_sysfs_show,
		   wil_ftm_txrx_offset_sysfs_store);

static ssize_t
wil_tt_sysfs_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct wil6210_priv *wil = dev_get_drvdata(dev);
	ssize_t len;
	struct wmi_tt_data tt_data;
	int i, rc;

	guard(mutex)(&wil->mutex);

	rc = wmi_get_tt_cfg(wil, &tt_data);
	if (rc)
		return rc;

	len = sysfs_emit(buf, "    high      max       critical\n");

	len += sysfs_emit_at(buf, len, "bb: ");
	if (tt_data.bb_enabled)
		for (i = 0; i < WMI_NUM_OF_TT_ZONES; ++i)
			len += sysfs_emit_at(buf, len,
					"%03d-%03d   ",
					tt_data.bb_zones[i].temperature_high,
					tt_data.bb_zones[i].temperature_low);
	else
		len += sysfs_emit_at(buf, len, "* disabled *");
	len += sysfs_emit_at(buf, len, "\nrf: ");
	if (tt_data.rf_enabled)
		for (i = 0; i < WMI_NUM_OF_TT_ZONES; ++i)
			len += sysfs_emit_at(buf, len,
					"%03d-%03d   ",
					tt_data.rf_zones[i].temperature_high,
					tt_data.rf_zones[i].temperature_low);
	else
		len += sysfs_emit_at(buf, len, "* disabled *");
	len += sysfs_emit_at(buf, len, "\n");

	return len;
}

static ssize_t
wil_tt_sysfs_store(struct device *dev, struct device_attribute *attr,
		   const char *buf, size_t count)
{
	struct wil6210_priv *wil = dev_get_drvdata(dev);
	int i, rc = -EINVAL;
	char *token, *dupbuf, *tmp;
	struct wmi_tt_data tt_data = {
		.bb_enabled = 0,
		.rf_enabled = 0,
	};

	guard(mutex)(&wil->mutex);

	tmp = kmemdup_nul(buf, count, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;
	dupbuf = tmp;

	/* Format for writing is 12 unsigned bytes separated by spaces:
	 * <bb_z1_h> <bb_z1_l> <bb_z2_h> <bb_z2_l> <bb_z3_h> <bb_z3_l> \
	 * <rf_z1_h> <rf_z1_l> <rf_z2_h> <rf_z2_l> <rf_z3_h> <rf_z3_l>
	 * To disable thermal throttling for bb or for rf, use 0 for all
	 * its six set points.
	 */

	/* bb */
	for (i = 0; i < WMI_NUM_OF_TT_ZONES; ++i) {
		token = strsep(&dupbuf, " ");
		if (!token)
			goto out;
		if (kstrtou8(token, 0, &tt_data.bb_zones[i].temperature_high))
			goto out;
		token = strsep(&dupbuf, " ");
		if (!token)
			goto out;
		if (kstrtou8(token, 0, &tt_data.bb_zones[i].temperature_low))
			goto out;

		if (tt_data.bb_zones[i].temperature_high > 0 ||
		    tt_data.bb_zones[i].temperature_low > 0)
			tt_data.bb_enabled = 1;
	}
	/* rf */
	for (i = 0; i < WMI_NUM_OF_TT_ZONES; ++i) {
		token = strsep(&dupbuf, " ");
		if (!token)
			goto out;
		if (kstrtou8(token, 0, &tt_data.rf_zones[i].temperature_high))
			goto out;
		token = strsep(&dupbuf, " ");
		if (!token)
			goto out;
		if (kstrtou8(token, 0, &tt_data.rf_zones[i].temperature_low))
			goto out;

		if (tt_data.rf_zones[i].temperature_high > 0 ||
		    tt_data.rf_zones[i].temperature_low > 0)
			tt_data.rf_enabled = 1;
	}

	rc = wil_set_tt_cfg(wil, &tt_data);
	if (rc)
		goto out;

	rc = count;
out:
	kfree(tmp);
	return rc;
}

static DEVICE_ATTR(thermal_throttling, 0644,
		   wil_tt_sysfs_show, wil_tt_sysfs_store);

static ssize_t
wil_fst_link_loss_sysfs_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct wil6210_priv *wil = dev_get_drvdata(dev);
	ssize_t len = 0;
	int i;

	guard(mutex)(&wil->mutex);

	for (i = 0; i < wil->max_assoc_sta; i++)
		if (!wil->sta[i].mid && wil->sta[i].status == wil_sta_connected)
			len += sysfs_emit_at(buf, len,
					"[%d] %pM %s\n", i, wil->sta[i].addr,
					wil->sta[i].fst_link_loss ?
					"On" : "Off");

	return len;
}

static ssize_t
wil_fst_link_loss_sysfs_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct wil6210_priv *wil = dev_get_drvdata(dev);
	u8 addr[ETH_ALEN];
	char *token, *dupbuf, *tmp;
	int rc = -EINVAL;
	bool fst_link_loss;

	guard(mutex)(&wil->mutex);

	tmp = kmemdup_nul(buf, count, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;

	dupbuf = tmp;

	token = strsep(&dupbuf, " ");
	if (!token)
		goto out;

	if (!dupbuf || strlen(token) != 17 || !mac_pton(token, addr) ||
	    kstrtobool(dupbuf, &fst_link_loss))
		goto out;

	wil_dbg_misc(wil, "set [%pM] with %d\n", addr, fst_link_loss);

	rc = wmi_link_maintain_cfg_write(wil, addr, fst_link_loss);
	if (!rc)
		rc = count;

out:
	kfree(tmp);
	return rc;
}

static DEVICE_ATTR(fst_link_loss, 0644,
		   wil_fst_link_loss_sysfs_show,
		   wil_fst_link_loss_sysfs_store);

static struct attribute *wil6210_sysfs_entries[] = {
	&dev_attr_ftm_txrx_offset.attr,
	&dev_attr_thermal_throttling.attr,
	&dev_attr_fst_link_loss.attr,
	NULL
};

static struct attribute_group wil6210_attribute_group = {
	.name = "wil6210",
	.attrs = wil6210_sysfs_entries,
};

void wil6210_sysfs_init(struct wil6210_priv *wil)
{
	struct device *dev = wil_to_dev(wil);
	int err;

	if (!of_machine_is_compatible("smartisan,osborn"))
		return;

	err = sysfs_create_group(&dev->kobj, &wil6210_attribute_group);
	if (err)
		wil_err(wil, "failed to create sysfs group: %d\n", err);
	else
		wil->osborn_sysfs = true;
}

void wil6210_sysfs_remove(struct wil6210_priv *wil)
{
	if (wil->osborn_sysfs)
		sysfs_remove_group(&wil_to_dev(wil)->kobj, &wil6210_attribute_group);
}
