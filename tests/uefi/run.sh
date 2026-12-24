#!/bin/bash
# UEFI boot test (runs inside the build container).
#
# OVMF boots \EFI\BOOT\BOOTX64.EFI from a FAT ESP. The loader starts the
# MDVMM core, which provides a PC BIOS (text console on the GOP
# framebuffer, keyboard, timer, INT 13h on \MDOS\BOOT.IMG) and boots
# the modernDOS floppy image in V86 mode. CONFIG.SYS loads HIMEMX on the
# extended memory the virtual BIOS reports (DOS=HIGH). AUTOEXEC.BAT runs:
#   MDVMM    - no monitor to load: sets up DOS sessions
#   V86CHK   - V86 mode, MDVMM API
#   XMSTEST  - XMS moves (INT 15h AH=87h through the extended memory window)
#   LFNTEST  - long filename suite (heavy INT 21h, timer, disk)
#   DJTEST   - DJGPP program, MDVMM as DPMI host
#   DPMITEST - DPMI host test
#   MDVMM NEW BG.BAT + SESSTEST /FG - a second session; the harness presses
#              Ctrl+Alt+F2/F1
#   DISKTEST C - the AHCI hard disk (64 MB, MBR, FAT16) as drive C:
#   DISKTEST D - the NVMe disk (96 MB, MBR, FAT16) as drive D:
#   DISKTEST E - the IDE disk (48 MB, MBR, FAT16) as drive E: (the stick
#              the machine starts from is the IDE slave, and F:)
#   DISKTEST G - a USB disk on xHCI (40 MB, MBR, FAT16) as drive G:
#   DISKTEST H - one on EHCI (36 MB) as drive H:
# Afterwards the disk images are checked from Linux: fsck, the 1 MB
# file DISKTEST wrote, FROMDOS.TXT.
# and leaves FreeCOM at its prompt, where the harness types (QEMU sendkey)
#   ECHO Typed: aB3!~   ECHO R + x held for 1.5 s (repeat)   A:\POWEROFF
# All keys (also the session hotkeys) go to a USB keyboard on an xHCI
# controller: QEMU sends input to the last keyboard that was activated.
# The console is mirrored to COM1 (serial.log); MDVMM and the tests log
# to the QEMU debug console. With SCREEN=file.ppm the GOP screen is saved
# at the end.
#
# Usage: tests/uefi/run.sh [kernel.sys]

set -e
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
KERNEL=$(realpath "${1:-$ROOT/_output/gcc/kgc8632.sys}")
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
TEST="$ROOT/test"
. "$TEST/cfg.sh"
OVMF=/usr/share/ovmf/OVMF.fd

echo "== building MDVMM and test programs"
make -s -C "$ROOT/mdvmm"
make -s -C "$ROOT/gui"
for p in v86chk poweroff xmstest netchk; do
  "$NASM" -f bin -o "$WORK/$p.com" "$ROOT/tests/mdvmm/$p.asm"
done
ia16-elf-gcc -mcmodel=small -Os -o "$WORK/lfntest.exe" "$ROOT/tests/lfn/lfntest.c" -li86
ia16-elf-gcc -mcmodel=small -Os -o "$WORK/sesstest.exe" "$ROOT/tests/mdvmm/sesstest.c" -li86
ia16-elf-gcc -mcmodel=small -Os -o "$WORK/disktest.exe" "$HERE/disktest.c" -li86
DJGPP=/opt/djgpp/bin/i586-pc-msdosdjgpp-gcc
"$DJGPP" -O2 -s -o "$WORK/djtest.exe" "$ROOT/tests/lfn/djtest.c"
"$DJGPP" -O2 -s -o "$WORK/dpmitest.exe" "$ROOT/tests/mdvmm/dpmitest.c"
"$DJGPP" -O2 -s -I"$ROOT/gui/lib" -o "$WORK/gfxtest.exe" "$ROOT/tests/gui/gfxtest.c" "$ROOT/gui/build/mdgui.o"
"$DJGPP" -O2 -s -I"$ROOT/gui/lib" -o "$WORK/mousetest.exe" "$ROOT/tests/gui/mousetest.c" "$ROOT/gui/build/mdgui.o"
"$DJGPP" -O2 -s -I"$ROOT/gui/lib" -o "$WORK/wmtest.exe" "$ROOT/tests/gui/wmtest.c" "$ROOT/gui/build/mdgui.o"
"$DJGPP" -O2 -s -I"$ROOT/gui/lib" -o "$WORK/uitest.exe" "$ROOT/tests/gui/uitest.c" "$ROOT/gui/build/mdgui.o"

