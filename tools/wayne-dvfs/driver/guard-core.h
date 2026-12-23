/* SPDX-License-Identifier: GPL-2.0-only */
/* Pure state machine: production and injected-failure tests use these same
 * decisions. No physical voltage/frequency hold is claimed. */
struct wayne_guard_state {
	unsigned int bits;
	int active, error, complete;
};
#define WAYNE_GUARD_ALL 0x3fU
static int wayne_guard_stage(const struct wayne_guard_state *s, int stage)
{
	if (stage < 0 || stage > 2)
		return -EINVAL;
	if (s->error)
		return s->error;
	if (s->complete)
		return -EALREADY;
	if (stage && (s->bits & 3U) != 3U)
		return -EAGAIN;
	return 0;
}
static int wayne_guard_mark(struct wayne_guard_state *s, int stage,
			    unsigned int domain)
{
	unsigned int bit;
	int ret = wayne_guard_stage(s, stage);
	if (ret)
		return ret;
	if (domain > 1)
		return -EINVAL;
	/* CPRh threads are gold=0/silver=1; OSM is silver=0/gold=1. */
	if (stage == 2 && !(s->bits & (1U << (2 + (domain ^ 1)))))
		return -EAGAIN;
	bit = 1U << (stage * 2 + domain);
	if (s->bits & bit)
		return -EALREADY;
	s->bits |= bit;
	return 0;
}
static int wayne_guard_commit(const struct wayne_guard_state *s)
{
	int ret = wayne_guard_stage(s, 2);
	if (ret)
		return ret;
	return s->active && s->bits == WAYNE_GUARD_ALL ? 0 : -EAGAIN;
}
