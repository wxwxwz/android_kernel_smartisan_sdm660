/* SPDX-License-Identifier: GPL-2.0-only */
/* Socket accounting for Osborn, based on xt_qtaguid (C) 2011 Google, Inc. */
#ifndef __XT_QTAGUID_PRINT_H__
#define __XT_QTAGUID_PRINT_H__

#include <linux/seq_file.h>
#include "xt_qtaguid_internal.h"

void pp_stats_header(struct seq_file *m);
void pp_stats_line(struct seq_file *m, struct tag_stat *entry, unsigned int index, int set);

#endif
