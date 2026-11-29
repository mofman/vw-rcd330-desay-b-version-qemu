#!/bin/sh
# Emulator only (dra7-emu, /emu/fake-phone.sh): stands in for wcpd towards App-Connect, so the phone name, the
# Phones button and its pop-up can be tried with no dongle or iPhone (vw-rcd330-desay-b-version-air docs/how-it-works.md).
#
#   fake-phone.sh on        appconnect-fake on, two paired phones in wcpd's list, App-Connect started again
#   fake-phone.sh idle | connecting | connected
#                           the ui-state wcpd would write (the first phone in use for connecting/connected)
#   fake-phone.sh gone      no ui-state, as when wcpd is not running
#   fake-phone.sh off       appconnect-fake off, ui-state and the fake list removed, App-Connect started again
#
# libwcp-appconnect.so reads appconnect-fake when App-Connect starts. ui.sock is not served: a tap on a phone
# row logs `wcpd "select ..." -> no answer` in appconnect.log, which shows the tap got through.
D=/storage/data/wcp
R=/tmp/run/wcp
A1=0C:DB:EA:F0:BE:C3 N1="Test iPhone 15"
A2=4A:11:22:33:44:55 N2="Second iPhone"

restart_appconnect() {
    for p in /proc/[0-9]*; do
        case "$(readlink "$p/exe" 2>/dev/null)" in *appconnect*) kill -9 "${p#/proc/}" 2>/dev/null ;; esac
    done
    sleep 1
    /emu/hmi.sh app 154 default 1 1 >/dev/null 2>&1
}

state() { # state [current address]
    mkdir -p "$R"
    {
        echo "state=$1"
        [ -n "$2" ] && printf 'addr=%s\nname=%s\n' "$2" "$N1"
        echo "last=$N1"
        echo "phone=$A1|$([ -n "$2" ] && echo 1 || echo 0)|$N1"
        echo "phone=$A2|0|$N2"
    } > "$R/ui-state.tmp" && mv -f "$R/ui-state.tmp" "$R/ui-state"
}

case $1 in
on)
    mkdir -p "$D"; : > "$D/appconnect-fake"
    printf '%s\t2\t-\t%s\n%s\t1\t-\t%s\n' "$A1" "$N1" "$A2" "$N2" > "$D/phones"
    echo 0 > "$D/appconnect-fails"
    restart_appconnect ;;
off)
    rm -f "$D/appconnect-fake" "$D/phones" "$R/ui-state"
    restart_appconnect ;;
idle) state idle ;;
connecting) state connecting "$A1" ;;
connected) state connected "$A1" ;;
gone) rm -f "$R/ui-state" ;;
*) sed -n '2,13p' "$0"; exit 2 ;;
esac
echo "fake-phone: $1"
