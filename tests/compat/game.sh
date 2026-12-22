#!/bin/bash
# A game off the shelf on both editions (runs inside the build container):
# Kiloblaster (Epic MegaGames 1992, freeware since 2008; the copy of the
# FreeDOS games repository, in the build image under /opt/games). A real
# mode program with its own keyboard and timer handlers, on the VGA in its
# unchained 256 colour mode (four planes, "mode X").
#
# It is started on the BIOS edition (SeaBIOS, the emulated VGA card: the
# reference) and on a UEFI boot (OVMF, the monitor's own VGA on the
# framebuffer). A key takes it past its first screen; then pictures are
# taken. Screens that stand still (loading, title, main menu) must look the
# same on both.
#
# With "liquiwar" it is Liquid War 5 (Christian Mauduit, GPL; also from
# the FreeDOS games repository): a 32 bit DJGPP program with Allegro, a
# DPMI client with its own keyboard and timer handlers, in the 360x240 and
# 320x240 modes of the VGA (NOVESA.COM before it: the game takes a VESA
# mode where its library can use one, which is not on both the same). Its
# menu must look the same on both; then Enter starts a match, whose
# pictures must change.
#
# With "liquivesa" it is Liquid War without "-vga", on the UEFI boot only:
# Allegro's VESA 2.0 driver sets mode 101h (640x480 in 256 colours), which
# takes the monitor's VESA BIOS with its protected mode interface (the
# emulated card's BIOS has none: there the game stays with the VGA). The
# menu must fill 640x480; then a match as above (vesagamecheck.py).
#
# Usage: tests/compat/game.sh [kernel.sys [kiloblas|liquiwar|liquivesa]]

set -e
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
KERNEL=$(realpath "${1:-$ROOT/_output/gcc/kgc8632.sys}")
NAME=${2:-kiloblas}
case $NAME in
  kiloblas) RUN=KFILE1.EXE; CHECK=; LABEL="GAME TEST" ;;
  liquiwar) RUN="LWDOS.EXE -vga -silent"; CHECK="360x240 8"; LABEL="GAME DPMI TEST"; PRE=NOVESA.COM ;;
  liquivesa) RUN="LWDOS.EXE -silent"; LABEL="GAME VESA TEST"; VESA=1; NAME=liquiwar ;;
  *) echo "no such game: $NAME"; exit 1 ;;
esac
GAME=${GAMEDIR:-/opt/games/$NAME}
RUN=${GAMERUN:-$RUN}                      # the command that starts it
WORK=$(mktemp -d)
VER=0.0.0-gametest
OUT="$ROOT/_output/release"
trap 'kill $QPID 2>/dev/null || true; rm -rf "$WORK" "$OUT/modernDOS-$VER"*' EXIT
TEST="$ROOT/test"
. "$TEST/cfg.sh"
OVMF=/usr/share/ovmf/OVMF.fd
export MTOOLS_SKIP_CHECK=1
[ -f "$GAME/${RUN%% *}" ] || { echo "no game in $GAME (build/games.sh)"; exit 1; }

echo "== building"
make -s -C "$ROOT/mdvmm"
cd "$WORK"
"$ROOT/release/build.sh" $VER > build.log 2>&1 || { tail -20 build.log; exit 1; }
"$NASM" -f bin -o poweroff.com "$ROOT/tests/mdvmm/poweroff.asm"
"$NASM" -f bin -o novesa.com "$HERE/novesa.asm"

