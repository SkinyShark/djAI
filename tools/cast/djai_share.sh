#!/system/bin/sh
# djai_share.sh - share the analog picture of the goggles (MIT).
#
#   djai_share.sh cable     the picture server only: the djAI app shows it through the cable
#   djai_share.sh hotspot   + the goggles' own WiFi "djAI-xxxx" on 2.4 GHz (clear of the
#                             5.8 GHz analog band); watch at http://10.0.0.1
#   djai_share.sh join      + joins the WiFi in wifi/join.conf (lines ssid=... and psk=...,
#                             written by the djAI app); watch at http://<its address>
#   djai_share.sh off       all of it off again
#
# The result goes to share.state (mode, ip, ssid, psk, error) for the menu. Uses only what
# the goggles have: their WiFi driver, hostapd, dnsmasq, wpa_supplicant, ip, busybox.
# Writes its own files under wifi/, never the goggles' own WiFi settings.

O=${ODJI_DIR:-/data/local/tmp/odji}
W=$O/wifi
CAST="${0%/*}/djai_cast"                       # next to this script (/data/local/tmp/odji or /vendor/odji)
[ -x "$CAST" ] || CAST="$O/djai_cast"
IF=wlan0
AP_IP=10.0.0.1            # short to type: the browser needs nothing else (port 80)
PORT=80
mkdir -p "$W"

log() { echo "share: $*"; echo "$(date '+%H:%M:%S') $*" >> "$W/share.log"; }

# off with a reason, unless a step already gave a more exact one
fail() {
    wifi_off
    stop_pid "$O/cast.pid"
    grep -q '^error=' "$O/share.state" 2>/dev/null || state "mode=off" "error=$1"
    exit 1
}

# share.state is replaced as a whole, so the menu never reads half of it
state() {
    printf '%s\n' "$@" > "$O/share.state.new" && mv "$O/share.state.new" "$O/share.state"
}

