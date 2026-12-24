#!/bin/bash
# Machines of many kinds (runs inside the build container).
#
# A personal release (release/build.sh with a test key) is booted on QEMU
# machines that differ in what a real one may differ in: firmware, chipset,
# processor, amount of memory, where the system is (stick on xHCI, EHCI or
# UHCI, CD, IDE, SATA), the network card, the display. Each boot must bring
# up the SSH server by itself; then over SSH:
#   - VER, MDSYS: DOS and the monitor answer
#   - a 32-bit program (PKG) beside the SSH server
#   - a file of 300 KB goes there and comes back the same (sftp)
#   - the monitor's log has no panic and no program that was ended
#
# Usage: tests/matrix/run.sh [name-pattern]     (only the machines that match)
# ACCEL="-accel kvm" runs them on the host's processor (the container needs
# /dev/kvm): real V86 mode and real timing in place of QEMU's emulation.

set -e
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
WORK=$(mktemp -d)
VER=0.0.0-matrixtest
OUT="$ROOT/_output/release"
trap 'kill $QPID 2>/dev/null || true; rm -rf "$WORK" "$OUT/modernDOS-$VER"*' EXIT
OVMF=/usr/share/ovmf/OVMF.fd
PORT=2224
ONLY=${1:-}
export MTOOLS_SKIP_CHECK=1

echo "== building a personal release"
cd "$WORK"
mkdir personal
ssh-keygen -q -t ed25519 -N "" -C tester -f id
sed 's/$/\r/' id.pub > personal/AUTHKEYS.TXT
head -c 32 /dev/urandom > personal/HOSTKEY.ED
PERSONAL="$WORK/personal" "$ROOT/release/build.sh" $VER > build.log 2>&1 || { tail -20 build.log; exit 1; }
ISO="$OUT/modernDOS-$VER.iso"
BIOSIMG="$OUT/modernDOS-$VER-bios.img"
head -c 300000 /dev/urandom > there.bin
nasm -f bin -o pittest.com "$ROOT/tests/mdvmm/pittest.asm"

fail=0
ok() { echo "  ok   $1"; }
bad() { echo "  FAIL $1"; fail=1; }
OPTS=(-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR
      -o BatchMode=yes -o IdentitiesOnly=yes -o ConnectTimeout=20 -o ServerAliveInterval=10
      -o ServerAliveCountMax=3 -i "$WORK/id")
dos() { timeout 240 ssh "${OPTS[@]}" -p $PORT dos@127.0.0.1 "$@" 2>&1 | tr -d '\r'; }
NET="user,hostfwd=tcp:127.0.0.1:$PORT-:22"

# machine name drive(A or C: where files can be written) qemu-args...
machine() {
  local name=$1 drive=$2 i; shift 2
  case "$name" in *$ONLY*) ;; *) return 0 ;; esac
  echo "== $name"
  rm -f debug.log back.bin
  qemu-system-x86_64 -display none $ACCEL "$@" -debugcon file:debug.log \
    -monitor unix:mon.sock,server,nowait </dev/null > qemu.log 2>&1 &
  QPID=$!
  for i in $(seq 1 ${MAXWAIT:-200}); do
    grep -aq "sshd: listening" debug.log 2>/dev/null && break
    kill -0 $QPID 2>/dev/null || break
    sleep 1
  done
  if ! grep -aq "sshd: listening" debug.log 2>/dev/null; then
    bad "$name: no SSH server"
    head -3 qemu.log | sed 's/^/       qemu: /'
    grep -a "PANIC\|nic:\|ipxe:\|sshd\|bios: hard\|MDVMM core\|v86: \|fbcon\|^timer:\|^clock:" debug.log 2>/dev/null | tail -14 | sed 's/^/       /'
    [ -z "${KEEPLOG:-}" ] || cp debug.log "$ROOT/_output/matrix-debug.log"
    python3 - <<'PY' 2>/dev/null | sed 's/^/       where: /' || true    # where it stands, and its code there
import socket, time, re
s = socket.socket(socket.AF_UNIX); s.connect("mon.sock"); time.sleep(0.3); s.recv(65536)
seen = {}
for i in range(40):
    s.sendall(b"info registers\n"); time.sleep(0.05)
    r = s.recv(65536).decode("latin1")
    m = re.search(r"EIP=(\w+)", r); c = re.search(r"CS =(\w+) (\w+)", r); f = re.search(r"EFL=(\w+)", r)
    if m:
        k = (c.group(1), m.group(1), int(c.group(2), 16) + int(m.group(1), 16), int(f.group(1), 16) & 0x20000)
        seen[k] = seen.get(k, 0) + 1
