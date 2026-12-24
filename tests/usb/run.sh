#!/bin/bash
# USB keyboard test on UHCI and xHCI controllers (runs inside the build
# container).
#
# Boots modernDOS from UEFI (OVMF) several times and types at the DOS prompt
# through a USB keyboard (QEMU sendkey); the screen comes back over the
# serial mirror of the console:
#   - keyboard and mouse directly on a UHCI controller
#   - keyboard and mouse behind a hub
#   - like an older Mac: an EHCI controller with UHCI companions, the
#     keyboard behind a hub on an EHCI port (the ports must fall back to
#     the companions), booted from a stick on that controller, no PS/2
#     controller
#   - UHCI and xHCI: devices that come and go on root ports and hubs
#     ($PLUG: QEMU monitor commands sent before the typing, ';' between
#     them, a second apart)
#   - xHCI: keyboard and mouse behind a hub behind a hub
#
# Usage: tests/usb/run.sh [kernel.sys]

set -e
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
KERNEL=$(realpath "${1:-$ROOT/_output/gcc/kgc8632.sys}")
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
TEST="$ROOT/test"
. "$TEST/cfg.sh"
OVMF=/usr/share/ovmf/OVMF.fd
export MTOOLS_SKIP_CHECK=1

echo "== building"
make -s -C "$ROOT/mdvmm"
"$NASM" -f bin -o "$WORK/poweroff.com" "$ROOT/tests/mdvmm/poweroff.asm"
cd "$WORK"
printf 'SHELL=A:\\COMMAND.COM A:\\ /E:512 /P\r\n' > fdconfig.sys
printf '@ECHO OFF\r\nECHO USB TEST READY\r\n' > autoexec.bat
"$NASM" "$TEST/ldosboot/boot.asm" -w-user -I"$TEST/lmacros/" \
  -D_COMPAT_FREEDOS=1 -D_LBA=0 -D_USE_PART_INFO=0 -D_QUERY_GEOMETRY=0 \
  -D_FAT12 -D_UNIT=00h -o boot.bin
"$NASM" "$TEST/bootimg/bootimg.asm" -I ./ -I"$TEST/bootimg/" -I"$TEST/lmacros/" \
  -D_PAYLOADFILE="::rename,'$KERNEL',KERNEL.SYS,fdconfig.sys" \
  -D_BOOTPATCHFILE="'boot.bin'" \
  -D_WARN_DEFAULT_OFF=1 -D_WARN_TOOMANYFAT=0 -D_WARN_ALIGNDATA=0 \
  -D_MBR_PART_TYPE=ptFAT12 -D_BPE=12 -D_SPC=1 -D_SPI=2880 \
  -D_SPF=9 -D_NUMROOT=224 -D_UNIT=00h -o boot.img
mcopy -i boot.img /opt/fdos/bin/command.com ::COMMAND.COM
mcopy -i boot.img autoexec.bat ::AUTOEXEC.BAT
mcopy -i boot.img poweroff.com ::POWEROFF.COM
dd if=/dev/zero of=esp.img bs=1M count=16 status=none
mformat -i esp.img -h 64 -s 32 -t 16 ::
mmd -i esp.img ::/EFI ::/EFI/BOOT ::/MDOS
mcopy -i esp.img "$ROOT/mdvmm/build/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
mcopy -i esp.img boot.img ::/MDOS/BOOT.IMG

