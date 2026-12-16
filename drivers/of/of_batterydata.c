// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2013-2016, The Linux Foundation. All rights reserved. */

#include <linux/array_size.h>
#include <linux/export.h>
#include <linux/limits.h>
#include <linux/math64.h>
#include <linux/of_batterydata.h>
#include <linux/string.h>

/* A non-NULL best_id selects the raw ADC reader's unrestricted search. */
static struct device_node *
of_batterydata_find(const struct device_node *container, int kohm,
		    const char *batt_type, int *best_id)
{
	struct device_node *best = NULL;
	u32 percent = 0, best_delta = U32_MAX;
	int ret;

	if (!container || (kohm < 0 && !batt_type))
		return ERR_PTR(-EINVAL);

	if (!best_id) {
		ret = of_property_read_u32(container, "qcom,batt-id-range-pct", &percent);
		if (ret && ret != -EINVAL)
			return ERR_PTR(-ENXIO);
	}

	for_each_available_child_of_node_scoped(container, child) {
		u32 ids[MAX_BATT_ID_NUM];
		const char *type;
		int n, i;

		if (batt_type) {
			if (!of_property_read_string(child, "qcom,battery-type", &type) &&
			    !strcmp(type, batt_type))
				return of_node_get(child);
			continue;
		}

		n = of_property_count_u32_elems(child, "qcom,batt-id-kohm");
		if (n <= 0 || n > MAX_BATT_ID_NUM ||
		    of_property_read_u32_array(child, "qcom,batt-id-kohm", ids, n))
			continue;

		for (i = 0; i < n; i++) {
			u32 id = ids[i], delta;

			if (id > INT_MAX)
				continue;
			delta = id > kohm ? id - kohm : kohm - id;
			if (delta >= best_delta)
				continue;
			if (!best_id && delta > div_u64((u64)id * percent, 100))
				continue;

			of_node_put(best);
			best = of_node_get(child);
			best_delta = delta;
			if (best_id)
				*best_id = id;
		}
	}

	return best;
}

struct device_node *of_batterydata_get_best_profile(const struct device_node *container,
						    int batt_id_kohm, const char *batt_type)
{
	return of_batterydata_find(container, batt_id_kohm, batt_type, NULL);
}
EXPORT_SYMBOL_GPL(of_batterydata_get_best_profile);

static int read_cells(const struct device_node *node, const char *name,
		      int *values, int count, int cols, int stride)
{
	int i, ret;
	u32 v;

	if (of_property_count_u32_elems(node, name) != count)
		return -EINVAL;
	for (i = 0; i < count; i++) {
		ret = of_property_read_u32_index(node, name, i, &v);
		if (ret)
			return ret;
		/* Temperature and correction cells can be negative. */
		values[(i / cols) * stride + i % cols] = (s32)v;
	}
	return 0;
}

static int of_batterydata_read_lut(const struct device_node *profile, const char *name,
				    int max_cols, int max_rows, int *ncols, int *nrows,
				    int *x, int *y, int *data, bool optional)
{
	struct device_node *node __free(device_node) = of_get_child_by_name(profile, name);
	int cols, rows = 1, ret;

	if (!node)
		return optional ? 0 : -EINVAL;

	cols = of_property_count_u32_elems(node, "qcom,lut-col-legend");
	if (cols <= 0 || cols > max_cols)
		return -EINVAL;
	ret = read_cells(node, "qcom,lut-col-legend", x, cols, cols, cols);
	if (ret)
		return ret;
	if (y && of_property_present(node, "qcom,lut-row-legend")) {
		rows = of_property_count_u32_elems(node, "qcom,lut-row-legend");
		if (rows <= 0 || rows > max_rows)
			return -EINVAL;
		ret = read_cells(node, "qcom,lut-row-legend", y, rows, rows, rows);
		if (ret)
			return ret;
	}

	ret = read_cells(node, "qcom,lut-data", data, rows * cols, cols, max_cols);
	if (ret)
		return ret;
	*ncols = cols;
	if (nrows)
		*nrows = rows;
	return 0;
}

