#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
WORK="$(mktemp -d)"
trap 'find "$WORK" -type f -delete; find "$WORK" -depth -type d -empty -delete' EXIT
cd "$ROOT"

MAKEFLAGS= MFLAGS= make --no-print-directory "OUT_DIR=$WORK" overlays
for board in pi4 pi5; do
    blob="$WORK/overlays/audiox-hat-v1-$board.dtbo"
    test -f "$blob"
    fdtget "$blob" /__fixups__ i2s_clk_consumer >/dev/null
    if [[ "$board" == pi4 ]]; then
        sound='/fragment@1/__overlay__/audiox-sound'
    else
        sound='/fragment@2/__overlay__/audiox-sound'
    fi
    test "$(fdtget "$blob" "$sound" compatible)" = "simple-audio-card"
    for spec in '0 playback' '1 capture'; do
        read -r index direction <<< "$spec"
        link="$sound/simple-audio-card,dai-link@$index"
        master="$(fdtget "$blob" "$link/codec" phandle)"
        test "$(fdtget "$blob" "$link" bitclock-master)" = "$master"
        test "$(fdtget "$blob" "$link" frame-master)" = "$master"
        fdtget -p "$blob" "$link" | grep -Fxq "$direction-only"
    done
    if [[ "$board" == pi4 ]]; then
        root=/fragment@1/__overlay__
        base=out/firmware/boot/bcm2711-rpi-4-b.dtb
        gpio_symbol=gpio
    else
        root=/fragment@2/__overlay__
        test "$(fdtget "$blob" /fragment@1/__overlay__/audiox_i2s1_18_27 function)" = "i2s1"
        test "$(fdtget "$blob" /fragment@1/__overlay__/audiox_i2s1_18_27 pins)" = \
            "gpio18 gpio19 gpio20 gpio21 gpio22 gpio23 gpio24 gpio25 gpio26 gpio27"
        base=out/firmware/boot/bcm2712-rpi-5-b.dtb
        gpio_symbol=rp1_gpio
    fi
    test "$(fdtget "$blob" "$root/audiox-fan-pwm" compatible)" = "pwm-gpio"
    test "$(fdtget "$blob" "$root/audiox-fan-pwm" '#pwm-cells')" = "3"
    test "$(fdtget "$blob" "$root/audiox-fan" compatible)" = "pwm-fan"
    test "$(fdtget "$blob" "$root/audiox-fan" pwms)" = \
        "$(fdtget "$blob" "$root/audiox-fan-pwm" phandle) 0 40000 1"
    test "$(fdtget "$blob" "$root/audiox-fan" interrupts)" = "16 2"
    test "$(fdtget "$blob" "$root/audiox-fan" fan-shutdown-percent)" = "100"
    if fdtget -p "$blob" "$root/audiox-fan" | grep -Fxq cooling-levels; then
        echo "$board HAT fan must not register as a thermal cooling device" >&2
        exit 1
    fi
    if [[ -f "$base" ]]; then
        fdtoverlay -i "$base" -o "$WORK/$board.dtb" "$blob"
        gpio_node="$(fdtget "$base" /__symbols__ "$gpio_symbol")"
        gpio_phandle="$(fdtget "$base" "$gpio_node" phandle)"
        test "$(fdtget "$WORK/$board.dtb" /audiox-fan-pwm gpios)" = "$gpio_phandle 17 0"
        test "$(fdtget "$WORK/$board.dtb" /audiox-fan interrupt-parent)" = "$gpio_phandle"
        if [[ "$board" == pi5 ]]; then
            test "$(fdtget "$WORK/$board.dtb" /cooling_fan pwms)" = "$(fdtget "$base" /cooling_fan pwms)"
        fi
    fi
done
test "$(fdtget "$WORK/overlays/audiox-hat-v1-pi4.dtbo" / compatible)" = "brcm,bcm2711"
test "$(fdtget "$WORK/overlays/audiox-hat-v1-pi5.dtbo" / compatible)" = "brcm,bcm2712"

MAKEFLAGS= MFLAGS= make --no-print-directory -n "OUT_DIR=$WORK" \
    -W config/overlays/audiox-hat-v1-pi4.dts overlays > "$WORK/rebuild"
grep -Fq 'audiox-hat-v1-pi4.dts' "$WORK/rebuild"
if grep -Fq 'audiox-hat-v1-pi5.dts' "$WORK/rebuild"; then
    echo "unchanged Pi 5 overlay was unnecessarily rebuilt" >&2
    exit 1
fi

if MAKEFLAGS= MFLAGS= make --no-print-directory "OUT_DIR=$WORK/failure" DTC=false overlays; then
    echo "overlay build succeeded despite compiler failure" >&2
    exit 1
fi
test ! -e "$WORK/failure/overlays/audiox-hat-v1-pi4.dtbo"
test ! -e "$WORK/failure/overlays/audiox-hat-v1-pi5.dtbo"
echo "PASS: local overlays compile, rebuild independently, and report compiler failures"