# a pid file under wifi/ by name, or a full path
stop_pid() {
    case "$1" in /*) f="$1" ;; *) f="$W/$1.pid" ;; esac
    if [ -s "$f" ]; then
        p=$(cat "$f")
        kill "$p" 2>/dev/null
        i=0; while kill -0 "$p" 2>/dev/null && [ $i -lt 20 ]; do sleep 0.1; i=$((i + 1)); done
        kill -9 "$p" 2>/dev/null
    fi
    rm -f "$f"
}

# (re)starts the picture server; "$1" = our address on the own hotspot (send phones' checks home)
cast_on() {
    stop_pid "$O/cast.pid"
    set -- ${1:+-c "$1"}
    # the server replaces the subshell (exec): nothing is left holding this script's output
    ( cd / && exec nohup "$CAST" -p $PORT -d "$O" "$@" >> "$W/cast.log" 2>&1 < /dev/null ) &
    i=0; while [ ! -s "$O/cast.pid" ] && [ $i -lt 30 ]; do sleep 0.1; i=$((i + 1)); done
    [ -s "$O/cast.pid" ] || { log "the picture server did not start (see wifi/cast.log)"; return 1; }
}

wifi_off() {
    stop_pid dnsmasq
    stop_pid hostapd
    stop_pid udhcpc
    stop_pid wpa
    rm -f "$W/dhcp.ip"
    if [ -d /sys/class/net/$IF ]; then
        ip addr flush dev $IF 2>/dev/null
        ip link set $IF down 2>/dev/null
    fi
    # unload what we loaded, newest first: the goggles go back to how they were
    if [ -s "$W/loaded" ]; then
        for m in $(sed '1!G;h;$!d' "$W/loaded"); do
            rmmod "$m" 2>> "$W/share.log" && log "WiFi driver $m unloaded"
        done
        rm -f "$W/loaded"
    fi
}

# The WiFi driver sleeps until it is loaded; the goggles keep the module ready.
driver_up() {
    [ -d /sys/class/net/$IF ] && return 0
    for m in cfg80211 uwe5622_bsp_sdio sprdwl_ng; do
        [ -d /sys/module/$m ] && continue
        insmod /system/lib/modules/$m.ko 2>> "$W/share.log" || { log "the WiFi driver $m does not load"; return 1; }
        echo "$m" >> "$W/loaded"            # ours to unload again when sharing stops
    done
    i=0; while [ ! -d /sys/class/net/$IF ] && [ $i -lt 50 ]; do sleep 0.2; i=$((i + 1)); done
    [ -d /sys/class/net/$IF ] || { log "no $IF after loading the driver (dmesg | grep -i sprd)"; return 1; }
}

# Another WiFi user (the goggles' own phone link) has the radio: leave it alone.
radio_taken() {
    for p in $(pidof hostapd wpa_supplicant 2>/dev/null); do
        grep -q "$W" /proc/$p/cmdline 2>/dev/null || return 0
    done
    return 1
}

hotspot_name() {
    m=$(tr -d ':\n' < /data/misc/wifi/softmac.txt 2>/dev/null)
    [ -n "$m" ] || m=$(tr -d ':\n' < /sys/class/net/$IF/address 2>/dev/null)
    m=$(echo "$m" | tail -c 5 | tr 'a-f' 'A-F')
    echo "djAI-${m:-0000}"
}

# made once, then kept: easy to read off the menu (no 0/o, 1/l/i)
hotspot_password() {
    if [ ! -s "$W/hotspot.psk" ]; then
        tr -dc 'abcdefghjkmnpqrstuvwxyz23456789' < /dev/urandom | head -c 10 > "$W/hotspot.psk"
    fi
    cat "$W/hotspot.psk"
}

hotspot_on() {
    ssid=$(hotspot_name)
    psk=$(hotspot_password)
    cat > "$W/hostapd.conf" <<EOF
interface=$IF
driver=nl80211
ctrl_interface=$W/hostapd
ssid=$ssid
hw_mode=g
channel=${DJAI_WIFI_CHANNEL:-6}
ieee80211n=1
wmm_enabled=1
auth_algs=1
wpa=2
wpa_key_mgmt=WPA-PSK
rsn_pairwise=CCMP
wpa_passphrase=$psk
EOF
    /system/bin/hostapd -B -P "$W/hostapd.pid" "$W/hostapd.conf" >> "$W/share.log" 2>&1 \
        || { log "hostapd did not start (logcat -s hostapd)"; return 1; }
    i=0
    until /system/bin/hostapd_cli -p "$W/hostapd" -i $IF status 2>/dev/null | grep -q '^state=ENABLED'; do
        i=$((i + 1))
        [ $i -ge 50 ] && { log "the hotspot did not come up within 10 s"; return 1; }
        sleep 0.2
    done
    ip addr flush dev $IF
    ip addr add $AP_IP/24 dev $IF
    ip link set $IF up
    cat > "$W/dnsmasq.conf" <<EOF
interface=$IF
bind-interfaces
except-interface=lo
user=root
no-resolv
no-hosts
# every name is the goggles: a phone that joins checks for internet, lands on the picture
address=/#/$AP_IP
dhcp-authoritative
dhcp-range=10.0.0.10,10.0.0.60,255.255.255.0,12h
dhcp-option=3,$AP_IP
dhcp-option=6,$AP_IP
dhcp-leasefile=$W/dnsmasq.leases
EOF
    /system/bin/dnsmasq -C "$W/dnsmasq.conf" -x "$W/dnsmasq.pid" >> "$W/share.log" 2>&1 \
        || { log "dnsmasq did not start"; return 1; }
    log "hotspot $ssid on, the goggles at $AP_IP"
    state "mode=hotspot" "ip=$AP_IP" "port=$PORT" "ssid=$ssid" "psk=$psk"
}

join_on() {
    # tr: a file written from Windows may carry \r line ends
    ssid=$(tr -d '\r' < "$W/join.conf" 2>/dev/null | sed -n 's/^ssid=//p' | head -1)
    psk=$(tr -d '\r' < "$W/join.conf" 2>/dev/null | sed -n 's/^psk=//p' | head -1)
    [ -n "$ssid" ] || { log "no network chosen: set it in the djAI app"; state "mode=off" "error=no network set"; return 1; }
    case "$ssid$psk" in *'"'*|*'\'*) log "the network name or password has quotes"; state "mode=off" "error=bad network"; return 1;; esac
    {
        echo "ctrl_interface=$W/wpa"
        echo "network={"
        echo "    ssid=\"$ssid\""
        echo "    scan_ssid=1"
        if [ -n "$psk" ]; then echo "    psk=\"$psk\""; else echo "    key_mgmt=NONE"; fi
        echo "}"
    } > "$W/wpa.conf"
    chmod 600 "$W/wpa.conf"
    /system/bin/wpa_supplicant -B -Dnl80211 -i $IF -c "$W/wpa.conf" -P "$W/wpa.pid" >> "$W/share.log" 2>&1 \
        || { log "wpa_supplicant did not start (logcat -s wpa_supplicant)"; return 1; }
    i=0
    until /system/bin/wpa_cli -p "$W/wpa" -i $IF status 2>/dev/null | grep -q '^wpa_state=COMPLETED'; do
        i=$((i + 1))
        [ $i -ge 100 ] && { log "could not join \"$ssid\" within 20 s"; state "mode=off" "error=could not join"; return 1; }
        sleep 0.2
    done
    cat > "$W/dhcp.sh" <<'EOF'
#!/system/bin/sh
case "$1" in
    bound|renew)
        ip addr flush dev "$interface"
        ip addr add "$ip/${mask:-24}" dev "$interface"
        echo "$ip" > "${0%/*}/dhcp.ip" ;;
    deconfig)
        ip addr flush dev "$interface"
        rm -f "${0%/*}/dhcp.ip" ;;
esac
EOF
    chmod 755 "$W/dhcp.sh"
    rm -f "$W/dhcp.ip"
    /system/xbin/busybox udhcpc -i $IF -b -t 8 -T 2 -A 5 -p "$W/udhcpc.pid" -s "$W/dhcp.sh" >> "$W/share.log" 2>&1
    i=0
    while [ ! -s "$W/dhcp.ip" ]; do
        i=$((i + 1))
        [ $i -ge 100 ] && { log "\"$ssid\" gave no address within 20 s"; state "mode=off" "error=no address"; return 1; }
        sleep 0.2
    done
    ip=$(cat "$W/dhcp.ip")
    log "joined \"$ssid\", the goggles at $ip"
    state "mode=join" "ip=$ip" "port=$PORT" "ssid=$ssid"
}

mode=${1:-status}
case "$mode" in
    off)
        wifi_off
        stop_pid "$O/cast.pid"
        state "mode=off"
        log "off" ;;
    cable)
        wifi_off
        cast_on || { state "mode=off" "error=no picture server"; exit 1; }
        state "mode=cable" "ip=127.0.0.1" "port=$PORT"
        log "through the cable" ;;
    hotspot|join)
        state "mode=$mode" "busy=1"
        wifi_off
        if radio_taken; then log "the WiFi is in use by the goggles"; fail "WiFi in use"; fi
        driver_up || fail "no WiFi"
        if [ "$mode" = hotspot ]; then cast_on $AP_IP; else cast_on; fi || fail "no picture server"
        if [ "$mode" = hotspot ]; then hotspot_on || fail "no hotspot"
        else join_on || fail "could not join"
        fi ;;
    status)
        cat "$O/share.state" 2>/dev/null || echo "mode=off" ;;
    *)
        echo "usage: djai_share.sh cable|hotspot|join|off|status" >&2
        exit 2 ;;
esac
