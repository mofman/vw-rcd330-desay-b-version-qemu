#!/bin/sh
# Starts the radio's services and system apps in dra7-lite (emulator only), following /svp/etc/init.sh
# "start" (normal startup) and the community emulator's boot.sh. Needs /svp and /storage mounted, the radio's
# Weston running (ivi-shell) and the host servers (host-servers.sh) reachable at 10.0.2.2.
# Logs: /tmp/log/<service>.log
grep -vE '^\s*(mount|echo on|\. /home/root)' /svp/etc/env_setup.sh > /tmp/env_setup.emu.sh
. /tmp/env_setup.emu.sh
. /svp/etc/func_startstop.sh
export LD_LIBRARY_PATH=/svp/lib:/svp/lib/hw:/svp/lib/gstreamer/libs
export SVP_DEBUG_OUTPUT=console SVP_ENABLE_CGROUP=false SVP_ENABLE_PROCGUARD=false
export XDG_RUNTIME_DIR=/tmp/weston/0-runtime-dir WAYLAND_DISPLAY=wayland-0
# The radio's own preload, then GL forwarding and the hardware shim (MCU link, fake device files).
export LD_PRELOAD="/usr/lib/preloadable_libiconv.so /emu/libglfwd.so /emu/libmib2emu.so"
export MIB2_GLFWD=1 MIB2_GLFWD_SOCK=tcp:10.0.2.2:7100
export MIB2_MCU_SOCK=tcp:10.0.2.2:7101 MIB2_FAKEROOT=/mnt/emu/fakeroot

# The radio's EXLAP driver (drivers/misc/exlap_uart.c, VW vehicle data over a UART) starts send_Thread when
# exlapservice opens its port; with no car on the line it spins and floods the kernel log. Lowest priority
# (after exlapservice has started, below), and kernel messages off the console.
quiet_exlap() {
    for t in /proc/[0-9]*; do
        [ "$(cat "$t/comm" 2>/dev/null)" = send_Thread ] && renice 19 -p "${t#/proc/}" >/dev/null
    done
}
dmesg -n 1
quiet_exlap
[ "$1" = app ] && { shift; app-run "$@"; exit; }   # hmi.sh app ID MODE TYPE FG: start one app again

LOG=/tmp/log
rm -rf "$LOG" /tmp/run; mkdir -p "$LOG" "$XDG_CACHE_HOME"
# svp_clear_tmp_data and svp_env_normal (func_cleanup.sh, func_env.sh), as the community boot.sh does
mkdir -p "$SVP_TMP_PATH/app" "$SVP_TMP_PATH/service/registry" "$SVP_TMP_DATA_PATH/fileinfo"
mkdir -p "$SVP_USER_APP_INSTALL_PATH" "$SVP_USER_DATA_PATH/appinfo" "$SVP_USER_DATA_PATH/kanzi" "$SVP_USER_ETC_PATH"
[ -s "$SVP_USER_ROOT_PATH/ipod_config.xml" ] || cp -a /svp/bin/ipod_config.xml "$SVP_USER_ROOT_PATH/"
[ -s "$SVP_USER_DATA_PATH/HWR_SYS_SIN_UNI" ] || cp -a /svp/share/HWR_SYS_SIN_UNI "$SVP_USER_DATA_PATH/" 2>/dev/null

svc() { # priority name
    [ -x "/svp/bin/$2" ] || return 0
    echo "[hmi] start service $2"
    (cd /svp/bin && exec nice -n "$1" "./$2" --debug-output console > "$LOG/$2.log" 2>&1) &
    sleep "${SVC_DELAY:-2}"
}
svc -15 persistservice
svc -15 devicemgr
svc -15 audiomgr
svc -14 powermgr
svc -13 sourcemgr
svc -12 ilmservice
# The apps appmgr starts inherit this: the fake tuner (fake-tuner.sh), when run.sh put it here, in the apps only.
# It acts in the radio app alone; in the others it passes every call on to libtuner.
if [ -f /emu/libwcp-fake-tuner.so ]; then
    (export LD_PRELOAD="$LD_PRELOAD /emu/libwcp-fake-tuner.so"; svc -11 appmgr)
else
    svc -11 appmgr
fi
(powerctrl 2 > "$LOG/powerctrl.log" 2>&1 &)   # SVPPower::PS_FIRST_CONNECT_COMPLETE
for s in cameraservice canservice tunerservice auxservice btservice mediaservice ipodservice exlapservice \
         promptservice file-explorerservice updateservice engineeringservice mdnsd carplayservice \
         carlifeservice mirrorlinkservice connectionservice miniplayerservice; do
    svc -7 "$s"
done
sleep 5; quiet_exlap
# On the preinstalled emulator disk, appmgr publishes its RCF endpoint and then
# installs its remote adapter. Its registry file alone appears too early.
if [ -n "${HMI_APP_DELAY:-}" ]; then
    sleep "$HMI_APP_DELAY"
else
    remaining=60
    until [ -e "$SVP_TMP_PATH/service/registry/svp.svc.appmgr" ] &&
          grep -q 'SVPRmtAdapter::SetSkeleton()' "$LOG/appmgr.log"; do
        [ "$remaining" -gt 0 ] || { echo "[hmi] appmgr readiness timed out"; break; }
        sleep 1
        remaining=$((remaining - 1))
    done
fi
for a in "12 1 1" "13 1 0" "16 1 0" "14 1 1" "18 1 0"; do   # vpanel, statusbar, tip, launcher, camera
    set -- $a
    echo "[hmi] app-run $1"
    app-run "$1" StartInShell "$2" "$3" >> "$LOG/app-run.log" 2>&1
done
echo "[hmi] start sequence done; logs in $LOG"

port=$(sed -n 's/.*faceplate_port=\([0-9]*\).*/\1/p' /proc/cmdline)
if [ -n "$port" ]; then
    while :; do
        id=$(busybox wget -qO- "http://10.0.2.2:$port/next")
        case "$id" in
            151) app-run "$id" hk_start_app 1 1 ;;
            62|66|154|41|152|153|47|48|155) app-run "$id" default 1 1 ;;
            *) sleep 1 ;;
        esac
    done
fi