fail=0
run() {   # run name "log markers|..." -- qemu args
  local name=$1 markers=$2; shift 2
  rm -f debug.log serial.log mon.sock
  PLUG=$PLUG KEYS=$KEYS python3 - <<'PY' &
import os, socket, time
def text(path):
    try:
        return open(path, "rb").read()
    except OSError:
        return b""
names = {" ": "spc", ":": "shift-semicolon", "\\": "backslash", "\n": "ret", "-": "minus"}
def key(c):
    if c in names:
        return names[c]
    return "shift-" + c.lower() if c.isupper() else c
end = time.time() + 100
while time.time() < end and b"USB TEST READY" not in text("serial.log"):
    time.sleep(0.5)
time.sleep(2)
try:
    s = socket.socket(socket.AF_UNIX); s.connect("mon.sock")
    for c in filter(None, os.environ.get("PLUG", "").split(";")):
        s.sendall((c.strip() + "\n").encode())
        time.sleep(1)
    if os.environ.get("PLUG"):
        time.sleep(6)                   # UHCI root ports are looked at every few seconds
    for c in os.environ.get("KEYS", ""):  # first: what the case wants typed
        s.sendall(("sendkey %s\n" % key(c)).encode())
        time.sleep(0.25)
    for c in ("caps_lock", "caps_lock"):    # the light on, and off again
        s.sendall(("sendkey %s\n" % c).encode())
        time.sleep(0.5)
    for c in "ECHO Typed: aB3-usb\nA:\\POWEROFF\n":
        s.sendall(("sendkey %s\n" % key(c)).encode())
        time.sleep(0.15)
    time.sleep(1); s.close()
except OSError:
    pass
PY
  local typer=$!
  timeout --foreground 120 qemu-system-x86_64 -m 256 -bios "$OVMF" -display none -net none \
    "$@" \
    -debugcon file:debug.log -serial file:serial.log -no-reboot \
    -monitor unix:mon.sock,server,nowait </dev/null || true
  kill $typer 2>/dev/null || true
  echo "-- $name"
  [ -n "$KEEP" ] && cp debug.log "$KEEP/usb-${name%% *}.log" && cp serial.log "$KEEP/usb-${name%% *}.serial"
  grep -a "uhci:\|ehci:\|xhci:\|usbkbd: lights\|PANIC" debug.log | sed 's/\r$//; s/^/   /'
  local IFS='|' m
  for m in $markers; do
    if grep -aq "$m" debug.log; then echo "  ok   $name: $m"; else
      echo "  FAIL $name: log lacks '$m'"; fail=1; fi
  done
  if [ "${name%% *}" = "PS/2" ]; then
    if [ "$(grep -a "^kbd: PS/2 keyboard lights" debug.log | tr -d '\r' | tr '\n' ';')" = "kbd: PS/2 keyboard lights 02;kbd: PS/2 keyboard lights 06;kbd: PS/2 keyboard lights 02;" ]; then
      echo "  ok   $name: Caps Lock switches the keyboard's light on and off"; else
      echo "  FAIL $name: the keyboard's lights"; fail=1; grep -a "^kbd: PS/2" debug.log | sed 's/^/       /'; fi
  elif grep -aq "^usbkbd: lights 03" debug.log && [ "$(grep -a "^usbkbd: lights" debug.log | tail -1 | tr -d '\r')" = "usbkbd: lights 01" ] &&
     ! grep -aq "lights are not set" debug.log; then
    echo "  ok   $name: Caps Lock switches the keyboard's light on and off"; else
    echo "  FAIL $name: the keyboard's lights"; fail=1; fi
  if grep -aq "MDVMM core:" debug.log && grep -aq "USB TEST READY" serial.log &&
     sed 's/\r//g' serial.log | grep -aq "^Typed: aB3-usb$"; then
    echo "  ok   $name: typed text arrived at the DOS prompt"; else
    echo "  FAIL $name: typed text did not arrive"; fail=1
    sed 's/\r//g' serial.log | tr -d '\000' | grep -av '^$' | tail -4 | cut -c1-120 | sed 's/^/       screen: /'
    grep -a "^usbkbd\|^kbd:\|PANIC" debug.log | head -5 | sed 's/^/       monitor: /'; fi
}

run "PS/2 keyboard (no USB)" "kbd: PS/2 keyboard lights 02" \
  -drive file=esp.img,format=raw,if=ide
