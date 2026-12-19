// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/loop.h>
#include <linux/reboot.h>
#include <linux/watchdog.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#define GADGET "/sys/kernel/config/usb_gadget/wayne_probe"

static int kmsg = -1;
static int restart_after = 90;
static bool restart_to_bootloader;

static void report(const char *format, ...)
{
    char line[384];
    va_list args;

    va_start(args, format);
    vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    dprintf(STDOUT_FILENO, "%s\n", line);
    if (kmsg >= 0)
        dprintf(kmsg, "<6>%s\n", line);
}

static bool setting(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    size_t bytes = strlen(value);
    bool written = write(fd, value, bytes) == (ssize_t)bytes;
    close(fd);
    return written;
}

static void restart(void)
{
    if (restart_to_bootloader) {
        report("WAYNE_PROBE_RESTART target=bootloader");
        syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
                LINUX_REBOOT_CMD_RESTART2, "bootloader");
        report("WAYNE_BOOTLOADER_RESTART_FAILED errno=%d", errno);
    }
    report("WAYNE_PROBE_RESTART");
    reboot(RB_AUTOBOOT);
    for (;;)
        pause();
}

static void report_android_processes(int proc, int elapsed)
{
    int fd = openat(proc, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *directory = fd >= 0 ? fdopendir(fd) : NULL;
    if (!directory) {
        report("WAYNE_PROCESSES elapsed=%d proc_errno=%d", elapsed, errno);
        if (fd >= 0)
            close(fd);
        return;
    }
    int zygote = 0, server = 0, composer = 0, animation = 0, dex2oat = 0;
    unsigned readable = 0;
    struct dirent *entry;
    while ((entry = readdir(directory))) {
        if (entry->d_name[0] < '1' || entry->d_name[0] > '9')
            continue;
        char path[sizeof(entry->d_name) + sizeof("/comm")];
        snprintf(path, sizeof(path), "%s/comm", entry->d_name);
        int comm = openat(fd, path, O_RDONLY | O_CLOEXEC);
        if (comm < 0)
            continue;
        char name[32];
        ssize_t size = read(comm, name, sizeof(name) - 1);
        close(comm);
        if (size <= 0)
            continue;
        name[size] = '\0';
        name[strcspn(name, "\n")] = '\0';
        readable++;
        int pid = 0;
        if (sscanf(entry->d_name, "%d", &pid) != 1)
            continue;
        if (!strcmp(name, "zygote64") || !strcmp(name, "zygote"))
            zygote = pid;
        else if (!strcmp(name, "system_server"))
            server = pid;
        else if (!strcmp(name, "surfaceflinger"))
            composer = pid;
        else if (!strcmp(name, "bootanimation"))
            animation = pid;
        else if (!strncmp(name, "dex2oat", 7))
            dex2oat = pid;
    }
    closedir(directory);
    report("WAYNE_PROCESSES elapsed=%d readable=%u zygote=%d system_server=%d surfaceflinger=%d bootanim=%d dex2oat=%d",
           elapsed, readable, zygote, server, composer, animation, dex2oat);
}

static void wait_for_android_recovery(int proc)
{
    struct timespec wake;
    if (clock_gettime(CLOCK_MONOTONIC, &wake)) {
        sleep(restart_after);
        return;
    }
    for (int elapsed = 30; elapsed <= restart_after; elapsed += 30) {
        wake.tv_sec += 30;
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &wake, NULL) == EINTR)
            continue;
        if (proc >= 0)
            report_android_processes(proc, elapsed);
    }
}

static bool node_from_sysfs(const char *path, const char *device, mode_t type)
{
    FILE *file = fopen(path, "r");
    if (!file)
        return false;
    unsigned major, minor;
    bool found = fscanf(file, "%u:%u", &major, &minor) == 2;
    fclose(file);
    return found && (!mknod(device, type | 0600, makedev(major, minor)) || errno == EEXIST);
}

static bool guard_watchdog(void)
{
    if (!node_from_sysfs("/sys/class/watchdog/watchdog0/dev", "/dev/watchdog0", S_IFCHR))
        return false;
    int fd = open("/dev/watchdog0", O_WRONLY | O_CLOEXEC);
    int timeout = 25;
    if (fd < 0)
        return false;
    if (ioctl(fd, WDIOC_SETTIMEOUT, &timeout) < 0) {
        report("WAYNE_WATCHDOG_TIMEOUT_FAILED errno=%d", errno);
        close(fd);
        return false;
    }
    report("WAYNE_WATCHDOG_ARMED timeout=%d", timeout);
    pid_t keepalive = fork();
    if (keepalive == 0) {
        for (int elapsed = 0; elapsed < restart_after; elapsed += 3) {
            ioctl(fd, WDIOC_KEEPALIVE, NULL);
            sleep(3);
        }
        for (;;)
            pause();
    }
    close(fd);
    return keepalive > 0;
}