echo "== building the DOS boot image"
cd "$WORK"
printf 'DEVICE=A:\\HIMEMX.EXE\r\nDOS=HIGH\r\nSHELL=A:\\COMMAND.COM A:\\ /E:512 /P\r\n' > fdconfig.sys
cat > autoexec.bat <<'EOF'
@ECHO OFF
ECHO Hello from DOS on UEFI
A:\MDVMM.COM
IF ERRORLEVEL 1 GOTO END
A:\V86CHK.COM
IF ERRORLEVEL 1 GOTO END
A:\PKTDRV.COM
IF ERRORLEVEL 1 GOTO END
A:\NETCHK.COM
IF ERRORLEVEL 1 GOTO END
A:\XMSTEST.COM
IF ERRORLEVEL 1 GOTO END
A:\LFNTEST.EXE /T
IF ERRORLEVEL 1 GOTO END
A:\DJTEST.EXE
IF ERRORLEVEL 1 GOTO END
A:\DPMITEST.EXE
IF ERRORLEVEL 1 GOTO END
A:\MDVMM.COM NEW A:\BG.BAT
IF ERRORLEVEL 1 GOTO END
A:\SESSTEST.EXE /FG
IF ERRORLEVEL 1 GOTO END
A:\GFXTEST.EXE
IF ERRORLEVEL 1 GOTO END
A:\MOUSETEST.EXE
IF ERRORLEVEL 1 GOTO END
A:\WMTEST.EXE
IF ERRORLEVEL 1 GOTO END
A:\UITEST.EXE
IF ERRORLEVEL 1 GOTO END
A:\SSHSLOT.COM 2
A:\MDDESK.EXE /TEST
IF ERRORLEVEL 1 GOTO END
A:\MDDESK.EXE /TEST /EXIT
IF ERRORLEVEL 1 GOTO END
DIR C:\
A:\DISKTEST.EXE C
IF ERRORLEVEL 1 GOTO END
DIR D:\
A:\DISKTEST.EXE D
IF ERRORLEVEL 1 GOTO END
DIR E:\
A:\DISKTEST.EXE E
IF ERRORLEVEL 1 GOTO END
DIR G:\
A:\DISKTEST.EXE G
IF ERRORLEVEL 1 GOTO END
DIR H:\
A:\DISKTEST.EXE H
IF ERRORLEVEL 1 GOTO END
DIR A:\ /W
ECHO UEFI BOOT: success
GOTO PROMPT
:END
A:\POWEROFF.COM
:PROMPT
EOF
sed -i 's/$/\r/' autoexec.bat
printf '@ECHO OFF\r\nA:\\SESSTEST.EXE /BG\r\nECHO done>A:\\BGDONE.TXT\r\n' > bg.bat

"$NASM" "$TEST/ldosboot/boot.asm" -w-user -I"$TEST/lmacros/" \
  -D_COMPAT_FREEDOS=1 -D_LBA=0 -D_USE_PART_INFO=0 -D_QUERY_GEOMETRY=0 \
  -D_FAT12 -D_UNIT=00h -D_CHS_SECTORS=36 -D_CHS_HEADS=2 -o boot.bin
"$NASM" "$TEST/bootimg/bootimg.asm" -I ./ -I"$TEST/bootimg/" -I"$TEST/lmacros/" \
  -D_PAYLOADFILE="::rename,'$KERNEL',KERNEL.SYS,fdconfig.sys" \
  -D_BOOTPATCHFILE="'boot.bin'" \
  -D_WARN_DEFAULT_OFF=1 -D_WARN_TOOMANYFAT=0 -D_WARN_ALIGNDATA=0 \
  -D_MBR_PART_TYPE=ptFAT12 -D_BPE=12 -D_SPC=2 -D_SPI=5760 \
  -D_SPF=9 -D_NUMROOT=224 -D_CHS_SECTORS=36 -D_CHS_HEADS=2 -D_UNIT=00h -o boot.img

