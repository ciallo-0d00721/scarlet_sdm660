// SPDX-License-Identifier: GPL-2.0-only
/* Source-backed cold OSM transition, not a physical voltage/frequency hold. */
#include <linux/errno.h>
#include <linux/mutex.h>
#include <linux/io.h>
#include <linux/of_address.h>
#include <linux/cpu.h>
#include "wayne-handoff.h"
#include "guard-core.h"

static DEFINE_MUTEX(lock);
static struct wayne_guard_state state;
static void __iomem *osm[2];
static void __iomem *seq[2];
static unsigned int enabled;

/* SCM IO returning success is the upstream write contract. Direct and
 * SCM reads of this secure sequencer return zero even immediately after
 * a successful write on Wayne (seq31). Do not infer missing microcode
 * or compare protected program RAM against vendor arrays here. */
static int verify_locked(void)
{
	unsigned int i;
	if (state.error)
		return state.error;
	if (!osm[0] || !osm[1])
		return -EPROBE_DEFER;
	if (num_online_cpus() != 8)
		return -EBUSY;
	for (i = 0; i < 2; i++) {
		/* REG_PERF_STATE is a request, never a voltage/frequency reading. */
		if (readl(osm[i] + 4) != !!(enabled & BIT(i)) ||
		    readl(osm[i] + 0xf10) != 0)
			return state.error = -EBUSY;
	}
	state.active = 1;
	return 0;
}

int wayne_handoff_check(enum wayne_handoff_stage stage)
{
	int ret;
	mutex_lock(&lock);
	ret = wayne_guard_stage(&state, stage);
	if (!ret)
		ret = verify_locked();
	mutex_unlock(&lock);
	return ret;
}
EXPORT_SYMBOL_GPL(wayne_handoff_check);

int wayne_handoff_mark(enum wayne_handoff_stage stage, unsigned int domain)
{
	int ret;
	mutex_lock(&lock);
	ret = verify_locked();
	if (!ret)
		ret = wayne_guard_mark(&state, stage, domain);
	mutex_unlock(&lock);
	return ret;
}
EXPORT_SYMBOL_GPL(wayne_handoff_mark);

int wayne_handoff_commit_check(void)
{
	int ret;
	mutex_lock(&lock);
	ret = wayne_guard_commit(&state);
	if (!ret)
		ret = verify_locked();
	mutex_unlock(&lock);
	return ret;
}
EXPORT_SYMBOL_GPL(wayne_handoff_commit_check);

int wayne_handoff_enable(unsigned int domain)
{
	int ret;
	mutex_lock(&lock);
	ret = wayne_guard_commit(&state);
	if (!ret && (domain > 1 || enabled != (domain ? 1U : 0U)))
		ret = -EINVAL;
	if (!ret) {
		enabled |= BIT(domain);
		ret = verify_locked();
	}
	if (ret && !state.error)
		state.error = ret;
	mutex_unlock(&lock);
	return ret;
}
EXPORT_SYMBOL_GPL(wayne_handoff_enable);

int wayne_handoff_complete(void)
{
	int ret;
	mutex_lock(&lock);
	ret = wayne_guard_commit(&state);
	if (!ret && enabled != 3)
		ret = -EAGAIN;
	if (!ret)
		ret = verify_locked();
	if (!ret)
		state.complete = 1;
	mutex_unlock(&lock);
	return ret;
}
EXPORT_SYMBOL_GPL(wayne_handoff_complete);

int wayne_handoff_fail(int error)
{
	mutex_lock(&lock);
	if (!state.error)
		state.error = error < 0 ? error : -EIO;
	error = state.error;
	mutex_unlock(&lock);
	return error;
}
EXPORT_SYMBOL_GPL(wayne_handoff_fail);

static int __init transition_init(void)
{
	struct device_node *node;
	struct resource resource;
	unsigned int i;
	int ret = 0;
	node = of_find_compatible_node(NULL, NULL, "qcom,sdm660-cpufreq-hw");
	if (!node)
		return 0; /* Generic QEMU: module load, no hardware qualification. */
	for (i = 0; i < 2; i++) {
		ret = of_address_to_resource(node, i, &resource);
		if (ret || resource.start != 0x179c1000 + i * 0x2000 ||
		    resource_size(&resource) != 0x1000) {
			ret = -EINVAL;
			break;
		}
		/* Read-only alias of registers owned by the OSM driver. */
		osm[i] = ioremap(resource.start, resource_size(&resource));
		if (!osm[i]) {
			ret = -ENOMEM;
			break;
		}
		ret = of_address_to_resource(node, i + 2, &resource);
		if (ret || resource.start != 0x179c0000 + i * 0x2000 ||
		    resource_size(&resource) != 0x1000) {
			ret = -EINVAL;
			break;
		}
		seq[i] = ioremap(resource.start, resource_size(&resource));
		if (!seq[i]) {
			ret = -ENOMEM;
			break;
		}
	}
	of_node_put(node);
	if (ret) {
		for (i = 0; i < 2; i++) {
			if (osm[i])
				iounmap(osm[i]);
			osm[i] = NULL;
			if (seq[i])
				iounmap(seq[i]);
			seq[i] = NULL;
		}
	}
	return ret;
}
module_init(transition_init);
/* No module_exit: partially initialized hardware must be reset, not retried. */
MODULE_DESCRIPTION("Wayne cold CPRh/OSM transition interlock");
MODULE_LICENSE("GPL");