run "UHCI" "uhci: controller 0 port [12]: keyboard|uhci: controller 0 port [12]: mouse" \
  -drive file=esp.img,format=raw,if=ide \
  -device piix3-usb-uhci,id=u -device usb-kbd,bus=u.0,port=1 -device usb-mouse,bus=u.0,port=2
run "UHCI, hub" "uhci: hub at address 1, 8 ports|uhci: hub 01 port 02: keyboard|uhci: hub 01 port 03: mouse" \
  -drive file=esp.img,format=raw,if=ide \
  -device piix3-usb-uhci,id=u -device usb-hub,bus=u.0,port=1 \
  -device usb-kbd,bus=u.0,port=1.2 -device usb-mouse,bus=u.0,port=1.3
run "EHCI with companions (Mac-like)" "ehci: controller at .* left to its companions|uhci: hub at address 1|: keyboard" \
  -machine q35,i8042=off \
  -device ich9-usb-ehci1,id=e -device ich9-usb-uhci1,masterbus=e.0,firstport=0 \
  -device ich9-usb-uhci2,masterbus=e.0,firstport=2 -device ich9-usb-uhci3,masterbus=e.0,firstport=4 \
  -drive if=none,id=stick,format=raw,file=esp.img -device usb-storage,bus=e.0,port=1,drive=stick \
  -device usb-hub,bus=e.0,port=3 -device usb-kbd,bus=e.0,port=3.1 -device usb-mouse,bus=e.0,port=3.4
PLUG="device_del k;device_add usb-kbd,bus=u.0,port=2,id=k2;device_del k2;device_add usb-kbd,bus=u.0,port=2,id=k3" \
run "UHCI, keyboard pulled and plugged in again" "uhci: controller 0 port 1: device removed|uhci: controller 0 port 2: keyboard" \
  -drive file=esp.img,format=raw,if=ide \
  -device piix3-usb-uhci,id=u -device usb-kbd,bus=u.0,port=1,id=k
PLUG="device_add usb-kbd,bus=u.0,port=1.2,id=k;device_del k;device_del m;device_add usb-kbd,bus=u.0,port=1.5,id=k2" \
run "UHCI, keyboard plugged into a hub later" "uhci: hub 01 port 03: mouse|uhci: hub 01 port 02: keyboard|uhci: hub 01 port 02: device removed|uhci: hub 01 port 03: device removed|uhci: hub 01 port 05: keyboard" \
  -drive file=esp.img,format=raw,if=ide \
  -device piix3-usb-uhci,id=u -device usb-hub,bus=u.0,port=1 -device usb-mouse,bus=u.0,port=1.3,id=m
run "xHCI, hubs" "xhci: port [0-9]*: hub, 8 ports|xhci: port [0-9]*\.4: hub, 8 ports|xhci: port [0-9]*\.4\.2: keyboard|xhci: port [0-9]*\.4\.3: mouse" \
  -drive file=esp.img,format=raw,if=ide \
  -device qemu-xhci,id=x -device usb-hub,bus=x.0,port=1 -device usb-hub,bus=x.0,port=1.4 \
  -device usb-kbd,bus=x.0,port=1.4.2 -device usb-mouse,bus=x.0,port=1.4.3
run "OHCI" "ohci: controller 0 port 01: keyboard|ohci: controller 0 port 02: mouse" \
  -drive file=esp.img,format=raw,if=ide \
  -device pci-ohci,id=o -device usb-kbd,bus=o.0,port=1 -device usb-mouse,bus=o.0,port=2
PLUG="device_add usb-kbd,bus=o.0,port=1.2,id=k;device_del k;device_del m;device_add usb-kbd,bus=o.0,port=1.5,id=k2;device_add usb-kbd,bus=o.0,port=3,id=k3;device_del k3" \
run "OHCI, hub, keyboards come and go" "ohci: hub at address 1, 8 ports|ohci: hub 01 port 03: mouse|ohci: hub 01 port 02: keyboard|ohci: hub 01 port 02: device removed|ohci: hub 01 port 03: device removed|ohci: hub 01 port 05: keyboard|ohci: controller 0 port 03: keyboard|ohci: controller 0 port 03: device removed" \
  -drive file=esp.img,format=raw,if=ide \
  -device pci-ohci,id=o -device usb-hub,bus=o.0,port=1 -device usb-mouse,bus=o.0,port=1.3,id=m