export MTOOLS_SKIP_CHECK=1
mcopy -i boot.img /opt/fdos/bin/command.com ::COMMAND.COM
mcopy -i boot.img autoexec.bat ::AUTOEXEC.BAT
mcopy -i boot.img v86chk.com ::V86CHK.COM
mcopy -i boot.img "$ROOT/mdvmm/build/PKTDRV.COM" ::PKTDRV.COM
mcopy -i boot.img netchk.com ::NETCHK.COM
mcopy -i boot.img poweroff.com ::POWEROFF.COM
mcopy -i boot.img lfntest.exe ::LFNTEST.EXE
mcopy -i boot.img djtest.exe ::DJTEST.EXE
mcopy -i boot.img /opt/fdos/bin/himemx.exe ::HIMEMX.EXE
mcopy -i boot.img "$ROOT/mdvmm/build/MDVMM.COM" ::MDVMM.COM
mcopy -i boot.img xmstest.com ::XMSTEST.COM
mcopy -i boot.img dpmitest.exe ::DPMITEST.EXE
mcopy -i boot.img sesstest.exe ::SESSTEST.EXE
mcopy -i boot.img gfxtest.exe ::GFXTEST.EXE
mcopy -i boot.img mousetest.exe ::MOUSETEST.EXE
mcopy -i boot.img wmtest.exe ::WMTEST.EXE
mcopy -i boot.img uitest.exe ::UITEST.EXE
mcopy -i boot.img "$ROOT/gui/build/MDDESK.EXE" ::MDDESK.EXE
mcopy -i boot.img "$ROOT/mdvmm/build/SSHSLOT.COM" ::SSHSLOT.COM
mcopy -i boot.img bg.bat ::BG.BAT
mcopy -i boot.img disktest.exe ::DISKTEST.EXE

echo "== building the hard disks (AHCI, NVMe, IDE, USB)"
# make_disk image sectors label: MBR with one FAT16 partition from 1MB on,
# HELLO.TXT written by Linux
make_disk() {
  dd if=/dev/zero of="$1" bs=512 count="$2" status=none
  python3 - "$1" "$2" <<'PY'
import struct, sys
path, total = sys.argv[1], int(sys.argv[2])
entry = struct.pack("<B3sB3sII", 0, b"\xfe\xff\xff", 0x06, b"\xfe\xff\xff", 2048, total - 2048)
with open(path, "r+b") as f:
    f.seek(0x1be); f.write(entry)
    f.seek(0x1fe); f.write(b"\x55\xaa")
PY
  mformat -i "$1@@1M" -T $(($2 - 2048)) -h 255 -s 63 -H 2048 -v "$3" ::
  mcopy -i "$1@@1M" hello.txt ::HELLO.TXT
}
printf 'hello from linux\n' > hello.txt
make_disk hd.img 131072 AHCIDISK
make_disk nvme.img 196608 NVMEDISK
make_disk ide.img 98304 IDEDISK
make_disk usb.img 81920 USBDISK
make_disk usb2.img 73728 USB2DISK
printf 'hello from linux\n' > linux.txt
mcopy -i boot.img linux.txt "::Created On Linux.txt"     # LFNTEST fixture

echo "== building the EFI system partition"
dd if=/dev/zero of=esp.img bs=1M count=32 status=none
mformat -i esp.img -h 64 -s 32 -t 32 ::
mmd -i esp.img ::/EFI ::/EFI/BOOT ::/MDOS
mcopy -i esp.img "$ROOT/mdvmm/build/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
mcopy -i esp.img boot.img ::/MDOS/BOOT.IMG
printf 'hard disks writable\r\n' > diskrw
mcopy -i esp.img diskrw ::/MDOS/DISKRW    # else disks are read-only
mcopy -i esp.img diskrw ::/MDOS/FBPROBE   # the loader probes the framebuffer too

