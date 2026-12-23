// SPDX-License-Identifier: GPL-2.0-only
#define _WAYNE_HANDOFF_H
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <stdint.h>
#define EPROBE_DEFER 517
#define BIT(x) (1U << (x))
#define ARRAY_SIZE(x) (sizeof(x)/sizeof((x)[0]))
#define __iomem
#define __init
#define DEFINE_MUTEX(x) int x
#define mutex_lock(x) ((void)(x))
#define mutex_unlock(x) ((void)(x))
#define EXPORT_SYMBOL_GPL(x)
#define MODULE_DESCRIPTION(x)
#define MODULE_LICENSE(x)
#define module_init(x) static void *init_ref __attribute__((unused)) = (void *)x
enum wayne_handoff_stage { WAYNE_SAW, WAYNE_CPR, WAYNE_OSM };
struct device_node { int unused; };
struct resource { unsigned long start,end; };
static int online=8;
static unsigned int num_online_cpus(void){return online;}
static uint32_t readl(void *p){return *(uint32_t *)p;}
static struct device_node *of_find_compatible_node(void *a,void *b,const char *c){(void)a;(void)b;(void)c;return NULL;}
static int of_address_to_resource(struct device_node *n,unsigned int i,struct resource *r){(void)n;(void)i;(void)r;return -ENODEV;}
static unsigned long resource_size(struct resource *r){return r->end-r->start+1;}
static void *ioremap(unsigned long a,unsigned long b){(void)a;(void)b;return NULL;}
static void iounmap(void *p){(void)p;}
static void of_node_put(struct device_node *p){(void)p;}
#include "wayne-handoff.c"
static uint32_t regs[2][1024];static int checks;
#define CHECK(x) do{checks++;if(!(x)){fprintf(stderr,"line=%d %s\n",__LINE__,#x);exit(1);}}while(0)
static void reset(void){memset(&state,0,sizeof state);memset(regs,0,sizeof regs);osm[0]=regs[0];osm[1]=regs[1];enabled=0;online=8;}
static void prepare(void){CHECK(!wayne_handoff_check(WAYNE_SAW));for(int s=0;s<3;s++)for(int d=0;d<2;d++)CHECK(!wayne_handoff_mark(s,d));CHECK(!wayne_handoff_commit_check());}
int main(void){
 reset();osm[1]=NULL;CHECK(wayne_handoff_check(WAYNE_SAW)==-EPROBE_DEFER);
 reset();online=7;CHECK(wayne_handoff_check(WAYNE_SAW)==-EBUSY);
 for(int d=0;d<2;d++)for(int r=0;r<2;r++){reset();regs[d][r?0xf10/4:1]=1;CHECK(wayne_handoff_check(WAYNE_SAW)==-EBUSY);}
 for(unsigned int bits=0;bits<64;bits++){struct wayne_guard_state s={.bits=bits,.active=1};CHECK((wayne_guard_commit(&s)==0)==(bits==63));s.error=-EIO;CHECK(wayne_guard_commit(&s)==-EIO);}
 reset();prepare();CHECK(wayne_handoff_complete()==-EAGAIN);CHECK(wayne_handoff_enable(0)==-EBUSY);CHECK(wayne_handoff_complete()==-EBUSY);
 reset();prepare();CHECK(wayne_handoff_enable(1)==-EINVAL);
 reset();prepare();regs[0][1]=1;CHECK(!wayne_handoff_enable(0));regs[1][1]=1;CHECK(!wayne_handoff_enable(1));CHECK(!wayne_handoff_complete());CHECK(state.complete);
 reset();prepare();CHECK(wayne_handoff_fail(-EIO)==-EIO);CHECK(wayne_handoff_check(WAYNE_SAW)==-EIO);
 printf("TRANSITION32 guard checks=%d failures=0\n",checks);return 0;
}