static unsigned load_modules(bool phone, bool *watchdog)
{
    FILE *list = fopen("/lib/modules/modules.load", "r");
    unsigned loaded = 0;
    char name[96];

    if (!list) {
        report("WAYNE_MODULE_LIST_FAILED errno=%d", errno);
        return 0;
    }
    while (fgets(name, sizeof(name), list)) {
        name[strcspn(name, "\r\n")] = 0;
        char path[128];
        snprintf(path, sizeof(path), "/lib/modules/%s", name);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0 || syscall(SYS_finit_module, fd, "", 0) != 0) {
            report("WAYNE_MODULE_FAILED name=%s errno=%d", name, errno);
        } else {
            loaded++;
            report("WAYNE_MODULE_LOADED name=%s", name);
            if (phone && !strcmp(name, "qcom-wdt.ko"))
                *watchdog = guard_watchdog();
        }
        if (fd >= 0)
            close(fd);
    }
    fclose(list);
    return loaded;
}

static void report_thermal_zones(void)
{
    const char *class_path = "/sys/class/thermal";
    DIR *directory = opendir(class_path);
    if (!directory) {
        report("WAYNE_THERMAL_ZONES count=0");
        return;
    }
    unsigned count = 0;
    struct dirent *entry;
    while ((entry = readdir(directory))) {
        if (strncmp(entry->d_name, "thermal_zone", 12))
            continue;
        char path[512], type[96];
        snprintf(path, sizeof(path), "%s/%s/type", class_path, entry->d_name);
        FILE *file = fopen(path, "r");
        if (!file)
            continue;
        bool has_type = fgets(type, sizeof(type), file) != NULL;
        fclose(file);
        if (!has_type)
            continue;
        type[strcspn(type, "\r\n")] = 0;

        int temperature;
        snprintf(path, sizeof(path), "%s/%s/temp", class_path, entry->d_name);
        file = fopen(path, "r");
        if (!file)
            continue;
        bool readable = fscanf(file, "%d", &temperature) == 1;
        fclose(file);
        if (readable) {
            report("WAYNE_THERMAL_ZONE type=%s millidegrees=%d", type, temperature);
            count++;
        }
    }
    closedir(directory);
    report("WAYNE_THERMAL_ZONES count=%u", count);
}

static bool mount_partition(const char *prefix, const char *label, const char *mountpoint)
{
    DIR *blocks = opendir("/sys/class/block");
    if (!blocks)
        return false;
    bool mounted = false;
    char dev[288];
    struct dirent *entry;
    while ((entry = readdir(blocks))) {
        if (strncmp(entry->d_name, prefix, strlen(prefix)))
            continue;
        char path[320];
        snprintf(path, sizeof(path), "/sys/class/block/%s/uevent", entry->d_name);
        FILE *uevent = fopen(path, "r");
        if (!uevent)
            continue;
        char line[256];
        char match[64];
        snprintf(match, sizeof(match), "PARTNAME=%s\n", label);
        while (fgets(line, sizeof(line), uevent)) {
            if (strcmp(line, match))
                continue;
            snprintf(dev, sizeof(dev), "/dev/%s", entry->d_name);
            snprintf(path, sizeof(path), "/sys/class/block/%s/dev", entry->d_name);
            mounted = node_from_sysfs(path, dev, S_IFBLK) &&
                      mount(dev, mountpoint, "ext4", MS_RDONLY | MS_NODEV | MS_NOSUID, "noload") == 0;
            if (!mounted)
                report("WAYNE_MOUNT_FAILED name=%s device=%s errno=%d", label, dev, errno);
            break;
        }
        fclose(uevent);
        if (mounted)
            break;
    }
    closedir(blocks);
    if (mounted)
        report("WAYNE_MOUNT_READONLY name=%s device=%s", label, dev);
    return mounted;
}