run "EHCI with an OHCI companion" "ehci: controller at .* left to its companions|ohci: controller 0 port 01: keyboard|ohci: controller 0 port 02: mouse" \
  -drive file=esp.img,format=raw,if=ide \
  -device ich9-usb-ehci1,id=e -device pci-ohci,masterbus=e.0,firstport=0,num-ports=6 \
  -device usb-kbd,bus=e.0,port=1 -device usb-mouse,bus=e.0,port=2
# a stick that is a DOS drive is pulled: the machine goes on. (The drive is not
# read here: it fails with "drive not ready", and FreeCOM at its prompt halts on
# every answer to that but Retry.)
cp esp.img stick2.img
PLUG="device_del s" \
run "xHCI, a stick is pulled" "xhci: port [0-9]*: disk QEMU|xhci: QEMU.*: pulled" \
  -drive file=esp.img,format=raw,if=ide -drive if=none,id=sd,format=raw,file=stick2.img \
  -device qemu-xhci,id=x -device usb-kbd,bus=x.0 -device usb-storage,bus=x.0,drive=sd,id=s
PLUG="device_del s" \
run "EHCI alone, a stick is pulled" "ehci: controller 0 port 0[0-9]: disk QEMU|ehci: QEMU.*: pulled" \
  -drive file=esp.img,format=raw,if=ide -drive if=none,id=sd,format=raw,file=stick2.img \
  -device usb-ehci,id=e -device usb-kbd,bus=e.0,port=1 -device usb-storage,bus=e.0,port=2,drive=sd,id=s
run "EHCI alone (no companions)" "ehci: controller 0 at .* no companions|ehci: controller 0 port 01: keyboard|ehci: controller 0 port 02: mouse" \
  -drive file=esp.img,format=raw,if=ide \
  -device usb-ehci,id=e -device usb-kbd,bus=e.0,port=1 -device usb-mouse,bus=e.0,port=2
PLUG="device_del k;device_add usb-kbd,bus=e.0,port=4,id=k2;device_del k2;device_add usb-kbd,bus=e.0,port=4,id=k3" \
run "EHCI alone, keyboard pulled and plugged in again" "ehci: controller 0 port 01: device removed|ehci: controller 0 port 04: device removed|ehci: controller 0 port 04: keyboard" \
  -drive file=esp.img,format=raw,if=ide \
  -device usb-ehci,id=e -device usb-kbd,bus=e.0,port=1,id=k
PLUG="device_add usb-kbd,bus=x.0,port=2.3,id=k" \
run "xHCI, keyboard plugged into a hub later" "xhci: port [0-9]*: hub, 8 ports|xhci: port [0-9]*\.3: keyboard" \
  -drive file=esp.img,format=raw,if=ide \
  -device qemu-xhci,id=x -device usb-hub,bus=x.0,port=2
PLUG="device_del k;device_del h;device_add usb-kbd,bus=x.0,port=3,id=k2" \
run "xHCI, keyboard pulled and plugged in again" "xhci: port 5: keyboard|xhci: port 6\.1: mouse|xhci: port 5: device removed|xhci: port 6: device removed|xhci: port 7: keyboard" \
  -drive file=esp.img,format=raw,if=ide \
  -device qemu-xhci,id=x -device usb-kbd,bus=x.0,port=1,id=k -device usb-hub,bus=x.0,port=2,id=h \
  -device usb-mouse,bus=x.0,port=2.1

if [ $fail = 0 ]; then echo "USB TEST: success"; exit 0; else echo "USB TEST: failure"; exit 1; fi