echo "== booting OVMF in QEMU"
if [ -n "$SCREEN" ]; then
  # save the screen every 2 s until QEMU exits: the last one stays
  python3 - "$WORK" "$SCREEN" <<'PY' &
import os, socket, sys, time
work, out = sys.argv[1], sys.argv[2]
sock = os.path.join(work, "mon.sock")
time.sleep(3)
while True:
    try:
        s = socket.socket(socket.AF_UNIX); s.connect(sock)
        s.sendall(("screendump %s.tmp\n" % out).encode()); time.sleep(0.5); s.close()
        if os.path.exists(out + ".tmp"):
            os.replace(out + ".tmp", out)
    except OSError:
        break
    time.sleep(1.5)
PY
  shot_pid=$!
fi
# keyboard: Ctrl+Alt+F2/F1 while the sessions test runs, then (once the
# batch is done) type at the prompt
python3 - "$WORK" <<'PY' &
import os, socket, sys, time
work = sys.argv[1]
serial, sock = os.path.join(work, "serial.log"), os.path.join(work, "mon.sock")
debug = os.path.join(work, "debug.log")
def text(path):
    try:
        return open(path, "rb").read()
    except OSError:
        return b""
def send(cmd):
    s = socket.socket(socket.AF_UNIX); s.connect(sock)
    s.sendall((cmd + "\n").encode()); time.sleep(0.15); s.close()
deadline = time.time() + 290
while time.time() < deadline and b"sessions test" not in text(debug):
    time.sleep(0.2)
i = 0
while time.time() < deadline and b"SESSIONS:" not in text(debug):
    try:
        send("sendkey " + ["ctrl-alt-f2", "ctrl-alt-f1"][i % 2])
    except OSError:
        break
    i += 1
    time.sleep(1.5)
names = {" ": "spc", ":": "shift-semicolon", "!": "shift-1", "~": "shift-grave_accent",
         "\\": "backslash", "\n": "ret"}
def key(c):
    if c in names:
        return names[c]
    return "shift-" + c.lower() if c.isupper() else c
while time.time() < deadline and b"UEFI BOOT: success" not in text(serial):
    time.sleep(0.5)
time.sleep(2)
try:
    s = socket.socket(socket.AF_UNIX); s.connect(sock)
    def type_text(t):
        for c in t:
            s.sendall(("sendkey %s\n" % key(c)).encode())
            time.sleep(0.15)
    type_text("ECHO Typed: aB3!~\nECHO R")
    s.sendall(b"sendkey x 1500\n")    # held: typematic repeat
    time.sleep(2)
    type_text("\nA:\\POWEROFF\n")
    time.sleep(1); s.close()
except OSError:
    pass
PY
keys_pid=$!
python3 "$ROOT/tests/gui/gfxshot.py" debug.log mon.sock gfx.ppm &
shot_gfx=$!
python3 "$ROOT/tests/gui/mousedrive.py" debug.log mon.sock mouse.ppm &
mouse_drv=$!
(cd "$ROOT/tests/gui" && PYTHONDONTWRITEBYTECODE=1 exec python3 wmdrive.py "$WORK/debug.log" "$WORK/mon.sock" "$WORK/wm.ppm") &
wm_drv=$!
(cd "$ROOT/tests/gui" && PYTHONDONTWRITEBYTECODE=1 exec python3 uidrive.py "$WORK/debug.log" "$WORK/mon.sock" "$WORK/ui.ppm") &
ui_drv=$!
# a small web site for the browser (10.0.2.2:8378 in the guest)
mkdir -p site/sub
cat > site/index.html <<'HTML'
<html><head><title>Test Page</title><style>p { color: red }</style></head>
<body><h1>modernDOS browser test</h1>
<p>A paragraph with <b>bold</b> text, an entity &amp; an umlaut: gr&uuml;n, UTF-8: grün.</p>
<ul><li>first item</li><li><a href="sub/page2.html">the second page</a></li></ul>
<pre>  preformatted
    text</pre>