static bool protect_emmc(void)
{
    DIR *blocks = opendir("/sys/block");
    if (!blocks)
        return false;
    bool protected = false;
    struct dirent *entry;
    while ((entry = readdir(blocks))) {
        unsigned card;
        char extra;
        if (sscanf(entry->d_name, "mmcblk%u%c", &card, &extra) != 1)
            continue;
        char path[64], dev[40];
        snprintf(path, sizeof(path), "/sys/block/mmcblk%u/dev", card);
        snprintf(dev, sizeof(dev), "/dev/mmcblk%u", card);
        if (!node_from_sysfs(path, dev, S_IFBLK))
            break;
        int fd = open(dev, O_RDONLY | O_CLOEXEC);
        int read_only = 1;
        if (fd >= 0) {
            protected = !ioctl(fd, BLKROSET, &read_only) && !ioctl(fd, BLKROGET, &read_only) && read_only == 1;
            close(fd);
        }
        if (!protected)
            break;
    }
    closedir(blocks);
    return protected;
}

static bool map_loop(unsigned index, int backing, bool read_only)
{
    char path[64], dev[40];
    snprintf(path, sizeof(path), "/sys/class/block/loop%u/dev", index);
    snprintf(dev, sizeof(dev), "/dev/loop%u", index);
    if (backing < 0 || !node_from_sysfs(path, dev, S_IFBLK))
        return false;
    int loop = open(dev, O_RDWR | O_CLOEXEC);
    if (loop < 0)
        return false;
    struct loop_config config = {.fd = (unsigned)backing};
    if (read_only)
        config.info.lo_flags = LO_FLAGS_READ_ONLY;
    bool configured = !ioctl(loop, LOOP_CONFIGURE, &config);
    close(loop);
    return configured;
}

static bool map_trial_file(const char *path, unsigned index, off_t expected)
{
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return false;
    struct stat file;
    bool mapped = !fstat(fd, &file) && S_ISREG(file.st_mode) && file.st_size == expected && map_loop(index, fd, true);
    close(fd);
    return mapped;
}

static bool map_volatile_data(void)
{
    FILE *template = fopen("/trial-userdata.sparse", "rb");
    if (!template)
        return false;
    int fd = memfd_create("wayne-test-userdata", MFD_CLOEXEC);
    uint64_t bytes;
    bool valid = fd >= 0 && fread(&bytes, sizeof(bytes), 1, template) == 1 &&
                 bytes > 0 && bytes <= 2ULL * 1024 * 1024 * 1024 && !ftruncate(fd, bytes);
    uint64_t start, previous = 0;
    unsigned char data[65536];
    while (valid && fread(&start, sizeof(start), 1, template) == 1) {
        uint64_t length;
        valid = fread(&length, sizeof(length), 1, template) == 1 && start >= previous &&
                length > 0 && length <= sizeof(data) && start <= bytes && length <= bytes - start &&
                fread(data, 1, length, template) == length && pwrite(fd, data, length, start) == (ssize_t)length;
        if (valid)
            previous = start + length;
    }
    bool mapped = valid && feof(template) && previous > 0 && map_loop(10, fd, false);
    fclose(template);
    if (fd >= 0)
        close(fd);
    return mapped;
}

static void report_usb_controllers(void)
{
    const char *class_path = "/sys/class/udc";
    DIR *directory = opendir(class_path);
    unsigned count = 0;
    struct dirent *entry;
    if (directory) {
        while ((entry = readdir(directory))) {
            if (entry->d_name[0] == '.')
                continue;
            char path[512];
            char state[64] = "unknown";
            snprintf(path, sizeof(path), "%s/%s/state", class_path, entry->d_name);
            FILE *file = fopen(path, "r");
            if (file) {
                if (fgets(state, sizeof(state), file))
                    state[strcspn(state, "\r\n")] = 0;
                fclose(file);
            }
            report("WAYNE_USB_CONTROLLER name=%s state=%s", entry->d_name, state);
            count++;
        }
        closedir(directory);
    }
    report("WAYNE_USB_CONTROLLERS count=%u", count);
    if (count)
        return;

    const char *debug = "/sys/kernel/debug";
    if (mount("debugfs", debug, "debugfs", MS_RDONLY | MS_NOSUID | MS_NOEXEC | MS_NODEV, NULL))
        return;
    FILE *deferred = fopen("/sys/kernel/debug/devices_deferred", "r");
    if (deferred) {
        char row[256];
        while (fgets(row, sizeof(row), deferred)) {
            if (!strstr(row, "usb") && !strstr(row, "dwc3") && !strstr(row, "a8f8800") &&
                !strstr(row, "a800000"))
                continue;
            row[strcspn(row, "\r\n")] = 0;
            report("WAYNE_USB_DEFERRED %s", row);
        }
        fclose(deferred);
    }
    umount2(debug, 0);
}