for k, n in sorted(seen.items(), key=lambda x: -x[1])[:6]:
    print("%2d times at %s:%s%s" % (n, k[0], k[1], " (V86)" if k[3] else ""))
if seen:
    at = min(k[2] for k in seen)
    s.sendall(("x /48xb 0x%x\n" % max(at - 16, 0)).encode()); time.sleep(0.5)
    print(s.recv(65536).decode("latin1").replace("\r", "").replace("(qemu) ", "").strip())
PY
    python3 -c 'import socket,sys,time; s=socket.socket(socket.AF_UNIX); s.connect("mon.sock"); s.sendall(("screendump %s\n" % sys.argv[1]).encode()); time.sleep(1)' \
      "$ROOT/_output/matrix-$(echo "$name" | tr -c 'a-zA-Z0-9\n' _).ppm" 2>/dev/null || true
    kill $QPID 2>/dev/null || true; wait $QPID 2>/dev/null || true
    return 0
  fi
  local was=$fail
  ok "$name: started, SSH server listening ($i s)"
  if [ $drive = - ]; then    # nothing can be written: no commands (their output is a file), files can be read
    dos "VER /R" > out.txt || true
    grep -aq "exec request failed" out.txt && ok "$name: a command is refused (no place for its output)" || { bad "$name: exec"; head -5 out.txt | sed 's/^/       /'; }
    printf 'get /C/MDOS/README.TXT back.bin\n' > batch
    timeout 120 sftp -b batch -P $PORT "${OPTS[@]}" dos@127.0.0.1 > out.txt 2>&1 || true
    grep -aq "modernDOS" back.bin 2>/dev/null && ok "$name: a file is read (sftp)" || { bad "$name: sftp"; tail -5 out.txt | sed 's/^/       /'; }
    kill $QPID 2>/dev/null || true; wait $QPID 2>/dev/null || true
    return 0
  fi
  dos "VER /R" > out.txt || true
  grep -aq "modernDOS kernel" out.txt && ok "$name: VER" || { bad "$name: VER"; head -5 out.txt | sed 's/^/       /'; }
  dos MDSYS > out.txt || true
  grep -aqi "boot" out.txt && ok "$name: MDSYS: $(grep -ai "boot" out.txt | head -1 | sed 's/^ *//')" || { bad "$name: MDSYS"; head -5 out.txt | sed 's/^/       /'; }
  case "$name" in UEFI*"stick on xHCI"*|UEFI*"stick on EHCI"*|UEFI*"stick as a SATA"*|UEFI*ramfb*|UEFI*8254*)
    # the stick the machine started from is a DOS drive (its GPT has more entries than most)
    dos 'DIR C:\MDOS' > out.txt || true
    grep -aq "BOOT *IMG" out.txt && ok "$name: the stick is drive C:" || { bad "$name: the stick is no drive"; head -5 out.txt | sed 's/^/       /'; } ;;
  esac
  dos PKG > out.txt || true
  grep -aqi "PKG" out.txt && ok "$name: a 32-bit program beside the SSH server" || { bad "$name: PKG"; head -5 out.txt | sed 's/^/       /'; }
  if [ $drive != - ]; then
    printf 'put there.bin /%s/THERE.BIN\nget /%s/THERE.BIN back.bin\nrm /%s/THERE.BIN\n' $drive $drive $drive > batch
    timeout 300 sftp -b batch -P $PORT "${OPTS[@]}" dos@127.0.0.1 > out.txt 2>&1 || true
    cmp -s there.bin back.bin && ok "$name: 300 KB there and back (sftp)" || { bad "$name: sftp"; tail -5 out.txt | sed 's/^/       /'; }
  fi
  case "$name" in *8254*|*"4 processors"*)    # the timer chip as a DOS program uses it
    printf 'put pittest.com /%s/PITTEST.COM\n' $drive > batch
    timeout 60 sftp -b batch -P $PORT "${OPTS[@]}" dos@127.0.0.1 > out.txt 2>&1 || true
    dos "$drive:\\PITTEST.COM" > out.txt || true
    n=$(sed -n 's/^PITTEST: interrupts in a second: 0*\([0-9]*\).*/\1/p' out.txt)
    if grep -aq "PITTEST: counter moves" out.txt && [ "${n:-0}" -ge 85 ] && [ "${n:-0}" -le 115 ]; then
      ok "$name: the 8254's counter counts; set to 100 Hz it interrupts $n times a second"
    else bad "$name: the 8254 as a program uses it"; head -5 out.txt | sed 's/^/       /'; fi
    grep -aq "PITTEST: seconds begun in a 3.5 second wait: 3" out.txt && ok "$name: a wait of 3.5 seconds (INT 15h) takes that long" ||
      bad "$name: $(grep -a 'second wait' out.txt || echo 'no wait result')" ;;
  esac
  if grep -a -A12 "PANIC\|v86: a program\|dpmi: .*ended" debug.log > out.txt; then bad "$name: the monitor's log"; head -16 out.txt | sed 's/^/       /'; else ok "$name: nothing bad in the monitor's log"; fi
  if [ $fail != $was ]; then  # what the monitor and the card say (Ctrl+Alt+F12)
    python3 - <<'PY' 2>/dev/null | sort | uniq -c | sort -rn | head -8 | sed 's/^/       where: /' || true
