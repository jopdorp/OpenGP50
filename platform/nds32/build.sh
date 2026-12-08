#!/bin/bash
# Build the GP-5 standalone NDS32 app (linked at 0x10000, where the factory loader jumps).
# Andes toolchain (fw-build/andes) and our own sources only: nothing from the vendor SDK is compiled,
# included or linked. Each driver was checked against the vendor's register behaviour (tools/nds32_drvtest).
# The compiler is a set of 32-bit Linux programs: on Linux / WSL (x86_64) run this script directly,
#   bash platform/nds32/build.sh
# elsewhere (macOS) in a small Linux container, from the repo root:
#   docker run --rm --platform linux/386 -v "$PWD":/work debian:bookworm-slim bash /work/platform/nds32/build.sh
# platform/build_firmware.sh picks the right one.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
export PATH=$ROOT/fw-build/andes/v3s/nds32le-elf-mculib-v3s/bin:$PATH
APP=$ROOT/platform/nds32
FW=${GP5_FIRMWARE_DIR:-$ROOT/firmwares/${GP5_FIRMWARE:-passthrough}}/nds32     # the firmware's own UI / control code
O=$APP/out
if [ -n "${GP5_NDS32_OUT:-}" ]; then O=$ROOT/$GP5_NDS32_OUT
elif [ "${GP50_BOARD:-0}" = 1 ]; then O=$O/gp50; fi
mkdir -p "$O/gen"; cd "$O"; rm -f ./*.o ./*.su app.elf app.bin app.dis app.sym app.map app.ld init-default.c
INC="-I$APP -I$FW -I$FW/.. -I$APP/../dsp"   # $FW/..: the firmware's params.h (1.0)     # last: gp5_math.h / gp5_math.c, the maths both processors can use
CF="-std=gnu99 -DUI_PANEL -mcpu=d1088-spu -mext-dsp -mext-zol -mcmodel=medium -Os -g -Wall -fmessage-length=0 -fsingle-precision-constant -ffunction-sections -fdata-sections -fstack-usage $INC"   # -fstack-usage: stack_check.py (1.1)
LF=
BOARD=
if [ "${GP50_BOARD:-0}" = 1 ]; then
  CF="$CF -DGP50_BOARD=1"
  LF="-Wl,--mno-ex9"
  BOARD="$APP/board_gp50.c"
  CF="$CF -DGP5_BUILD_SHA=\"$(git -C "$ROOT" rev-parse --short=12 HEAD 2>/dev/null || echo unknown)$(git -C "$ROOT" diff --quiet HEAD 2>/dev/null || echo +)\" -DGP5_BUILD_TIME=${SOURCE_DATE_EPOCH:-$(date +%s)}u"
fi
if [ -n "${GP50_DAC_OFF:-}" ]; then CF="$CF -DGP50_DAC_OFF"; fi        # GP-50 bench build: the control chip's DACs off, as stock
PROBE=
if [ -n "${GP50_LOADER_PROBE:-}" ]; then CF="$CF -DGP50_LOADER_PROBE"; PROBE=$APP/loader_probe.c; fi   # GP-50 bench build: loader entry variants + boot record
if [ -n "${GP5_DEBUG_PEEK:-}" ]; then CF="$CF -DGP5_DEBUG_PEEK"; fi     # debug builds: 7E 0A / 7E 0B read registers over USB
if [ -n "${GP5_BT_TRACE:-}" ]; then CF="$CF -DGP5_BT_TRACE"; fi
if [ -n "${GP5_USB_TRACE:-}" ]; then CF="$CF -DGP5_USB_TRACE"; fi
if [ -n "${GP5_USB_DIAG:-}" ]; then CF="$CF -DGP5_USB_DIAG"; fi          # test builds: a log line about USB playback every 5 s        # trace builds: USB interrupts and SETUP packets in RAM (work/usb-audio/usb_audio_trace.py)
if [ -n "${GP5_USB_REC_RAMP:-}" ]; then CF="$CF -DGP5_USB_REC_RAMP"; fi   # test builds: USB recording = a frame counter       # debug builds: the Bluetooth trace and tallies in RAM (work/bluetooth/tools/bt_trace.py)
GEN=$O/gen                          # firmware.json -> flags + metadata block (platform/manifest.py, run by build_firmware.sh)
[ -f "$GEN/manifest.flags" ] || { echo "no $GEN/manifest.flags: build with platform/build_firmware.sh (it reads firmware.json)"; exit 1; }
CF="$CF $(cat "$GEN/manifest.flags")"; META="$GEN/gp5_meta.c"
# (No fused multiply-adds, -mext-fpu-fma: this processor's float unit hangs on them, measured 2026-11-16.)

USB_SRC=()                          # USB audio (firmware.json "usb_audio", on unless false): usb_audio.c
case " $CF " in *" -DGP5_USB_AUDIO "*) USB_SRC=("$APP/usb_audio.c") ;; esac
BT_SRC=()                           # Bluetooth (firmware.json "bluetooth": true): the radio, BLE, BLE-MIDI
case " $CF " in *" -DGP5_BLUETOOTH "*) BT_SRC=("$APP/bt/radio.c" "$APP/bt/ble.c" "$APP/bt/gp5_bt.c") ;; esac

# Platform (start-up, drivers in hal/, USB-MIDI, DSP link, LEDs, screen) + the firmware's own code.
for f in "$APP/main.c" "$APP/led.c" "$APP/usb_midi.c" "$APP/proto.c" "$APP/dsp_link.c" "$APP/dsp_ctl.c" "$APP/hal/gpio.c" "$APP/hal/wdg.c" "$APP/hal/spim.c" "$APP/hal/adc.c" "$APP/hal/uart0.c" "$APP/hal/timer.c" "$APP/hal/tick.c" "$APP/hal/backlight.c" "$APP/hal/clock.c" "$APP/hal/usb.c" "$APP/hal/flash.c" "$APP/hal/spis.c" "$APP/audio_link.c" "$APP/text.c" "$APP/gp5_store.c" "$APP/gp5_files.c" "$APP/gp5_params.c" "$APP/gp5_ui.c" "$APP/gp5_log.c" "$APP/gp5_tuner.c" "$APP/boot_guard.c" ${META:+"$META"} "$FW"/*.c \
         ${BT_SRC[@]+"${BT_SRC[@]}"} ${USB_SRC[@]+"${USB_SRC[@]}"} \
         "$APP/start/vectors.S" "$APP/start/startup.c" "$APP/start/irq.c" "$APP/start/cache.c" ${BOARD:+"$BOARD"} ${PROBE:+"$PROBE"}; do
  b=$(basename "$f"); X=
  [ "$b" = cache.c ] || [ "$b" = loader_probe.c ] && X=-mno-ext-zol      # no hardware-loop registers touched on the way to the factory loader
  [ "$b" = flash.c ] && X=-fno-toplevel-reorder   # keeps its no-EX9 / no-IFC brackets around the code
  nds32le-elf-gcc $CF $X -I"$APP/start" -c "$f" -o "${b%.*}.o"
done
nds32le-elf-gcc -E -P -x c -DGP50_BOARD="${GP50_BOARD:-0}" "$APP/start/app.ld" -o app.ld
nds32le-elf-gcc -Os -nostartfiles -static -mcmodel=medium -mext-dsp -mvh -T app.ld -Wl,--gc-sections -Wl,-Map,app.map \
  $LF -o app.elf ./*.o -ldsp
nds32le-elf-objcopy -O binary app.elf app.bin
nds32le-elf-objdump -d app.elf > app.dis
nds32le-elf-nm -n app.elf > app.sym
nds32le-elf-size app.elf
grep -E " (_start|main|gp5_stage|_stack|__data_start|_edata|__bss_start|_end)$" app.sym