# the game's disk: one FAT16 partition at 1 MB
make_disk() {
  dd if=/dev/zero of="$1" bs=512 count=131072 status=none
  python3 - "$1" 131072 <<'PY'
import struct, sys
path, total = sys.argv[1], int(sys.argv[2])
entry = struct.pack("<B3sB3sII", 0, b"\xfe\xff\xff", 0x06, b"\xfe\xff\xff", 2048, total - 2048)
with open(path, "r+b") as f:
    f.seek(0x1be); f.write(entry)
    f.seek(0x1fe); f.write(b"\x55\xaa")
PY
  mformat -i "$1@@1M" -T $((131072 - 2048)) -h 255 -s 63 -H 2048 -v GAMES ::
  mmd -i "$1@@1M" ::/KB
  mcopy -s -i "$1@@1M" "$GAME"/* ::/KB/
}

# BIOS edition: its disk image, the game on a second disk (D:)
cp "$OUT/modernDOS-$VER-bios.img" bios.img
PART=$((1008 * 512))
make_disk bios-hd.img
mtype -i bios.img@@$PART ::AUTOEXEC.BAT > autoexec.bat
printf '%s\r\n' ${PRE:+"C:\\$PRE"} 'D:' 'CD \KB' "$RUN" 'C:\POWEROFF.COM' >> autoexec.bat
mdel -i bios.img@@$PART ::AUTOEXEC.BAT
mcopy -i bios.img@@$PART autoexec.bat ::AUTOEXEC.BAT
mcopy -i bios.img@@$PART poweroff.com ::POWEROFF.COM
mcopy -i bios.img@@$PART novesa.com ::NOVESA.COM

# UEFI: a boot disk of its own, the game on an AHCI disk (C:)
make_disk uefi-hd.img
printf 'DEVICE=A:\\HIMEMX.EXE\r\nDOS=HIGH\r\nFILES=40\r\nSHELL=A:\\COMMAND.COM A:\\ /E:1024 /P\r\n' > fdconfig.sys
printf '%s\r\n' '@ECHO OFF' 'PATH A:\' ${PRE:+"A:\\$PRE"} 'C:' 'CD \KB' "$RUN" 'A:\POWEROFF.COM' > autoexec.bat
"$NASM" "$TEST/ldosboot/boot.asm" -w-user -I"$TEST/lmacros/" \
  -D_COMPAT_FREEDOS=1 -D_LBA=0 -D_USE_PART_INFO=0 -D_QUERY_GEOMETRY=0 \
  -D_FAT12 -D_UNIT=00h -D_CHS_SECTORS=36 -D_CHS_HEADS=2 -o boot.bin
"$NASM" "$TEST/bootimg/bootimg.asm" -I ./ -I"$TEST/bootimg/" -I"$TEST/lmacros/" \
  -D_PAYLOADFILE="::rename,'$KERNEL',KERNEL.SYS,fdconfig.sys" \
  -D_BOOTPATCHFILE="'boot.bin'" \
  -D_WARN_DEFAULT_OFF=1 -D_WARN_TOOMANYFAT=0 -D_WARN_ALIGNDATA=0 \
  -D_MBR_PART_TYPE=ptFAT12 -D_BPE=12 -D_SPC=2 -D_SPI=5760 \
  -D_SPF=9 -D_NUMROOT=224 -D_CHS_SECTORS=36 -D_CHS_HEADS=2 -D_UNIT=00h -o boot.img
for f in /opt/fdos/bin/command.com /opt/fdos/bin/himemx.exe autoexec.bat poweroff.com novesa.com; do
  mcopy -i boot.img "$f" "::$(basename "$f" | tr a-z A-Z)"
done
dd if=/dev/zero of=esp.img bs=1M count=16 status=none
mformat -i esp.img -h 64 -s 32 -t 16 ::
mmd -i esp.img ::/EFI ::/EFI/BOOT ::/MDOS
mcopy -i esp.img "$ROOT/mdvmm/build/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
mcopy -i esp.img boot.img ::/MDOS/BOOT.IMG
printf 'the disks may be written\r\n' > diskrw
mcopy -i esp.img diskrw ::/MDOS/DISKRW

fail=0
play() {   # play name qemu...: pictures into $WORK/name-NN.ppm
  local name=$1; shift
  local try
  echo "== $name"
  for try in 1 2; do
  rm -f debug.log mon.sock gameflaw
  rm -f serial.log
  "$@" -display none -debugcon file:debug.log -serial file:serial.log -monitor unix:mon.sock,server,nowait \
    -no-reboot </dev/null &
  QPID=$!
  if ! python3 "$HERE/gameplay.py" debug.log mon.sock "$WORK/$name" $NAME; then
    # the sessions' state into the monitor's log (Ctrl+Alt+F12), and where the CPU is
    python3 - <<'PY' || true
import socket, time
s = socket.socket(socket.AF_UNIX); s.connect("mon.sock"); time.sleep(0.3); s.recv(65536)
for i in range(4):
    s.sendall(b"info registers\n"); time.sleep(0.4)
    d = s.recv(65536).decode("latin1")
    print("   cpu: " + " ".join(x for x in d.split() if x.startswith(("EIP=", "EFL=", "ESP="))) +
          " | " + " ; ".join(l[:14] for l in d.split("\n") if l.startswith(("CS ", "SS "))))
import re
m, c = re.search(r"EIP=([0-9a-f]+)", d), re.search(r"CS =([0-9a-f]+)", d)
if m and c:                             # the code there (a real mode address)
    at = int(c.group(1), 16) * 16 + int(m.group(1), 16)
    s.sendall(("x /64xb 0x%x\n" % max(at - 24, 0)).encode()); time.sleep(0.5)
    code = [l for l in s.recv(65536).decode("latin1").split("\r\n") if ":" in l]
    print("\n".join("   code: " + l for l in code))
    # The game's own flaw: at its start it counts loops for five timer
    # ticks, comparing the tick count's low byte as a signed number. Begun
    # at a count of 123-127 (one start in fifty, on any machine) that never
    # ends.
    if "0x98 0x2b 0x46 0xfe 0x3d 0x05 0x00 0x7c" in " ".join(" ".join(l.split(":", 1)[1].split()) for l in code):
        open("gameflaw", "w").close()
for i in range(2):                      # the BIOS tick count, a second apart
    s.sendall(b"xp /4xb 0x46c\n"); time.sleep(1)
    print("   ticks: " + " ".join(s.recv(65536).decode("latin1").split()[-6:-2]))
s.sendall(b"sendkey ctrl-alt-f12\n"); time.sleep(1.5)
PY
    grep -a "^vm: " debug.log | grep -v "instance data" | tail -12 | sed 's/^/   monitor: /' || true
    # what it wrote (UEFI boots: the console's copy on the serial port)
    sed 's/\r//g; s/\x1b\[[0-9;]*[A-Za-z]//g' serial.log 2>/dev/null | tr -d '\000' | grep -av '^$' | tail -8 |
      cut -c1-150 | sed 's/^/   screen: /' || true
  fi
  kill $QPID 2>/dev/null || true
  wait $QPID 2>/dev/null || true
  [ $try = 1 ] && [ -f gameflaw ] || break
  echo "   the game hangs in its own start-up loop (it compares the tick count as a signed byte): once more"
  rm -f "$WORK/$name"*.ppm
  done
  grep -a "^vga: \|^bios: \(VBE\|video\)\|^dpmi: \|^v86: a program\|^kbd: \|PANIC" -A5 debug.log | head -12 | sed 's/^/   monitor: /' || true
  if grep -aq "PANIC" debug.log; then echo "  FAIL $name: monitor panic"; fail=1; fi
}
[ -n "$VESA" ] || play bios qemu-system-i386 -m 128 -drive file=bios.img,format=raw,if=ide -drive file=bios-hd.img,format=raw,if=ide
play uefi qemu-system-x86_64 -m 256 -bios "$OVMF" -drive file=esp.img,format=raw,if=ide \
  -device ahci,id=ahci -drive id=hd,file=uefi-hd.img,format=raw,if=none -device ide-hd,drive=hd,bus=ahci.0

[ -n "$SHOTS" ] && mkdir -p "$SHOTS" && cp "$WORK"/*.ppm "$SHOTS"/ 2>/dev/null || true
if [ -n "$VESA" ]; then
  if python3 "$HERE/vesagamecheck.py" "$WORK/uefi" debug.log; then
    echo "  ok   the game in VESA mode 101h on UEFI: its menu in 640x480, then a match"
  else
    echo "  FAIL the game in VESA mode 101h on UEFI"; fail=1
  fi
elif python3 "$HERE/gamecheck.py" "$WORK/bios" "$WORK/uefi" $CHECK; then
  echo "  ok   the game's still screens look the same on the BIOS edition and on UEFI"
else
  echo "  FAIL the game's screens on UEFI are not those of the BIOS edition"; fail=1
fi
if [ $fail = 0 ]; then echo "$LABEL: success"; exit 0; else echo "$LABEL: failure"; exit 1; fi
