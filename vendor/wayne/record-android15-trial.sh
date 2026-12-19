#!/system/bin/sh
# SPDX-License-Identifier: MIT
# Report a few measured boot and USB states without needing an ADB connection.
if [ "$1" = boot-completed ]; then
    test "$(getprop sys.boot_completed)" = 1 &&
        pidof system_server >/dev/null &&
        service check activity | grep -q 'Service activity: found' &&
        getenforce | grep -qx Enforcing &&
        log -p w -t WayneBoot WAYNE_ANDROID_FRAMEWORK_READY
    exit $?
fi

destination=/dev/pmsg0
max_samples=30
if [ "$1" = lab ]; then
    destination=/data/local/tmp/wayne-framework-status.log
    max_samples=75
    : > "$destination" || exit 1
elif [ ! -w "$destination" ]; then
    log -p w -t WayneBoot "WAYNE_TRIAL pmsg unavailable"
    exit 1
fi

sample=0
while [ "$sample" -lt "$max_samples" ]; do
    sample=$((sample + 1))
    sdk=$(getprop ro.build.version.sdk)
    complete=$(getprop sys.boot_completed)
    server=$(pidof system_server)
    activity=$(service check activity 2>/dev/null)
    enforcing=$(getenforce)
    controller=$(getprop sys.usb.controller)
    usb_state=unavailable
    if [ -n "$controller" ]; then
        usb_state=$(cat "/sys/class/udc/$controller/state" 2>/dev/null) || usb_state=unreadable
    fi
    printf 'WAYNE_TRIAL sample=%s release=%s sdk=%s complete=%s server=%s activity=[%s] selinux=%s\n' \
        "$sample" "$(uname -r)" "$sdk" "$complete" "$server" "$activity" "$enforcing" >> "$destination" || exit 1
    printf 'WAYNE_TRIAL_USB sample=%s adbd=%s config=%s persist=%s configfs=%s ffs=%s state=%s udc=%s link=[%s]\n' \
        "$sample" "$(getprop init.svc.adbd)" "$(getprop sys.usb.config)" \
        "$(getprop persist.sys.usb.config)" "$(getprop sys.usb.configfs)" \
        "$(getprop sys.usb.ffs.ready)" "$(getprop sys.usb.state)" "$controller" "$usb_state" >> "$destination" || exit 1
    printf 'WAYNE_TRIAL_SERVICES sample=%s zygote=%s surfaceflinger=%s dex2oat=[%s]\n' \
        "$sample" "$(getprop init.svc.zygote)" "$(getprop init.svc.surfaceflinger)" \
        "$(pidof dex2oat64 dex2oat | tr '\n' ' ')" >> "$destination" || exit 1
    if [ "$sample" -eq 1 ] || [ "$complete" = 1 ] || [ "$((sample % 8))" -eq 0 ]; then
        printf 'WAYNE_TRIAL_ART sample=%s start=%s growth=%s max=%s\n' \
            "$sample" "$(getprop dalvik.vm.heapstartsize)" "$(getprop dalvik.vm.heapgrowthlimit)" \
            "$(getprop dalvik.vm.heapsize)" >> "$destination" || exit 1
    fi
    if [ "$1" != lab ] && [ "$((sample % 2))" -eq 0 ]; then
        logcat -b main -b system -d -v brief -s Watchdog:I SystemServer:E Zygote:W |
            tail -n 35 >> "$destination"
        logcat -b crash -d -v brief -s AndroidRuntime:E DEBUG:F |
            tail -n 55 >> "$destination"
        if [ "$activity" = 'Service activity: found' ]; then
            for tag in system_server_watchdog system_server_crash system_server_native_crash; do
                dumpsys -t 3 dropbox --print "$tag" 2>/dev/null | head -n 38 >> "$destination"
            done
        fi
    fi
    if [ "$sdk" = 35 ] && [ "$complete" = 1 ] && [ -n "$server" ] &&
        [ "$activity" = 'Service activity: found' ] && [ "$enforcing" = Enforcing ]; then
        for copy in 1 2 3; do
            printf 'WAYNE_TRIAL_READY sdk=%s complete=%s server=%s activity=[%s] selinux=%s\n' \
                "$sdk" "$complete" "$server" "$activity" "$enforcing" >> "$destination" || exit 1
            sleep 1
        done
        exit 0
    fi
    sleep 15
done