import socket, time, re
s = socket.socket(socket.AF_UNIX); s.connect("mon.sock"); time.sleep(0.3); s.recv(65536)
for i in range(60):
    s.sendall(b"info registers\n"); time.sleep(0.05)
    r = s.recv(65536).decode("latin1")
    m = re.search(r"EIP=(\w+)", r); c = re.search(r"CS =(\w+)", r); f = re.search(r"EFL=(\w+)", r)
    if m: print(c.group(1) + ":" + m.group(1), "v86" if int(f.group(1), 16) & 0x20000 else "")
for i in range(3):
    s.sendall(b"sendkey ctrl-alt-f12\n"); time.sleep(1.2)
PY
    grep -a "^nic\|^ipxe\|^vm: session\|^vm: int\|^sshd" debug.log | tail -24 | sed 's/^/       monitor: /'
  fi
  grep -a "cannot be loaded" debug.log | head -3 | sed 's/^/       note: /'
  case "$name" in
  UEFI*NVMe*|UEFI*UHCI*)                # the power button (ACPI's fixed one), which the monitor watches
    python3 -c 'import socket,time; s=socket.socket(socket.AF_UNIX); s.connect("mon.sock"); s.sendall(b"system_powerdown\n"); time.sleep(1)' 2>/dev/null || true
    for i in $(seq 1 20); do kill -0 $QPID 2>/dev/null || break; sleep 1; done
    if kill -0 $QPID 2>/dev/null; then bad "$name: the power button leaves the machine on"
      grep -a "^acpi" debug.log | sed 's/^/       monitor: /'
    elif grep -aq "acpi: the power button was pressed" debug.log; then ok "$name: the power button switches the machine off"
    else bad "$name: off, but not by the monitor"; fi ;;
  *)
  # the machine is switched off by a DOS program: APM, which on UEFI is the monitor's (ACPI)
  timeout 30 ssh "${OPTS[@]}" -p $PORT dos@127.0.0.1 "MDSYS POWEROFF" > out.txt 2>&1 || true
  for i in $(seq 1 20); do kill -0 $QPID 2>/dev/null || break; sleep 1; done
  if kill -0 $QPID 2>/dev/null; then bad "$name: MDSYS POWEROFF leaves the machine on"; tr -d '\r' < out.txt | head -3 | sed 's/^/       /'
    grep -a "^acpi" debug.log | sed 's/^/       monitor: /'
  else ok "$name: MDSYS POWEROFF switches the machine off"; fi ;;
  esac
  [ -z "${KEEPLOG:-}" ] || cp debug.log "$ROOT/_output/matrix-debug.log"
  kill $QPID 2>/dev/null || true; wait $QPID 2>/dev/null || true
}

stick() {   # a fresh writable stick from the ISO
  cp "$ISO" stick.img; truncate -s 128M stick.img
}
hd() { rm -f hd.img; truncate -s 64M hd.img; }
bios() { cp "$BIOSIMG" disk.img; }
STICK="-drive if=none,id=stick,format=raw,file=stick.img"
SATA="-device ahci,id=ahci -drive id=hd,file=hd.img,format=raw,if=none -device ide-hd,drive=hd,bus=ahci.0"

# ---- the UEFI edition
stick; hd
machine "UEFI: q35, 4 processors, 6 GB, stick on xHCI, SATA disk, e1000e" A \
  -machine q35 -cpu max -smp 4 -m 6144 -bios "$OVMF" $STICK -device qemu-xhci -device usb-storage,drive=stick $SATA \
  -nic $NET,model=e1000e
stick
machine "UEFI: i440FX, 128 MB, stick on EHCI, rtl8139" A \
  -machine pc -cpu qemu64 -m 128 -bios "$OVMF" $STICK -device usb-ehci -device usb-storage,drive=stick \
  -nic $NET,model=rtl8139