<script>document.write("not shown")</script>
<p><a href="http://10.0.2.2:8378/">home</a></p></body></html>
HTML
printf '<title>Second Page</title><h2>Second</h2><p>You followed the link. <a href="../index.html">Back home</a></p>' > site/sub/page2.html
python3 -m http.server 8378 --bind 127.0.0.1 -d site > /dev/null 2>&1 &
web_pid=$!
(cd "$ROOT/tests/gui" && BROWSER=8378 PYTHONDONTWRITEBYTECODE=1 exec python3 deskdrive.py "$WORK/debug.log" "$WORK/mon.sock" "$WORK/desk.ppm") &
desk_drv=$!
[ -n "$HIGHONLY" ] && : > debug.log && : > serial.log
[ -n "$HIGHONLY" ] || timeout --foreground 300 qemu-system-x86_64 -m 256 -bios "$OVMF" \
  -drive file=esp.img,format=raw,if=ide,index=1 -nic user,model=e1000 -display none \
  -drive file=ide.img,format=raw,if=ide,index=0 \
  -device ahci,id=ahci -drive id=hd,file=hd.img,format=raw,if=none \
  -device ide-hd,drive=hd,bus=ahci.0 \
  -drive id=nv,file=nvme.img,format=raw,if=none \
  -device nvme,serial=MDNVME01,drive=nv \
  -device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0 -device usb-mouse,bus=xhci.0 \
  -drive id=us,file=usb.img,format=raw,if=none -device usb-storage,bus=xhci.0,drive=us \
  -device usb-ehci,id=ehci -drive id=ue,file=usb2.img,format=raw,if=none -device usb-storage,bus=ehci.0,drive=ue \
  -debugcon file:debug.log -serial file:serial.log -no-reboot \
  -monitor unix:mon.sock,server,nowait $QEMU_EXTRA </dev/null || true
kill $shot_gfx $mouse_drv $wm_drv $ui_drv $desk_drv $web_pid 2>/dev/null || true
kill $keys_pid 2>/dev/null || true
[ -n "$SCREEN" ] && wait $shot_pid 2>/dev/null || true
echo "-- debug console"
sed 's/\r$//' debug.log
echo "-- screen (serial mirror)"
sed 's/\r$//; s/\x1b\[[0-9;]*[A-Za-z]//g' serial.log | tr -d '\000' | grep -a -v '^$' | tail -40

echo "== checks"
fail=0
for marker in "MDVMM core:" "bios: disk image" "fbcon:" "apic: virtual wire mode set" \
              "timer: ok - the 8254 ticks and its interrupt reaches the CPU" "v86: entering VM1" \
              "vm: sessions enabled" "v86chk: protected mode bit set" \
              "xmstest: 4K round trip" "RESULT: PASSED" "dpmi: 32 bit client" \
              "DJGPP: 0 failures" "DPMI: 0 failures" "vm: session 1 ended" \
              "SESSIONS: 0 failures" "GFXTEST: text mode again" "ahci: port 0: QEMU HARDDISK" \
              "bios: hard disks are writable" \
              "nvme: namespace 1: 96 MB" "ide: primary master: QEMU HARDDISK, 48 MB" "xhci: port [0-9]*: disk QEMU *QEMU HARDDISK.*, 40 MB" "ehci: controller 0 port 01: disk QEMU *QEMU HARDDISK, 36 MB" "kbd: PS/2 keyboard lights 02.$" "DISKTEST: 0 failures" \
              "disk test on D:" "nic: .* (iPXE)" "Packet driver at INT 60h" "netchk: ARP reply from 10.0.2.2" "xhci: port [0-9]*: keyboard" "xhci: port [0-9]*: mouse" "mouse: first report" "bios: mouse driver installed" \
              "usbkbd: first key report"; do
  if grep -q "$marker" debug.log; then echo "  ok   log: $marker"; else
    echo "  FAIL log missing: $marker"; fail=1; fi