static bool map_lab_data(void)
{
    if (!node_from_sysfs("/sys/class/block/vdb/dev", "/dev/wayne-lab-data", S_IFBLK))
        return false;
    int fd = open("/dev/wayne-lab-data", O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return false;
    bool mapped = map_loop(10, fd, false);
    close(fd);
    return mapped;
}

static bool map_volatile_persistent_block(void)
{
    int fd = memfd_create("wayne-test-persistent-block", MFD_CLOEXEC);
    if (fd < 0)
        return false;
    bool mapped = !ftruncate(fd, 1024 * 1024) && map_loop(11, fd, false);
    close(fd);
    if (mapped)
        report("WAYNE_ANDROID_PERSISTENT_READY block=loop11 bytes=1048576");
    return mapped;
}

static void start_android(bool lab, bool lab_data)
{
    const char *prefix = lab ? "vd" : "mmcblk";
    const char *label = lab ? "waynestage" : "userdata";
    mkdir("/trial-images", 0755);
    bool mounted = false;
    for (int attempt = 0; attempt < 20 && !mounted; attempt++) {
        mounted = mount_partition(prefix, label, "/trial-images");
        if (!mounted)
            sleep(1);
    }
    if (!mounted || (!lab && !protect_emmc()) ||
        !map_trial_file("/trial-images/.wayne-a15-test-16826813/system.img", 8, 1899589632) ||
        !map_trial_file("/trial-images/.wayne-a15-test-16826813/vendor.img", 9, 2147999744) ||
        !(lab_data ? map_lab_data() : map_volatile_data()) || !map_volatile_persistent_block()) {
        report("WAYNE_ANDROID_STORAGE_FAILED errno=%d", errno);
        restart();
    }
    if (umount2("/trial-images", MNT_DETACH)) {
        report("WAYNE_ANDROID_STORAGE_DETACH_FAILED errno=%d", errno);
        restart();
    }
    report("WAYNE_ANDROID_STORAGE_READY system=loop8 vendor=loop9 data=loop10");
    if (!lab)
        report_usb_controllers();
    // AOSP first-stage init creates these mounts itself.
    if (umount2("/sys", MNT_DETACH) || umount2("/proc", MNT_DETACH) || umount2("/dev", MNT_DETACH)) {
        report("WAYNE_ANDROID_PREINIT_UNMOUNT_FAILED errno=%d", errno);
        restart();
    }
    execl("/init", "/init", (char *)NULL);
    report("WAYNE_ANDROID_INIT_EXEC_FAILED errno=%d", errno);
    restart();
}

static bool bind_usb(void)
{
    DIR *controllers = opendir("/sys/class/udc");
    if (!controllers)
        return false;
    struct dirent *entry;
    bool bound = false;
    while ((entry = readdir(controllers))) {
        if (entry->d_name[0] == '.')
            continue;
        if (setting(GADGET "/UDC", entry->d_name)) {
            report("WAYNE_USB_BOUND udc=%s", entry->d_name);
            bound = true;
            break;
        }
    }
    closedir(controllers);
    return bound;
}

static bool configure_usb(void)
{
    if (mount("configfs", "/sys/kernel/config", "configfs", 0, NULL) < 0) {
        report("WAYNE_USB_CONFIGFS_MOUNT_FAILED errno=%d", errno);
        return false;
    }
    if (mkdir(GADGET, 0755) || !setting(GADGET "/idVendor", "0x0525") ||
        !setting(GADGET "/idProduct", "0xa4a7") || !setting(GADGET "/bDeviceClass", "0x02") ||
        mkdir(GADGET "/strings/0x409", 0755) ||
        !setting(GADGET "/strings/0x409/product", "Wayne GKI probe") ||
        mkdir(GADGET "/configs/c.1", 0755) || mkdir(GADGET "/functions/acm.gs0", 0755) ||
        symlink(GADGET "/functions/acm.gs0", GADGET "/configs/c.1/acm.gs0")) {
        report("WAYNE_USB_GADGET_CREATE_FAILED errno=%d", errno);
        return false;
    }
    for (int attempt = 0; attempt < 25; attempt++) {
        if (bind_usb())
            return true;
        sleep(1);
    }
    report("WAYNE_USB_UDC_BIND_TIMEOUT");
    return false;
}

int main(void)
{
    mount("tmpfs", "/dev", "tmpfs", MS_NOSUID, "mode=0755");
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    mknod("/dev/console", S_IFCHR | 0600, makedev(5, 1));
    mknod("/dev/kmsg", S_IFCHR | 0600, makedev(1, 11));
    int console = open("/dev/console", O_WRONLY | O_CLOEXEC);
    if (console >= 0) {
        dup2(console, STDOUT_FILENO);
        close(console);
    }
    kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    char cmdline[2048] = "";
    FILE *file = fopen("/proc/cmdline", "r");
    if (file) {
        if (!fgets(cmdline, sizeof(cmdline), file))
            cmdline[0] = 0;
        fclose(file);
    }
    bool android = strstr(cmdline, "wayne.android=1") != NULL;
    bool lab = strstr(cmdline, "wayne.lab=1") != NULL;
    bool phone = strstr(cmdline, "wayne.probe=phone") != NULL;
    restart_to_bootloader = phone && android && !lab;
    if (android) {
        restart_after = 450;
        const char *option = " wayne.recovery_seconds=";
        const char *setting = strstr(cmdline, option);
        if (setting != NULL) {
            char *end;
            long seconds = strtol(setting + strlen(option), &end, 10);
            if (seconds >= 450 && seconds <= 900 && seconds % 30 == 0 &&
                (*end == ' ' || *end == '\n' || *end == '\0'))
                restart_after = (int)seconds;
        }
    }
    if (phone) {
        // Keep a reference across Android init's unmount and switch_root.
        int proc = android ? open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
        pid_t timer = fork();
        if (timer == 0 && android)
            wait_for_android_recovery(proc);
        else if (timer == 0)
            sleep(restart_after);
        if (proc >= 0)
            close(proc);
        if (timer <= 0)
            restart();
    }
    struct utsname identity = {0};
    uname(&identity);
    report("WAYNE_PROBE_RUNNING release=%s page_size=%ld", identity.release, sysconf(_SC_PAGESIZE));
    bool watchdog = false;
    // The probe's temporary /dev inode cannot be used after Android loads policy.
    // Leave watchdog ownership with the kernel during the Android handoff.
    unsigned loaded = load_modules(phone && !android, &watchdog);
    report("WAYNE_MODULE_LOADS count=%u", loaded);
    if (phone && android) {
        report_thermal_zones();
        report_usb_controllers();
    }
    if (android)
        start_android(lab, lab && strstr(cmdline, "wayne.lab_data=1") != NULL);
    if (!phone) {
        reboot(RB_POWER_OFF);
        for (;;)
            pause();
    }

    mkdir("/test-system", 0755);
    mkdir("/test-vendor", 0755);
    bool system = false, vendor = false;
    for (int attempt = 0; attempt < 20 && !(system && vendor); attempt++) {
        if (!system)
            system = mount_partition("mmcblk", "system", "/test-system");
        if (!vendor)
            vendor = mount_partition("mmcblk", "vendor", "/test-vendor");
        if (!(system && vendor))
            sleep(1);
    }
    if (access("/drm-selftest", X_OK) == 0) {
        mkdir("/dev/dri", 0755);
        for (int attempt = 0; attempt < 10; attempt++) {
            if (node_from_sysfs("/sys/class/drm/card0/dev", "/dev/dri/card0", S_IFCHR)) {
                pid_t child = fork();
                if (child == 0) {
                    execl("/drm-selftest", "/drm-selftest", (char *)NULL);
                    _exit(127);
                }
                int status;
                if (child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status))
                    report("WAYNE_DRM_SELFTEST exit=%d", WEXITSTATUS(status));
                else
                    report("WAYNE_DRM_SELFTEST_INCOMPLETE");
                break;
            }
            sleep(1);
        }
    }
    bool drm = access("/sys/class/drm/card0/dev", R_OK) == 0;
    report("WAYNE_DEVICE_CLASSES drm_card0=%u", drm);
    report_usb_controllers();
    bool usb = strstr(cmdline, "wayne.usb=serial") && configure_usb();
    if (usb)
        usb = node_from_sysfs("/sys/class/tty/ttyGS0/dev", "/dev/ttyGS0", S_IFCHR);
    report("WAYNE_PROBE_RESULT modules=%u system_ro=%u vendor_ro=%u usb=%u watchdog=%u",
           loaded, system, vendor, usb, watchdog);
    for (;;) {
        if (usb) {
            int serial = open("/dev/ttyGS0", O_WRONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
            if (serial >= 0) {
                dprintf(serial, "WAYNE_PROBE_RESULT release=%s modules=%u system_ro=%u vendor_ro=%u usb=1 watchdog=%u\r\n",
                        identity.release, loaded, system, vendor, watchdog);
                close(serial);
            }
        }
        sleep(1);
    }
}
