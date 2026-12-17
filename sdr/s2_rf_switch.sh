#!/system/bin/sh
# s2_rf_switch.sh — 100% On-Device Volatile Analog RF Setup & Stock Revert
#
# Runs completely standalone inside DJI Goggles 3 (e3t_zv902) or Goggles N3 (e3t_zv300)
# with ZERO PC/USB host required and ZERO writes to /vendor or /system.
#
# Usage (on goggles):
#   /system/bin/sh /data/local/tmp/odji/s2_rf_switch.sh setup
#   /system/bin/sh /data/local/tmp/odji/s2_rf_switch.sh revert
#   /system/bin/sh /data/local/tmp/odji/s2_rf_switch.sh status
#
# Writes live popup progress to /tmp/odji-rf-popup.txt (STATE|PCT|LINE1|LINE2)
# which mod_sdr_view.so renders as a centered modal overlay inside dji_glasses.
#
# STRICTLY RECEIVE ONLY. 100% volatile RAM only — cancelling out or rebooting
# the goggles completely clears the analog image and restores stock DJI O4 RF.

ODJI_DIR="/data/local/tmp/odji"
VENDOR_ODJI="/vendor/odji"
if [ -x "$VENDOR_ODJI/die_probe" ]; then
    DIE_PROBE="$VENDOR_ODJI/die_probe"
else
    DIE_PROBE="/data/local/tmp/die_probe"
fi
if [ -x "$VENDOR_ODJI/s2_usb3_ctl" ]; then
    USB3_CTL="$VENDOR_ODJI/s2_usb3_ctl"
else
    USB3_CTL="/data/local/tmp/s2_usb3_ctl"
fi
POPUP_FILE="/tmp/odji-rf-popup.txt"
POPUP_TMP="/tmp/odji-rf-popup.tmp"
UART_LOG="/tmp/odji-lk-uart.log"
LOCK_DIR="/tmp/odji-rf-switch.lock"
LOG_FILE="$ODJI_DIR/rf-switch.log"

UART_PID=""
LOCK_HELD=0

mkdir -p "$ODJI_DIR" 2>/dev/null || true

log_msg() {
    up="$(cut -d' ' -f1 /proc/uptime 2>/dev/null)"
    printf '[rf-switch %s] %s\n' "$up" "$1" >> "$LOG_FILE" 2>/dev/null || true
    printf '[rf-switch] %s\n' "$1"
}

popup_set() {
    # $1=STATE (SETUP|REVERT|DONE|ERROR) $2=PCT $3=LINE1 $4=LINE2
    printf '%s|%s|%s|%s\n' "$1" "$2" "$3" "$4" > "$POPUP_TMP" 2>/dev/null || return 0
    mv -f "$POPUP_TMP" "$POPUP_FILE" 2>/dev/null || true
}

popup_clear() {
    rm -f "$POPUP_FILE" "$POPUP_TMP" 2>/dev/null || true
}

stop_uart_reader() {
    if [ -n "$UART_PID" ]; then
        kill "$UART_PID" 2>/dev/null || true
        wait "$UART_PID" 2>/dev/null || true
        UART_PID=""
    fi
}

cleanup_all() {
    stop_uart_reader
    if [ "$LOCK_HELD" -eq 1 ]; then
        rm -rf "$LOCK_DIR" 2>/dev/null || true
        LOCK_HELD=0
    fi
}

trap 'cleanup_all' EXIT INT TERM

acquire_lock() {
    if mkdir "$LOCK_DIR" 2>/dev/null; then
        echo "$$" > "$LOCK_DIR/pid" 2>/dev/null || true
        LOCK_HELD=1
        return 0
    fi
    # Check for stale lock
    old_pid="$(cat "$LOCK_DIR/pid" 2>/dev/null || true)"
    if [ -n "$old_pid" ] && ! kill -0 "$old_pid" 2>/dev/null; then
        rm -rf "$LOCK_DIR" 2>/dev/null || true
        if mkdir "$LOCK_DIR" 2>/dev/null; then
            echo "$$" > "$LOCK_DIR/pid" 2>/dev/null || true
            LOCK_HELD=1
            return 0
        fi
    fi
    log_msg "another rf-switch operation is already running (pid=$old_pid)"
    return 1
}