done
for marker in "modernDOS kernel" "Hello from DOS on UEFI" "UEFI BOOT: success" \
              "^Typed: aB3!~$" "^Rxxxxx"; do
  if sed 's/\r//g' serial.log | grep -aq "$marker"; then echo "  ok   screen: $marker"; else
    echo "  FAIL screen missing: $marker"; fail=1; fi
done
# the loader's hardware report on the ESP
mtype -i esp.img ::/MDOS/HWINFO.TXT 2>/dev/null | tr -d '\r' > hwinfo.txt || true
echo "-- HWINFO.TXT (start)"; head -12 hwinfo.txt
for marker in "Firmware: " "System: " "CPU: " "GOP: mode" "PCI devices" "  00:00.0  8086:" "Usable memory: " "End of report"; do
  if grep -q "$marker" hwinfo.txt; then echo "  ok   hwinfo: $marker"; else
    echo "  FAIL hwinfo missing: $marker"; fail=1; fi
done
# the loader's own log, and its framebuffer probe (drawn markers found in
# the display's memory) against what GOP reports
mtype -i esp.img ::/MDOS/BOOTLOG.TXT 2>/dev/null | tr -d '\r' > bootlog.txt || true
echo "-- BOOTLOG.TXT"; sed 's/^/   /' bootlog.txt
for marker in "Hardware report written" "Memory: disk image at" "Graphics (GOP)" "Starting the monitor"; do
  if grep -q "$marker" bootlog.txt; then echo "  ok   bootlog: $marker"; else
    echo "  FAIL bootlog missing: $marker"; fail=1; fi
done
gop=$(sed -n 's/^Graphics (GOP): //p' bootlog.txt)
for how in scan poke; do
  probe=$(sed -n "s/^Framebuffer probe ($how): //p" bootlog.txt)
  if [ -n "$gop" ] && [ "$gop" = "$probe" ]; then echo "  ok   framebuffer probe ($how) agrees with GOP ($probe)"; else
    echo "  FAIL framebuffer probe ($how): '$probe' but GOP says '$gop'"; fail=1; fi
done

# the hard disks, from Linux: check_disk image drive name
check_disk() {
  dd if="$1" of=part.img bs=512 skip=2048 status=none
  if fsck.fat -n part.img >/dev/null; then echo "  ok   $3: file system clean"; else
    echo "  FAIL $3: fsck.fat"; fail=1; fi
  if mtype -i part.img ::FROMDOS.TXT 2>/dev/null | grep -q "written by DOS on $2:"; then
    echo "  ok   $3: FROMDOS.TXT"; else echo "  FAIL $3: FROMDOS.TXT"; fail=1; fi
  rm -f big.bin
  mcopy -n -i part.img ::DISKTEST/BIG.BIN big.bin 2>/dev/null || true
  if python3 - big.bin <<'PY'
import sys
try:
    d = open(sys.argv[1], "rb").read()
except OSError:
    sys.exit(1)
want = bytes(((o * 7 + (o >> 9) + (o >> 17)) & 0xff) for o in range(1 << 20))
sys.exit(0 if d == want else 1)
PY
  then echo "  ok   $3: BIG.BIN pattern (1 MB)"; else
    echo "  FAIL $3: BIG.BIN"; fail=1; fi
}
check_disk hd.img C "AHCI disk"
check_disk nvme.img D "NVMe disk"
check_disk ide.img E "IDE disk"
check_disk usb.img G "USB disk"
check_disk usb2.img H "USB disk on EHCI"
python3 "$ROOT/tests/gui/gfxcheck.py" gfx.ppm debug.log || fail=1
python3 "$ROOT/tests/gui/mousecheck.py" debug.log mouse.ppm || fail=1
python3 "$ROOT/tests/gui/wmcheck.py" debug.log wm.ppm || fail=1
PYTHONDONTWRITEBYTECODE=1 python3 "$ROOT/tests/gui/uicheck.py" debug.log ui.ppm || fail=1
TERMINAL=1 BROWSER=8378 PYTHONDONTWRITEBYTECODE=1 python3 "$ROOT/tests/gui/deskcheck.py" debug.log desk.ppm || fail=1

