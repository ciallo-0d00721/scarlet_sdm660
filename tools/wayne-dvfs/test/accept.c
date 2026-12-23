// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <time.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <linux/perf_event.h>
#include "pmu_delta.h"

static const char *root="/sys";
static int fixture,failed,restored;
static volatile sig_atomic_t stopped;
struct policy { char dir[512],gov[128]; unsigned long min,max,freq[64]; int nr,cpu,saved; unsigned long long measured[3]; } p[2];
static void interrupted(int sig) { (void)sig; stopped=1; }
static long long ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return (long long)t.tv_sec*1000000000+t.tv_nsec; }
static int read_text(const char *dir,const char *name,char *out,size_t n) {
 char path[1024]; snprintf(path,sizeof path,"%s/%s",dir,name); int fd=open(path,O_RDONLY);
 if(fd<0)return -1; ssize_t got=read(fd,out,n-1); int e=errno;close(fd);errno=e;
 if(got<=0)return -1;out[got]=0;out[strcspn(out,"\r\n")]=0;return 0;
}
static int number(const char *dir,const char *name,unsigned long *value) {
 char b[128],*end; if(read_text(dir,name,b,sizeof b))return -1;
 errno=0;*value=strtoul(b,&end,10);return errno||end==b||*end ? -1:0;
}
static int write_text(const char *dir,const char *name,const char *s) {
 char path[1024],check[256];snprintf(path,sizeof path,"%s/%s",dir,name);
 int fd=open(path,O_WRONLY|(fixture?O_TRUNC:0));if(fd<0)return -1;
 size_t n=strlen(s);ssize_t rc=write(fd,s,n);int e=errno;close(fd);errno=e;
 if(rc!=(ssize_t)n){printf("WRITE_FAIL %s want=%s wrote=%zd errno=%d\n",path,s,rc,errno);return -1;}
 /* Frequency QoS updates run asynchronously; read back after convergence. */
 int matched=0;
 for(int attempt=0;attempt<100;attempt++){
  if(!read_text(dir,name,check,sizeof check)&&!strcmp(check,s)){matched=1;break;}
  struct timespec pause={.tv_nsec=1000000};nanosleep(&pause,NULL);
 }
 if(!matched){printf("READBACK_FAIL %s want=%s got=%s errno=%d\n",path,s,check,errno);return -1;}
 printf("WRITE %s=%s rc=0\n",path,s);fflush(stdout);return 0;
}
static int write_num(struct policy *q,const char *name,unsigned long v) { char s[64];snprintf(s,sizeof s,"%lu",v);return write_text(q->dir,name,s); }
static int limits(struct policy *q,unsigned long lo,unsigned long hi) {
 unsigned long oldlo,oldhi;
 if(lo>hi||number(q->dir,"scaling_min_freq",&oldlo)||number(q->dir,"scaling_max_freq",&oldhi))return -1;
 if(lo>oldhi) {if(write_num(q,"scaling_max_freq",hi)||write_num(q,"scaling_min_freq",lo))return -1;}
 else {if(write_num(q,"scaling_min_freq",lo)||write_num(q,"scaling_max_freq",hi))return -1;}
 return 0;
}
static int restore(void) {
 int rc=0;
 for(int i=0;i<2;i++)if(p[i].saved) {
  int a=limits(&p[i],p[i].min,p[i].max);
  int b=write_text(p[i].dir,"scaling_governor",p[i].gov);
  printf("RESTORE policy%d limits=%d governor=%d\n",i*4,a,b);if(a||b)rc=-1;
 }
 restored=!rc;return rc;
}
static void cleanup(void) {if(!restored)restore();}
static int thermal(const char *phase) {
 char path[512];snprintf(path,sizeof path,"%s/class/thermal",root);DIR *d=opendir(path);if(!d)return -1;
 int count=0,rc=0;struct dirent *e;
 while((e=readdir(d)))if(!strncmp(e->d_name,"thermal_zone",12)) {
  char zone[1024],type[128];unsigned long value;
  snprintf(zone,sizeof zone,"%s/%s",path,e->d_name);
  if(read_text(zone,"type",type,sizeof type)||number(zone,"temp",&value)){rc=-1;continue;}
  printf("THERMAL phase=%s sensor=%s type=%s millideg=%lu\n",phase,e->d_name,type,value);count++;
  if(value>=85000)rc=-1;
 }
 closedir(d);return count?rc:-1;
}
static int parse_masks(const char *s,int first) {
 int seen=0;char copy[128],*save;snprintf(copy,sizeof copy,"%s",s);
 for(char *t=strtok_r(copy," ",&save);t;t=strtok_r(NULL," ",&save)) {
  char *end;long v=strtol(t,&end,10);if(*end||v<first||v>first+3||(seen&(1<<(v-first))))return -1;
  seen|=1<<(v-first);
 }
 return seen==15?0:-1;
}
static int init_policy(int i) {
 struct policy *q=&p[i];char s[2048],*save;unsigned long last=0;q->cpu=i*4;
 snprintf(q->dir,sizeof q->dir,"%s/devices/system/cpu/cpufreq/policy%d",root,q->cpu);
 if(read_text(q->dir,"affected_cpus",s,sizeof s)||parse_masks(s,q->cpu))return -1;
 if(read_text(q->dir,"related_cpus",s,sizeof s)||parse_masks(s,q->cpu))return -1;
 if(read_text(q->dir,"scaling_governor",q->gov,sizeof q->gov)||number(q->dir,"scaling_min_freq",&q->min)||number(q->dir,"scaling_max_freq",&q->max)||q->min>q->max)return -1;
 if(read_text(q->dir,"scaling_available_governors",s,sizeof s))return -1;
 int found=0;for(char *t=strtok_r(s," ",&save);t;t=strtok_r(NULL," ",&save))if(!strcmp(t,"schedutil"))found=1;
 if(!found)return -1;
 if(read_text(q->dir,"scaling_available_frequencies",s,sizeof s))return -1;
 for(char *t=strtok_r(s," ",&save);t;t=strtok_r(NULL," ",&save)) {
  char *end;errno=0;unsigned long f=strtoul(t,&end,10);if(errno||*end||!f||f<last)return -1;last=f;
  if(f>=q->min&&f<=q->max){if(q->nr==64)return -1;if(!q->nr||q->freq[q->nr-1]!=f)q->freq[q->nr++]=f;}
 }
 if(q->nr<3)return -1;
 q->saved=1;printf("POLICY cpu=%d mask=%d-%d governor=%s min=%lu max=%lu entries=%d\n",q->cpu,q->cpu,q->cpu+3,q->gov,q->min,q->max,q->nr);return 0;
}
static int pmu(int cpu,const char *phase,unsigned long target,unsigned long long *result) {
 if(fixture){printf("FIXTURE phase=%s cpu=%d target=%lu PMU_NOT_MEASURED\n",phase,cpu,target);*result=target;return 0;}
 cpu_set_t mask,old;CPU_ZERO(&mask);CPU_SET(cpu,&mask);
 if(sched_getaffinity(0,sizeof old,&old)||sched_setaffinity(0,sizeof mask,&mask))return -1;
 struct perf_event_attr a={.type=PERF_TYPE_HARDWARE,.size=sizeof a,.config=PERF_COUNT_HW_CPU_CYCLES,.disabled=1,.pinned=1,.read_format=PERF_FORMAT_TOTAL_TIME_ENABLED|PERF_FORMAT_TOTAL_TIME_RUNNING};
 int fd=syscall(SYS_perf_event_open,&a,0,-1,-1,0),rc=-1;
 unsigned long long sum=0;volatile unsigned long x=42;
 if(fd<0)goto done;
 long long begin=ns();do {for(int n=0;n<2000;n++)x=x*33+13;}while(ns()-begin<100000000LL&&!stopped);
 for(int sample=0;sample<3&&!stopped;sample++) {
  unsigned long long before[3],after[3],delta[3],khz;
  if(read(fd,before,sizeof before)!=sizeof before||ioctl(fd,PERF_EVENT_IOC_ENABLE,0))goto done;
  begin=ns();do {for(int n=0;n<2000;n++)x=x*33+13;}while(ns()-begin<100000000LL&&!stopped);
  if(ioctl(fd,PERF_EVENT_IOC_DISABLE,0)||read(fd,after,sizeof after)!=sizeof after||pmu_delta(before,after,delta,&khz))goto done;
  printf("PMU phase=%s cpu=%d sample=%d target=%lu cycles=%llu enabled_ns=%llu running_ns=%llu khz=%llu\n",phase,cpu,sample,target,delta[0],delta[1],delta[2],khz);sum+=khz;
 }
 if(!stopped){*result=sum/3;rc=0;}
done:
 if(fd>=0)close(fd);if(sched_setaffinity(0,sizeof old,&old))rc=-1;return rc;
}
static int multicore(void) {
 if(fixture){printf("FIXTURE multicore=SKIPPED no_hardware_claim=1\n");return 0;}
 pid_t kids[8]={0};int rc=0;
 for(int i=0;i<8;i++) {
  kids[i]=fork();if(kids[i]<0){rc=-1;break;}
  if(!kids[i]) {cpu_set_t m;CPU_ZERO(&m);CPU_SET(i,&m);if(sched_setaffinity(0,sizeof m,&m))_exit(2);
   volatile unsigned long x=42;long long end=ns()+700000000LL;
   while(ns()<end)for(int j=0;j<2000;j++)x=x*33+13;
   _exit(0);
  }
 }
 for(int i=0;i<8;i++)if(kids[i]>0){int status;if(waitpid(kids[i],&status,0)!=kids[i]||status)rc=-1;}
 printf("MULTICORE workers=8 rc=%d\n",rc);return rc;
}
static int idle_probe(struct policy *q,unsigned long *idle_khz) {
 if(fixture)return number(q->dir,"scaling_cur_freq",idle_khz);
 /* Observe from the other cluster; this controller must not itself keep
  * the measured cluster busy. Low duty wakeups let PELT publish decay. */
 cpu_set_t mask;CPU_ZERO(&mask);CPU_SET(q->cpu?1:5,&mask);
 if(sched_setaffinity(0,sizeof mask,&mask))return -1;
 pid_t kids[4]={0};
 for(int c=0;c<4;c++) {kids[c]=fork();if(kids[c]<0)return -1;
 if(!kids[c]){
  CPU_ZERO(&mask);CPU_SET(q->cpu+c,&mask);if(sched_setaffinity(0,sizeof mask,&mask))_exit(2);
  for(int i=0;i<100;i++){volatile unsigned long x=1;long long end=ns()+150000;
   while(ns()<end)x=x*33+7;
   struct timespec delay={.tv_nsec=20000000};nanosleep(&delay,NULL);
  }_exit(0);
 }}
 for(int i=0;i<20;i++){
  unsigned long v=0;number(q->dir,"scaling_cur_freq",&v);printf("LOW_DUTY cpu=%d sample=%d khz=%lu\n",q->cpu,i,v);
  struct timespec delay={.tv_nsec=100000000};nanosleep(&delay,NULL);
 }
 for(int i=0;i<4;i++){int status;if(waitpid(kids[i],&status,0)!=kids[i]||status)return -1;}
 struct timespec delay={.tv_nsec=50000000};nanosleep(&delay,NULL);
 return number(q->dir,"scaling_cur_freq",idle_khz);
}
int main(int argc,char **argv) {
 setvbuf(stdout,NULL,_IOLBF,0);
 if(argc==3&&!strcmp(argv[1],"--fixture")){fixture=1;root=argv[2];}
 else if(argc!=2||strcmp(argv[1],"--live")){fprintf(stderr,"usage: accept --live | --fixture SYSROOT\n");return 2;}
 signal(SIGINT,interrupted);signal(SIGTERM,interrupted);atexit(cleanup);
 printf("BEGIN mode=%s no_voltage_writes=1\n",fixture?"API_FIXTURE_ONLY":"PHYSICAL");
 char online[128],cpudir[512];snprintf(cpudir,sizeof cpudir,"%s/devices/system/cpu",root);
 if(read_text(cpudir,"online",online,sizeof online)||strcmp(online,"0-7")){failed=1;goto end;}
 if(init_policy(0)||init_policy(1)||thermal("precheck")){failed=1;goto end;}
 for(int i=0;i<2&&!stopped;i++) {
  struct policy *q=&p[i];int idx[3]={0,q->nr/2,(q->nr*3)/4};
  if(idx[2]<=idx[1])idx[2]=q->nr-1;
  if(write_text(q->dir,"scaling_governor","schedutil")){failed=1;goto end;}
  for(int j=0;j<3&&!stopped;j++) {
   unsigned long target=q->freq[idx[j]];char phase[32];snprintf(phase,sizeof phase,"fixed-p%d-%d",q->cpu,j);
   if(thermal(phase)||limits(q,target,target)||pmu(q->cpu,phase,target,&q->measured[j])){failed=1;goto end;}
   if(q->measured[j]<target*88ULL/100||q->measured[j]>target*112ULL/100){failed=1;goto end;}
  }
  if(q->measured[2]<q->measured[0]*110/100){failed=1;goto end;}
  if(limits(q,q->min,q->max)){failed=1;goto end;}
  unsigned long idle_khz;unsigned long long load_khz;
  if(idle_probe(q,&idle_khz)||pmu(q->cpu,"schedutil-load",0,&load_khz)||thermal("after-load")){failed=1;goto end;}
  printf("SCHEDUTIL cpu=%d idle_sysfs_khz=%lu load_pmu_khz=%llu\n",q->cpu,idle_khz,load_khz);
  if(!fixture&&(idle_khz>=load_khz*95/100||load_khz<=q->measured[0]*110/100)){failed=1;goto end;}
 }
 if(!stopped&&(multicore()||thermal("after-multicore")))failed=1;
 if(stopped)failed=1;
end:
 if(restore())failed=1;
 printf("RESULT mode=%s rc=%d restored=%d stopped=%d\n",fixture?"API_FIXTURE_ONLY":"PHYSICAL",failed,restored,!!stopped);
 return failed?1:0;
}
