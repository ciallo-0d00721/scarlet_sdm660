/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _WAYNE_HANDOFF_H
#define _WAYNE_HANDOFF_H
#include <linux/device.h>
#include <linux/module.h>
enum wayne_handoff_stage { WAYNE_SAW, WAYNE_CPR, WAYNE_OSM };
/* Cold programming follows vendor/v16 hardware sequencer handoff. No API here
 * establishes or claims a CPU rail voltage or physical frequency hold. */
int wayne_handoff_check(enum wayne_handoff_stage stage);
int wayne_handoff_mark(enum wayne_handoff_stage stage, unsigned int domain);
int wayne_handoff_commit_check(void);
int wayne_handoff_enable(unsigned int domain);
int wayne_handoff_complete(void);
int wayne_handoff_fail(int error);
#endif