# A framebuffer above 4GB, as machines with "above 4G decoding" and newer
# Intel graphics have it: no display QEMU has is there, so the loader
# takes memory at 5 GB for one (\MDOS\FBHIGH) and the pictures are read
# from the machine's memory. The monitor's text screen and a program's
# picture (VBE mode 141h through DPMI function 0800h) must be in it.
echo "== a framebuffer above 4GB"
cp boot.img boot2.img
printf '@ECHO OFF\r\nA:\\GFXTEST.EXE\r\nDIR A:\\ /W\r\n' > auto2.bat    # the script below ends QEMU
mdel -i boot2.img ::AUTOEXEC.BAT
mcopy -i boot2.img auto2.bat ::AUTOEXEC.BAT
cp esp.img esp2.img
# OVMF without a flash keeps its variables in a file on the volume it
# started from, and with that file there it does not start from it again
mdel -i esp2.img ::/NvVars 2>/dev/null || true
mdel -i esp2.img ::/MDOS/BOOT.IMG
mcopy -i esp2.img boot2.img ::/MDOS/BOOT.IMG
mcopy -i esp2.img diskrw ::/MDOS/FBHIGH
rm -f mon.sock
python3 "$ROOT/tests/gui/fbhighshot.py" high.log mon.sock gfxhigh.ppm texthigh.ppm &
shot_high=$!
timeout --foreground 200 qemu-system-x86_64 -machine q35 -m 6144 -bios "$OVMF" \
  -drive file=esp2.img,format=raw,if=ide -net none -display none \
  -debugcon file:high.log -serial file:high.serial -no-reboot -monitor unix:mon.sock,server,nowait </dev/null || true
kill $shot_high 2>/dev/null || true
if grep -aq "fbcon: [0-9]*x[0-9]* framebuffer at [1-9A-F][0-9A-F]\{8\}," high.log; then
  echo "  ok   high framebuffer: $(grep -a '^fbcon: [0-9]' high.log | tr -d '\r')"
else echo "  FAIL high framebuffer: it is not above 4GB"; grep -a "^fbcon" high.log | sed 's/^/       /'
  tr -d '\r\000' < high.serial | sed 's/\x1b\[[0-9;=]*[A-Za-z]//g' | grep -av '^ *$' | tail -8 | cut -c1-150 | sed 's/^/       screen: /'
  mtype -i esp2.img ::/MDOS/BOOTLOG.TXT 2>/dev/null | tr -d '\r' | grep -ai "framebuffer\|graphics" | sed 's/^/       /'; fail=1; fi
if grep -a "GFXTEST: drawn" high.log | grep -aq "VBE mode 141, framebuffer d0"; then
  echo "  ok   high framebuffer: a program is given an address it can ask for"
else echo "  FAIL high framebuffer: $(grep -a 'GFXTEST' high.log | head -1)"; fail=1; fi
if [ -s gfxhigh.ppm ] && python3 "$ROOT/tests/gui/gfxcheck.py" gfxhigh.ppm high.log; then :; else
  echo "  FAIL high framebuffer: the program's picture"; fail=1; fi
if [ -s texthigh.ppm ] && python3 - <<'PY'
import sys
d = open("texthigh.ppm", "rb").read()
px = d[d.index(b"255\n") + 4:]
lit = sum(1 for i in range(0, len(px), 3) if px[i] > 96 or px[i + 1] > 96 or px[i + 2] > 96)
print("     text screen: %d bright pixels of %d" % (lit, len(px) // 3))
sys.exit(0 if 200 < lit < len(px) // 6 else 1)
PY
then echo "  ok   high framebuffer: the text screen is back after the program"
else echo "  FAIL high framebuffer: the text screen after the program"; fail=1; fi
grep -aq "PANIC\|exception in monitor" high.log && { echo "  FAIL high framebuffer: monitor panic"; fail=1; }
[ -n "$SHOTS" ] && cp ./*.ppm high.log "$SHOTS"/ 2>/dev/null || true    # keep the screenshots
if [ $fail = 0 ]; then echo "UEFI TEST: success"; else echo "UEFI TEST: failure"; exit 1; fi
