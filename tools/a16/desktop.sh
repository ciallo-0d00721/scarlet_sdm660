#!/system/bin/sh
# QEMU only. Evidence stays on the disposable data disk.
out=/data/local/tmp
exec > "$out/desktop.log" 2>&1
set -x
date
uname -r
getprop ro.build.version.sdk
getprop sys.boot_completed
getprop ro.hw_timeout_multiplier
getprop ro.sf.lcd_density
getenforce
pidof system_server
service check activity
# virt has no charger. Keep the virtual display awake during software rendering.
cmd battery set ac 1
settings put global stay_on_while_plugged_in 1
settings --user 0 put system screen_off_timeout 3600000
settings put global window_animation_scale 0
settings put global transition_animation_scale 0
settings put global animator_duration_scale 1
cmd input keyevent KEYCODE_WAKEUP
wm size
wm density
settings --user 0 get system screen_off_timeout
settings get global stay_on_while_plugged_in
# Periodic WAKEUP is idempotent and never toggles the display off.
(
    set +x
    while true; do
        sleep 10
        cmd input keyevent KEYCODE_WAKEUP
    done
) &
keeper=$!
focus() {
    dumpsys -t 25 window displays | grep -E 'mCurrentFocus|mFocusedApp|mObscuringWindow|mTopFocusedDisplayId'
}
power() {
    dumpsys -t 20 power | grep -E 'mWakefulness=|mStayOn=|mIsPowered=|mScreenOffTimeoutSetting=|Display Power:'
}
# Give SystemUI and Launcher time to initialize on TCG.
sleep 235
for pass in 1 2 3; do
    date
    power
    cmd input keyevent KEYCODE_WAKEUP
    wm dismiss-keyguard
    sleep 12
    cmd input keyevent KEYCODE_HOME
    sleep 45
    for n in 1 2 3 4; do
        focus > "$out/focus-$pass"
        cat "$out/focus-$pass"
        if grep -q 'mCurrentFocus=.*com.android.launcher3' "$out/focus-$pass"; then break; fi
        sleep 25
        wm dismiss-keyguard
        cmd input keyevent KEYCODE_HOME
    done
    sleep 30
    for step in home drawer back; do
        case $step in
            drawer)
                case $pass in
                    1) cmd input touchscreen swipe 330 835 330 65 6500 ;;
                    2)
                        cmd input touchscreen motionevent DOWN 315 817
                        for y in 730 610 490 370 250 135 65; do
                            cmd input touchscreen motionevent MOVE 315 "$y"
                        done
                        sleep 12
                        cmd input touchscreen motionevent UP 315 60 ;;
                    3) cmd input touchscreen swipe 165 858 165 40 17000 ;;
                esac
                echo "swipe_rc=$?"
                sleep 65 ;;
            back) cmd input keyevent KEYCODE_BACK; sleep 40 ;;
        esac
        date
        pidof system_server com.android.launcher3
        getprop sys.boot_completed
        focus
        screencap -p > "$out/$pass-$step.png"
        echo "capture_rc=$?"
        sync
        dumpsys -t 20 activity top | grep -Ei -A 6 'StateManager:|ACTIVITY com.android.launcher3' | head -22
    done
done
kill "$keeper"
cmd battery reset
echo DESKTOP_PROBE_DONE
sync