find_usb_devnode() {
    want_v="$1"
    want_p="$2"
    tries=$(( $3 * 5 / 2 )) # caller counts 250 ms tries; we look every 100 ms
    i=0
    while [ "$i" -lt "$tries" ]; do
        for d in /sys/bus/usb/devices/*; do
            [ -f "$d/idVendor" ] || continue
            v="$(cat "$d/idVendor" 2>/dev/null || true)"
            p="$(cat "$d/idProduct" 2>/dev/null || true)"
            if [ "$v" = "$want_v" ] && [ "$p" = "$want_p" ]; then
                b="$(cat "$d/busnum" 2>/dev/null || true)"
                a="$(cat "$d/devnum" 2>/dev/null || true)"
                if [ -n "$b" ] && [ -n "$a" ]; then
                    printf '/dev/bus/usb/%03d/%03d\n' "$b" "$a"
                    return 0
                fi
            fi
        done
        usleep 100000 2>/dev/null || sleep 1
        i=$((i + 1))
    done
    return 1
}

# Wait until the stock digital agent has really stopped (at most ~0.6 s).
wait_agent_gone() {
    i=0
    while [ "$i" -lt 12 ] && pidof dji_sdrs_agent >/dev/null 2>&1; do
        usleep 50000 2>/dev/null || sleep 1
        i=$((i + 1))
    done
}

pulse_gpio0_reset() {
    if [ ! -e /sys/class/gpio/gpio0/value ]; then
        echo 0 > /sys/class/gpio/export 2>/dev/null || true
        echo out > /sys/class/gpio/gpio0/direction 2>/dev/null || true
    fi
    echo 0 > /sys/class/gpio/gpio0/value 2>/dev/null || return 1
    usleep 30000 2>/dev/null || sleep 1
    echo 1 > /sys/class/gpio/gpio0/value 2>/dev/null || return 1
    return 0
}

uart_log_size() {
    stat -c %s "$UART_LOG" 2>/dev/null || echo 0
}

lk_start_uart() {
    rm -f "$UART_LOG"
    : > "$UART_LOG"
    stty -F /dev/ttyS1 921600 raw -echo -iuclc 2>/dev/null || true
    cat /dev/ttyS1 >> "$UART_LOG" 2>/dev/null &
    UART_PID=$!
    usleep 250000 2>/dev/null || sleep 1
}

lk_send_cmd() {
    cmd="$1"
    wait_us="${2:-200000}"
    off="$(uart_log_size)"
    printf '%s\r' "$cmd" > /dev/ttyS1 2>/dev/null || return 1
    usleep "$wait_us" 2>/dev/null || sleep 1
    tail -c "+$((off + 1))" "$UART_LOG" 2>/dev/null || true
}

lk_sync_prompt() {
    tries=0
    while [ "$tries" -lt 6 ]; do
        out="$(lk_send_cmd "" 250000)"
        case "$out" in
            *"]"*) return 0 ;;
        esac
        tries=$((tries + 1))
    done
    return 1
}

do_hw_revert() {
    rm -f /tmp/odji-sdr-canvas.bin /tmp/odji-sdr-canvas.tmp 2>/dev/null || true
    setprop dji.sdrs_agent_service 0 2>/dev/null || true
    usleep 400000 2>/dev/null || sleep 1
    pulse_gpio0_reset || true
    usleep 300000 2>/dev/null || sleep 1
    setprop dji.sdrs_agent_service 1 2>/dev/null || true
    # Wait up to 14s for stock 2ca3:1020
    if node="$(find_usb_devnode 2ca3 1020 56)"; then
        log_msg "stock Sparrow2 2ca3:1020 restored at $node"
        return 0
    fi
    log_msg "warning: timed out waiting for stock 2ca3:1020"
    return 1
}

cmd_status() {
    if [ -x "$USB3_CTL" ] && "$USB3_CTL" ping >/dev/null 2>&1; then
        echo "ANALOG_HOOKED"
        return 0
    fi
    if find_usb_devnode 2ca3 1020 1 >/dev/null 2>&1; then
        echo "STOCK_DIGITAL"
        return 0
    fi
    echo "OFFLINE"
    return 1
}

cmd_revert() {
    acquire_lock || return 1
    log_msg "=== REVERT to stock DJI O4 digital RF ==="
    popup_set "REVERT" "20" "REVERTING TO STOCK DIGITAL RF..." "STOPPING ANALOG RECEIVER"
    rm -f /tmp/odji-sdr-canvas.bin /tmp/odji-sdr-canvas.tmp 2>/dev/null || true
    setprop dji.sdrs_agent_service 0 2>/dev/null || true
    usleep 400000 2>/dev/null || sleep 1

    popup_set "REVERT" "50" "REVERTING TO STOCK DIGITAL RF..." "WIPING VOLATILE RF RAM (HW RESET)"
    pulse_gpio0_reset || true
    usleep 300000 2>/dev/null || sleep 1

    popup_set "REVERT" "75" "REVERTING TO STOCK DIGITAL RF..." "RESTARTING STOCK DJI O4 DIGITAL LINK"
    setprop dji.sdrs_agent_service 1 2>/dev/null || true

    if node="$(find_usb_devnode 2ca3 1020 56)"; then
        log_msg "revert OK: stock 2ca3:1020 at $node"
        popup_set "DONE" "100" "STOCK DIGITAL RF RESTORED" "VOLATILE ANALOG IMAGE CLEARED"
        usleep 200000 2>/dev/null || true
        popup_clear
        return 0
    fi

    log_msg "revert warning: 2ca3:1020 not seen within 14s"
    popup_set "ERROR" "0" "REVERT TIMEOUT" "REBOOT GOGGLES FOR STOCK DIGITAL RF"
    sleep 2
    popup_clear
    return 1
}

fail_and_revert() {
    reason="$1"
    log_msg "SETUP ERROR: $reason -> auto-reverting to stock"
    stop_uart_reader
    popup_set "ERROR" "0" "ANALOG RF SETUP FAILED" "AUTO-REVERTING TO STOCK DIGITAL RF..."
    do_hw_revert || true
    sleep 2
    popup_clear
    return 1
}

cmd_setup() {
    acquire_lock || return 1
    log_msg "=== SETUP volatile Analog RF image ==="

    # Fast path: hook already active in Sparrow2 RAM
    if [ -x "$USB3_CTL" ] && "$USB3_CTL" ping >/dev/null 2>&1; then
        log_msg "Sparrow2 analog RX hook already active"
        popup_clear
        return 0
    fi

    # Detect target goggles hardware profile
    prod="$(getprop ro.product.device 2>/dev/null || true)"
    case "$prod" in
        e3t_zv902)
            HOOK_BIN="$VENDOR_ODJI/s2_ap_hook_g3.bin"
            [ -f "$HOOK_BIN" ] || HOOK_BIN="$ODJI_DIR/s2_ap_hook_g3.bin"
            [ -f "$HOOK_BIN" ] || HOOK_BIN="/data/local/tmp/s2_ap_hook.bin"
            # $ODJI_DIR/alt_hook: the alternative hook (sdr/althook) and its second-core image instead
            if [ -f "$ODJI_DIR/alt_hook" ] && [ -f "$ODJI_DIR/s2_ap_hook_alt.bin" ]; then
                HOOK_BIN="$ODJI_DIR/s2_ap_hook_alt.bin"
                ALT_HOOK=1
            fi
            # The default: the second alternative hook (sdr/tghook), I/Q of all four receivers to the goggles, combined
            # and decoded by the daemon. $ODJI_DIR/own_hook (or alt_hook) keeps the hook above. $ODJI_DIR/tg_hook tells
            # the daemon which hook is in the radio.
            TG_BIN="$VENDOR_ODJI/s2_ap_hook_tg.bin"
            [ -f "$TG_BIN" ] || TG_BIN="$ODJI_DIR/s2_ap_hook_tg.bin"
            if [ ! -f "$ODJI_DIR/own_hook" ] && [ "${ALT_HOOK:-0}" != 1 ] && [ -f "$TG_BIN" ]; then
                HOOK_BIN="$TG_BIN"
                ALT_HOOK=0
                TG_HOOK=1
                touch "$ODJI_DIR/tg_hook" 2>/dev/null || true
            else
                rm -f "$ODJI_DIR/tg_hook" 2>/dev/null || true
            fi
            OMC_CHECK_ADDR="0x894"
            OMC_SLOT="0x898"
            EXPECTED_OMC="0000a625"
            L1C_CHECK_ADDR="0x71047084"
            PROFILE_NAME="Goggles 3"
            ;;
        e3t_zv300)
            HOOK_BIN="$VENDOR_ODJI/s2_ap_hook.bin"
            [ -f "$HOOK_BIN" ] || HOOK_BIN="$ODJI_DIR/s2_ap_hook.bin"
            [ -f "$HOOK_BIN" ] || HOOK_BIN="/data/local/tmp/s2_ap_hook.bin"
            OMC_CHECK_ADDR="0x88c"
            OMC_SLOT="0x890"
            EXPECTED_OMC="00028781"
            L1C_CHECK_ADDR="0x71047e3c"
            PROFILE_NAME="Goggles N3"
            ;;
        *)
            fail_and_revert "unsupported device: $prod"
            return 1
            ;;
    esac

    if [ ! -x "$DIE_PROBE" ]; then
        fail_and_revert "missing $DIE_PROBE"
        return 1
    fi
    if [ ! -f "$HOOK_BIN" ]; then
        fail_and_revert "missing $HOOK_BIN"
        return 1
    fi

    hook_sz="$(stat -c %s "$HOOK_BIN" 2>/dev/null || echo 0)"
    if [ "$hook_sz" -lt 256 ] || [ "$hook_sz" -gt 24576 ]; then
        fail_and_revert "invalid hook size: $hook_sz"
        return 1
    fi
    copy_sz=$(( (hook_sz + 4095) & ~4095 ))
    copy_hex="$(printf '0x%x' "$copy_sz")"
    log_msg "profile=$PROFILE_NAME ($prod) hook=$HOOK_BIN (${hook_sz}B -> $copy_hex)"

    popup_set "SETUP" "8" "SETTING UP ANALOG RF..." "STOPPING STOCK DIGITAL AGENT (RAM ONLY)"
    setprop dji.sdrs_agent_service 0 2>/dev/null || true
    wait_agent_gone

    popup_set "SETUP" "16" "SETTING UP ANALOG RF..." "RESETTING SPARROW2 TO BOOTROM"
    pulse_gpio0_reset || { fail_and_revert "gpio0 reset failed"; return 1; }
    br_node="$(find_usb_devnode 2ca3 0040 32)" || { fail_and_revert "BootROM 2ca3:0040 timeout"; return 1; }
    log_msg "BootROM at $br_node"

    popup_set "SETUP" "24" "SETTING UP ANALOG RF..." "LOADING SPARROW2 LK BOOTLOADER"
    out="$(DIE_PROBE_ALLOW_SEND=1 "$DIE_PROBE" "$br_node" brload /vendor/modem_firmware/sparrow2/bootarea.img 2>&1)"
    case "$out" in
        *"brload OK"*) ;;
        *) fail_and_revert "brload failed: $out"; return 1 ;;
    esac

    lk_node="$(find_usb_devnode 18d1 d00d 32)" || { fail_and_revert "LK 18d1:d00d timeout"; return 1; }
    log_msg "LK fastboot at $lk_node"

    popup_set "SETUP" "32" "SETTING UP ANALOG RF..." "SYNCING SPARROW2 LK CONSOLE"
    lk_start_uart
    lk_sync_prompt || { fail_and_revert "LK UART prompt sync failed"; return 1; }
    lk_send_cmd "mb 0x6110bcc9 0x57" 200000 >/dev/null

    # Stage all 12 stock images into volatile Sparrow2 RAM
    stage_idx=0
    for spec in \
        "modem-pub_key:/vendor/modem_firmware/sparrow2/bootarea.img" \
        "modem-sparrow-scp:/vendor/modem_firmware/sparrow2/scp.img" \
        "modem-sparrow-info:/cali/sdr/nvram/share_info.bin" \
        "modem-sparrow-amt:/cali/sdr/nvram/amt.bin" \
        "modem-sparrow-pwr:/vendor/modem_firmware/sparrow2/pwr.bin" \
        "modem-sparrow-cpnvram:/cali/sdr/nvram/cp_nvram.bin" \
        "modem-sparrow-rfnvram:/cali/sdr/nvram/rf_nvram.bin" \
        "modem-sparrow-ipc:/vendor/modem_firmware/sparrow2/ipc.bin" \
        "modem-sparrow-dsp:/vendor/modem_firmware/sparrow2/dsp.img" \
        "modem-sparrow-l1c:/vendor/modem_firmware/sparrow2/l1c.img" \
        "modem-sparrow-cp:/vendor/modem_firmware/sparrow2/cp.img" \
        "modem-sparrow-ap:/vendor/modem_firmware/sparrow2/ap.img"
    do
        stage_idx=$((stage_idx + 1))
        part="${spec%%:*}"
        img="${spec#*:}"
        pct=$((34 + stage_idx * 3))
        popup_set "SETUP" "$pct" "SETTING UP ANALOG RF..." "STAGING VOLATILE FIRMWARE ($stage_idx/12)"
        out="$(DIE_PROBE_ALLOW_SEND=1 "$DIE_PROBE" "$lk_node" fbflash "$part" "$img" 2>&1)"
        case "$out" in
            *OKAY*) ;;
            *) fail_and_revert "fbflash $part failed: $out"; return 1 ;;
        esac
    done
    log_msg "all 12 stock images staged"

    lk_sync_prompt || { fail_and_revert "LK prompt lost after staging"; return 1; }

    popup_set "SETUP" "74" "SETTING UP ANALOG RF..." "VERIFYING & LOADING VOLATILE RX HOOK"
    pre="$(lk_send_cmd "dw $OMC_CHECK_ADDR 8" 250000)"
    if ! printf '%s' "$pre" | grep -qi "$EXPECTED_OMC"; then
        fail_and_revert "OMC slot check failed at $OMC_CHECK_ADDR (expected $EXPECTED_OMC): $pre"
        return 1
    fi

    out="$(DIE_PROBE_ALLOW_SEND=1 "$DIE_PROBE" "$lk_node" fbdownload "$HOOK_BIN" 2>&1)"
    case "$out" in
        *OKAY*) ;;
        *) fail_and_revert "fbdownload hook failed: $out"; return 1 ;;
    esac
    lk_sync_prompt || { fail_and_revert "LK prompt lost after fbdownload"; return 1; }

    lk_send_cmd "mc 0x61128000 0x51000 $copy_hex" 250000 >/dev/null
    lk_send_cmd "mw $OMC_SLOT 0x00051001" 200000 >/dev/null

    # Four-receiver combining on the radio's second core (set-x4 4): its image into unused CP ITCM, the
    # mailbox cleared, the CP's idle loop turned into a branch to it. Only on the firmware whose idle
    # loop is the expected word; skipped with $ODJI_DIR/no_cp_fuse or without the image.
    CP_BIN="$VENDOR_ODJI/s2_cp_fuse.bin"
    [ -f "$CP_BIN" ] || CP_BIN="$ODJI_DIR/s2_cp_fuse.bin"
    CP_MBOX=0x733bc000
    if [ "${ALT_HOOK:-0}" = 1 ]; then CP_BIN="$ODJI_DIR/s2_cp_alt.bin"; CP_MBOX=0x611ff000; fi
    if [ "${TG_HOOK:-0}" = 1 ]; then CP_BIN=/nonexistent; fi     # it combines on the goggles, not on the second core
    if [ -f "$CP_BIN" ] && [ ! -f "$ODJI_DIR/no_cp_fuse" ]; then
        idle="$(lk_send_cmd "dw 0x70004118 1" 200000)"
        if printf '%s' "$idle" | grep -qi "e7fdbf30"; then
            cp_len_hex="$(printf '0x%x' "$(wc -c < "$CP_BIN" | tr -d ' ')")"
            out="$(DIE_PROBE_ALLOW_SEND=1 "$DIE_PROBE" "$lk_node" fbdownload "$CP_BIN" 2>&1)"
            if printf '%s' "$out" | grep -q OKAY && lk_sync_prompt; then
                lk_send_cmd "mc 0x61128000 0x7006e500 $cp_len_hex" 250000 >/dev/null
                first="$(od -A n -t x4 -N 4 "$CP_BIN" | tr -d ' ')"
                if lk_send_cmd "dw 0x7006e500 1" 200000 | grep -qi "$first"; then
                    off=0
                    while [ "$off" -lt 56 ]; do
                        lk_send_cmd "mw $(printf '0x%x' $((CP_MBOX + off))) 0x00000000" 60000 >/dev/null
                        off=$((off + 4))
                    done
                    # park the CP on 0x4118 (b .) first: a single 32-bit store of the branch could be taken half-written
                    lk_send_cmd "mw 0x70004118 0xe7fde7fe" 60000 >/dev/null
                    usleep 20000 2>/dev/null || sleep 1
                    lk_send_cmd "mw 0x70004118 0xb9f2f06a" 60000 >/dev/null
                    if lk_send_cmd "dw 0x70004118 1" 200000 | grep -qi "b9f2f06a"; then
                        log_msg "second-core combiner loaded ($cp_len_hex bytes)"
                    else
                        log_msg "warning: CP idle branch not confirmed"
                    fi
                else
                    log_msg "warning: CP image readback mismatch, second core left stock"
                fi
            else
                log_msg "warning: CP image download failed: $out"
                lk_sync_prompt
            fi
        else
            log_msg "CP idle word not the expected one ($idle): second core left stock"
        fi
    fi

    # Expand L1C calibrated Band 4 in volatile RAM to 5470.5-5969.5 MHz (RX only)
    popup_set "SETUP" "80" "SETTING UP ANALOG RF..." "EXPANDING 5.8 GHZ ANALOG RX BAND"
    pre_l1c="$(lk_send_cmd "dw $L1C_CHECK_ADDR 4" 250000)"
    # not with tg_hook: that hook tunes, holds the search and sets the gain itself, on the stock search code
    if [ "${TG_HOOK:-0}" = 1 ]; then
        log_msg "tg hook: L1C left stock"
    elif printf '%s' "$pre_l1c" | grep -qi "0a8009eb"; then
        if [ "$prod" = "e3t_zv902" ]; then
            lk_send_cmd "mw 0x71047078 0x00000000" 60000 >/dev/null
            lk_send_cmd "mw 0x71047084 0x0adf08ec" 60000 >/dev/null
            lk_send_cmd "mw 0x71047088 0x00537924" 60000 >/dev/null
            lk_send_cmd "mw 0x71047090 0x00000000" 60000 >/dev/null
            lk_send_cmd "mw 0x710493f4 0x00000888" 60000 >/dev/null
            lk_send_cmd "mw 0x710493f8 0x000008ec" 60000 >/dev/null
            lk_send_cmd "mw 0x71049408 0x01f40000" 60000 >/dev/null
            lk_send_cmd "mw 0x7104940c 0x02270000" 60000 >/dev/null
            # Lock G3 L1C2 idle scan state permanently in rx_state==2 (100% continuous 5.8 GHz RX,
            # eliminates 320ms/480ms mute window -> enables 50/60 FPS low-latency analog video!)
            pre_l1c2="$(lk_send_cmd "dw 0x7302a860 1" 200000)"
            if printf '%s' "$pre_l1c2" | grep -qi "faf1fbb2"; then
                lk_send_cmd "mw 0x7302a710 0x0a02f04f" 60000 >/dev/null
                lk_send_cmd "mw 0x7302a798 0xf04f1012" 60000 >/dev/null
                lk_send_cmd "mw 0x7302a79c 0x98260a02" 60000 >/dev/null
                lk_send_cmd "mw 0x7302a860 0x0a02f04f" 60000 >/dev/null
                lk_send_cmd "mw 0x7302a890 0xd10fa00e" 60000 >/dev/null
                log_msg "L1C2 continuous 5.8 GHz RX lock applied (rx_state=2 100%)"
                # Experimental, OFF by default: stop the receiver's random 6 ms DMA
                # pauses at their source instead of concealing them afterwards.
                # Switch on:  touch /data/local/tmp/odji/rx_nostall   (then re-enter analog)
                # Switch off: rm that file and reboot (RAM only, a reboot is always stock).
                # Only reached on the firmware build verified by the guard above; the
                # word found before the write is logged so it can be put back by hand.
                if [ -f "$ODJI_DIR/rx_nostall" ]; then
                    pre_ns="$(lk_send_cmd "dw 0x730572e4 1" 200000 | tr -d '\r' | tail -n 2 | tr '\n' ' ')"
                    lk_send_cmd "mw 0x730572e4 0xbf00bf00" 60000 >/dev/null
                    post_ns="$(lk_send_cmd "dw 0x730572e4 1" 200000 | tr -d '\r' | tail -n 2 | tr '\n' ' ')"
                    log_msg "rx_nostall (experimental): before [$pre_ns] after [$post_ns]"
                fi
            fi
        else
            lk_send_cmd "mw 0x71047e30 0x00000000" 60000 >/dev/null
            lk_send_cmd "mw 0x71047e3c 0x0adf08ec" 60000 >/dev/null
            lk_send_cmd "mw 0x71047e40 0x00537924" 60000 >/dev/null
            lk_send_cmd "mw 0x71047e48 0x00000000" 60000 >/dev/null
            lk_send_cmd "mw 0x7104b054 0x00000888" 60000 >/dev/null
            lk_send_cmd "mw 0x7104b058 0x000008ec" 60000 >/dev/null
            lk_send_cmd "mw 0x7104b064 0x00000064" 60000 >/dev/null
            lk_send_cmd "mw 0x7104b068 0x000001f4" 60000 >/dev/null
        fi
        log_msg "L1C Band 4 expanded to 5470.5-5969.5 MHz"
    else
        log_msg "warning: L1C check mismatch at $L1C_CHECK_ADDR ($pre_l1c), continuing"
    fi

    # Redirect data-partition tbb entries to stock AP boot path 0x6110bcd4
    popup_set "SETUP" "86" "SETTING UP ANALOG RF..." "BOOTING VOLATILE ANALOG RF IMAGE"
    for addr in 0x6110bcca 0x6110bccb 0x6110bccc 0x6110bccd 0x6110bcce 0x6110bcd0 0x6110bcd1; do
        lk_send_cmd "mb $addr 0x06" 60000 >/dev/null
    done

    DIE_PROBE_ALLOW_SEND=1 "$DIE_PROBE" "$lk_node" fbflash modem-sparrow-dsp /vendor/modem_firmware/sparrow2/dsp.img >/dev/null 2>&1 || true
    stop_uart_reader
    log_msg "analog image booting"

    node="$(find_usb_devnode 2ca3 1020 32)" || { fail_and_revert "hooked AP 2ca3:1020 timeout"; return 1; }
    log_msg "hooked AP enumerated 2ca3:1020 at $node"

    popup_set "SETUP" "92" "SETTING UP ANALOG RF..." "STARTING 5.8 GHZ RF FRONT-END"
    # tg_hook: the stock radio service stays off while that hook runs (it writes the radio's calibration back)
    [ "${TG_HOOK:-0}" = 1 ] || setprop dji.sdrs_agent_service 1 2>/dev/null || true
    sleep 2

    popup_set "SETUP" "96" "SETTING UP ANALOG RF..." "VERIFYING ANALOG RX LINK"
    tries=0
    while [ "$tries" -lt 24 ]; do
        if [ -x "$USB3_CTL" ] && "$USB3_CTL" ping >/dev/null 2>&1; then
            log_msg "SETUP OK: Sparrow2 volatile Analog RX online!"
            popup_set "DONE" "100" "ANALOG SOURCE READY" "VOLATILE RAM ONLY - REBOOT RESTORES STOCK"
            usleep 200000 2>/dev/null || true
            popup_clear
            return 0
        fi
        usleep 250000 2>/dev/null || sleep 1
        tries=$((tries + 1))
    done

    fail_and_revert "post-bringup ping failed"
    return 1
}

case "${1:-status}" in
    setup)  cmd_setup ;;
    revert) cmd_revert ;;
    status) cmd_status ;;
    *)
        echo "Usage: $0 {setup|revert|status}" >&2
        exit 2
        ;;
esac
