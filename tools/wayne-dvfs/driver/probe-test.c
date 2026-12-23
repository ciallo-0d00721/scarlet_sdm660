// SPDX-License-Identifier: GPL-2.0-only
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/module.h>
#include "wayne-handoff.h"
static int __init test_init(void)
{
	int n = 0;
	if (wayne_handoff_check(WAYNE_SAW) != -EPROBE_DEFER)
		return -EINVAL;
	n++;
	if (wayne_handoff_check(WAYNE_CPR) != -EAGAIN)
		return -EINVAL;
	n++;
	if (wayne_handoff_check(WAYNE_OSM) != -EAGAIN)
		return -EINVAL;
	n++;
	if (wayne_handoff_commit_check() != -EAGAIN)
		return -EINVAL;
	n++;
	if (wayne_handoff_complete() != -EAGAIN)
		return -EINVAL;
	n++;
	pr_info("TRANSITION26 absent-hardware checks=%d failures=0\n", n);
	return 0;
}
static void __exit test_exit(void) {}
module_init(test_init);
module_exit(test_exit);
MODULE_LICENSE("GPL");