stick
machine "UEFI: i440FX, 1 GB, stick on UHCI, i82559 (eepro100)" A \
  -machine pc -cpu Nehalem -m 1024 -bios "$OVMF" $STICK -device piix3-usb-uhci -device usb-storage,drive=stick \
  -nic $NET,model=i82559er
stick
machine "UEFI: q35, 2 GB, NVMe disk, USB keyboard and mouse, e1000, display 2560x1600" A \
  -machine q35 -cpu max -m 2048 -bios "$OVMF" -vga none -device VGA,xres=2560,yres=1600,vgamem_mb=32 $STICK -device qemu-xhci \
  -device usb-storage,drive=stick -device usb-kbd -device usb-mouse \
  -drive id=nv,file=hd.img,format=raw,if=none -device nvme,drive=nv,serial=matrix1 -nic $NET,model=e1000
machine "UEFI: q35, 512 MB, from CD, e1000, display 800x600" A \
  -machine q35 -cpu qemu64 -m 512 -bios "$OVMF" -vga none -device VGA,xres=800,yres=600 -cdrom "$ISO" -nic $NET,model=e1000
stick
machine "UEFI: q35, 256 MB, the stick as a SATA disk, e1000, bochs display" A \
  -machine q35 -m 256 -bios "$OVMF" -vga none -device bochs-display \
  -device ahci,id=ahci -drive id=sd,file=stick.img,format=raw,if=none -device ide-hd,drive=sd,bus=ahci.0 -nic $NET,model=e1000
stick
machine "UEFI: q35, 6 GB, e1000, the framebuffer in memory (ramfb)" A \
  -machine q35 -cpu max -m 6144 -bios "$OVMF" -vga none -device ramfb $STICK -device qemu-xhci \
  -device usb-storage,drive=stick -nic $NET,model=e1000
stick
machine "UEFI: q35, 1 GB, e1000, no 8254 (its clock stopped, as on newer machines)" A \
  -machine q35,pit=off -cpu max -m 1024 -bios "$OVMF" $STICK -device qemu-xhci \
  -device usb-storage,drive=stick -nic $NET,model=e1000

# ---- the BIOS edition
bios
machine "BIOS: i440FX, Pentium, 32 MB, IDE disk, rtl8139" C \
  -machine pc -cpu pentium -m 32 -drive file=disk.img,format=raw,if=ide -nic $NET,model=rtl8139
bios
# before the Pentium: the monitor says so and DOS goes on without it
if case "BIOS: 486" in *$ONLY*) true ;; *) false ;; esac; then
  echo "== BIOS: 486"
  rm -f debug.log
  timeout 40 qemu-system-x86_64 -display none $ACCEL -machine pc -cpu 486 -m 64 -drive file=disk.img,format=raw,if=ide \
    -debugcon file:debug.log -serial file:serial.log </dev/null > qemu.log 2>&1 || true
  if [ ! -s debug.log ]; then ok "BIOS: 486: the monitor does not start (and nothing breaks)"; else
    bad "BIOS: 486"; head -5 debug.log | sed 's/^/       /'; fi
fi
bios
machine "BIOS: i440FX, Pentium III, 256 MB, stick on EHCI, i82559 (eepro100)" C \
  -machine pc -cpu pentium3 -m 256 -device usb-ehci -drive if=none,id=stick,format=raw,file=disk.img \
  -device usb-storage,drive=stick,bootindex=0 -nic $NET,model=i82559er
bios
machine "BIOS: q35, 2 processors, 4 GB, SATA disk, e1000e" C \
  -machine q35 -cpu max -smp 2 -m 4096 -device ahci,id=ahci2 -drive id=sd,file=disk.img,format=raw,if=none \
  -device ide-hd,drive=sd,bus=ahci2.0,bootindex=0 -nic $NET,model=e1000e
bios
machine "BIOS: i440FX, 128 MB, stick on xHCI, e1000, cirrus display" C \
  -machine pc -m 128 -vga cirrus -device qemu-xhci -drive if=none,id=stick,format=raw,file=disk.img \
  -device usb-storage,drive=stick,bootindex=0 -nic $NET,model=e1000
machine "BIOS: i440FX, 128 MB, from CD (read-only), rtl8139" - \
  -machine pc -m 128 -cdrom "$ISO" -boot d -nic $NET,model=rtl8139

if [ $fail = 0 ]; then echo "MATRIX TEST: success"; exit 0; else echo "MATRIX TEST: failure"; exit 1; fi
