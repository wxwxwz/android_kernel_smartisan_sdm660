/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ONESHOT_INTERNAL_H
#define ONESHOT_INTERNAL_H

struct sync_file;
struct oneshot_sync_timeline;
void oneshot_file_closed(struct sync_file *sync);
int oneshot_signal_fd(struct oneshot_sync_timeline *timeline, int fd);

#endif
