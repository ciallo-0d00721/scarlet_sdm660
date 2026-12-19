// SPDX-License-Identifier: MIT
// External RAM-only userspace probe. No kernel or phone partition writes.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

int main(void)
{
    struct utsname u;
    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    int fd = open("/dev/console", O_RDWR);
    if (fd >= 0) {
        dup2(fd, 0); dup2(fd, 1); dup2(fd, 2);
        if (fd > 2) close(fd);
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    if (uname(&u)) {
        printf("GKI_BOOT_FAILED errno=%d\n", errno);
    } else {
        printf("GKI_BOOT_OK release=%s page_size=%ld pid=%d uid=%d\n",
               u.release, sysconf(_SC_PAGESIZE), getpid(), getuid());
    }
    FILE *f = fopen("/proc/modules", "r");
    int module_seen = 0;
    if (f) {
        char line[4096];
        while (fgets(line, sizeof(line), f)) {
            if (!strncmp(line, "kernelsu ", 9)) {
                module_seen = strstr(line, " Live ") != NULL;
                printf("GKI_KSU_MODULE_LINE %s", line);
            }
        }
        fclose(f);
    }
    if (module_seen)
        puts("GKI_KSU_MODULE_OK scope=module-initialization-only");
    else
        puts("GKI_KSU_MODULE_ABSENT");
    puts("GKI_SMOKE_DONE android_app_root_tested=0 phone_hardware_tested=0");
    sync();
    sleep(1);
    reboot(RB_POWER_OFF);
    for (;;) pause();
}
