/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_PIPE_ADAPT_H
#define _LINUX_PIPE_ADAPT_H

#include <linux/types.h>

struct pipe_inode_info;

/**
 * struct pipe_adapt_state - adaptive state owned by one pipe
 * @user_set: a successful F_SETPIPE_SZ permanently opted this pipe out
 *
 * Protected by pipe->mutex. Statistics resets must preserve user_set.
 */
struct pipe_adapt_state {
	bool user_set;
};

/**
 * struct pipe_adapt_config - consistent snapshot of adaptive controls
 * @enabled: whether future automatic requests may run
 * @min_pages: minimum automatic capacity, in buffer slots
 * @max_pages: maximum automatic capacity, in buffer slots
 *
 * Bounds are powers of two and min_pages <= max_pages. A slot represents
 * PAGE_SIZE bytes of capacity, not a resident page or an occupied slot.
 */
struct pipe_adapt_config {
	unsigned int enabled;
	unsigned int min_pages;
	unsigned int max_pages;
};

void pipe_adapt_get_config(struct pipe_adapt_config *config);
bool pipe_adapt_allowed_locked(struct pipe_inode_info *pipe);
unsigned int pipe_adapt_constrain(struct pipe_inode_info *pipe,
				 unsigned int requested_slots);
int pipe_adapt_apply_locked(struct pipe_inode_info *pipe,
			    unsigned int requested_slots);

#endif /* _LINUX_PIPE_ADAPT_H */