static int of_batterydata_load_battery_data(struct device_node *profile,
					    struct bms_battery_data *data)
{
	struct single_row_lut *fcc = data->fcc_temp_lut;
	struct pc_temp_ocv_lut *ocv = data->pc_temp_ocv_lut;
	struct sf_lut *sf = data->rbatt_sf_lut;
	struct ibat_temp_acc_lut *acc = data->ibat_acc_lut;
	struct {
		const char *prop;
		int *field;
		bool optional;
	} props[] = {
		{ "qcom,default-rbatt-mohm", &data->default_rbatt_mohm },
		{ "qcom,rbatt-capacitive-mohm", &data->rbatt_capacitive_mohm },
		{ "qcom,flat-ocv-threshold-uv", &data->flat_ocv_threshold_uv, true },
		{ "qcom,max-voltage-uv", &data->max_voltage_uv, true },
		{ "qcom,v-cutoff-uv", &data->cutoff_uv, true },
		{ "qcom,chg-term-ua", &data->iterm_ua, true },
		{ "qcom,fastchg-current-ma", &data->fastchg_current_ma, true },
		{ "qcom,fg-cc-cv-threshold-mv", &data->fg_cc_cv_threshold_mv, true },
	};
	int ret, i;
	u32 val;

	if (fcc) {
		ret = of_batterydata_read_lut(profile, "qcom,fcc-temp-lut",
					      MAX_SINGLE_LUT_COLS, 1, &fcc->cols, NULL,
					      fcc->x, NULL, fcc->y, false);
		if (ret)
			return ret;
	}
	if (ocv) {
		ret = of_batterydata_read_lut(profile, "qcom,pc-temp-ocv-lut",
					      PC_TEMP_COLS, PC_TEMP_ROWS, &ocv->cols, &ocv->rows,
					      ocv->temp, ocv->percent, *ocv->ocv, false);
		if (ret)
			return ret;
	}
	if (sf) {
		ret = of_batterydata_read_lut(profile, "qcom,rbatt-sf-lut",
					      PC_CC_COLS, PC_CC_ROWS, &sf->cols, &sf->rows,
					      sf->row_entries, sf->percent, *sf->sf, false);
		if (ret)
			return ret;
	}
	if (acc) {
		ret = of_batterydata_read_lut(profile, "qcom,ibat-acc-lut",
					      ACC_TEMP_COLS, ACC_IBAT_ROWS, &acc->cols, &acc->rows,
					      acc->temp, acc->ibat, *acc->acc, true);
		if (ret)
			return ret;
	}

	ret = of_property_read_string(profile, "qcom,battery-type", &data->battery_type);
	if (ret)
		return ret;
	ret = of_property_read_u32(profile, "qcom,fcc-mah", &data->fcc);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(props); i++) {
		ret = of_property_read_u32(profile, props[i].prop, &val);
		if (ret == -EINVAL && props[i].optional) {
			*props[i].field = -EINVAL;
			continue;
		}
		if (ret)
			return ret;
		*props[i].field = (s32)val;
	}
	return 0;
}

int of_batterydata_read_data(struct device_node *container,
			     struct bms_battery_data *batt_data, int batt_id_uv)
{
	struct device_node *profile __free(device_node) = NULL;
	s64 denom, kohm = 0;
	u32 pullup, vref;
	int ret, id = 0;

	if (!container || !batt_data || batt_id_uv < 0)
		return -EINVAL;
	ret = of_property_read_u32(container, "qcom,rpull-up-kohm", &pullup);
	if (ret)
		return ret;
	ret = of_property_read_u32(container, "qcom,vref-batt-therm", &vref);
	if (ret)
		return ret;

	/* The original ADC reader treats a short or open ID pin as zero. */
	if (batt_id_uv) {
		denom = div64_s64((s64)vref * 1000000, batt_id_uv) - 1000000;
		if (denom < 0)
			return -ERANGE;
		if (denom)
			kohm = div64_s64((s64)pullup * 1000000 + denom / 2, denom);
	}
	if (kohm > INT_MAX)
		return -ERANGE;

	profile = of_batterydata_find(container, kohm, NULL, &id);
	if (IS_ERR(profile))
		return PTR_ERR(no_free_ptr(profile));
	if (!profile)
		return -ENODATA;
	ret = of_batterydata_load_battery_data(profile, batt_data);
	if (!ret)
		batt_data->batt_id_kohm = id;
	return ret;
}
EXPORT_SYMBOL_GPL(of_batterydata_read_data);
