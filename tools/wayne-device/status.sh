#!/system/bin/sh
if [ "$1" = boot-completed ]; then
    echo "WAYNE_BOOT_COMPLETED sdk=$(getprop ro.build.version.sdk) complete=$(getprop sys.boot_completed)" >> /dev/pmsg0
    exit
fi
logcat -b main -b system -b crash -b events -v brief -s WayneNativeHWC:I AndroidRuntime:E ActivityTaskManager:I BatteryService:I ShutdownThread:I ActivityManager:I WindowManager:W HealthService:I SystemServer:I Watchdog:W boot_progress_ams_ready:I boot_progress_enable_screen:I wm_boot_animation_done:I am_crash:I > /dev/pmsg0 2>&1 &
logger=$!
note() { echo "WAYNE_UI $(cut -d' ' -f1 /proc/uptime) $*" >> /dev/pmsg0; }
focus() { timeout 4 dumpsys -t 2 window displays | grep 'mCurrentFocus=' | head -1; }
capture() {
    note "STEP=$1 $(focus) complete=$(getprop sys.boot_completed)"
    timeout 5 dumpsys -t 3 activity top | grep -E 'mCurrentStableState:|mState:|ACTIVITY com.android.launcher3|isInTransition:' | tail -10 >> /dev/pmsg0
    timeout 5 dumpsys -t 3 SurfaceFlinger | grep 'Wayne native' | head -1 >> /dev/pmsg0
    file=/data/local/tmp/wayne-$1.jpg
    timeout 28 screencap -j > "$file" 2>> /dev/pmsg0
    rc=$?
    bytes=$(stat -c %s "$file")
    note "SHOT=$1 rc=$rc bytes=$bytes hash=$(sha256sum "$file" | cut -d' ' -f1)"
    if [ "$rc" = 0 ] && [ "$bytes" -gt 100 ] && [ "$bytes" -lt 418000 ]; then
        echo "WAYNE_START_$1" >> /dev/pmsg0
        base64 "$file" >> /dev/pmsg0
        echo "WAYNE_END_$1" >> /dev/pmsg0
    fi
}
while true; do
    note "release=$(uname -r) sdk=$(getprop ro.build.version.sdk) complete=$(getprop sys.boot_completed) server=$(pidof system_server) sf=$(getprop init.svc.surfaceflinger) anim=$(getprop init.svc.bootanim) launcher=$(pidof com.android.launcher3) enforce=$(getenforce)"
    if [ "$(getprop sys.boot_completed)" = 1 ]; then break; fi
    sleep 3
done
[ "$(getprop ro.build.version.sdk)" = 36 ] && [ "$(uname -r)" = 6.12.92-android16-6-gf4cf7d51e6be-ab16826813-4k ] || exit 1
kill "$logger" 2>/dev/null
wait "$logger"
exec 2>>/dev/pmsg0
(
    while true; do
        timeout 5 cmd input keyevent KEYCODE_WAKEUP
        sleep 3
    done
) &
timeout 10 settings --user 0 put system screen_off_timeout 600000
timeout 10 settings --user 0 put secure doze_enabled 0
timeout 10 settings --user 0 put secure doze_always_on 0
timeout 10 settings put global window_animation_scale 0
timeout 10 settings put global transition_animation_scale 0
timeout 10 wm size 540x1080
timeout 10 wm density 220
timeout 10 wm size >> /dev/pmsg0
timeout 10 wm density >> /dev/pmsg0
timeout 8 wm dismiss-keyguard
timeout 8 cmd input keyevent KEYCODE_HOME
for n in $(seq 1 17); do
    sleep 4
    current=$(focus)
    note "$current"
    case "$current" in *com.android.launcher3*) break;; esac
    timeout 8 wm dismiss-keyguard
    if [ "$n" = 3 ] || [ "$n" = 7 ]; then timeout 10 cmd input touchscreen swipe 250 900 250 100 1000; fi
    timeout 8 cmd input keyevent KEYCODE_HOME
done
sleep 16
capture home
case "$(focus)" in *com.android.launcher3*) ;; *) note "SKIP no launcher focus"; exit 1;; esac
for duration in 5500 12000 1800; do
    timeout 26 cmd input touchscreen swipe 175 928 175 44 "$duration"
    note "swipe_rc=$? duration=$duration"
    sleep 15
    state=$(timeout 8 dumpsys -t 5 activity top | grep -E 'mCurrentStableState:|mState:|isInTransition:' | tail -4)
    note "result=$state"
    case "$state" in *AllApps*|*ALL_APPS*) break;; esac
    case "$(focus)" in *com.android.launcher3*) ;; *) break;; esac
done
capture drawer
timeout 10 cmd input keyevent KEYCODE_BACK
note "back_rc=$?"
sleep 12
capture back
note FINISH
