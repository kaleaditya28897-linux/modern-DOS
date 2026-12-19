#!/bin/bash
# SSH server test on modernDOS (runs inside the build container).
#
# A boot floppy with MDVMM, SSHSLOT (job slots), PKTDRV and SSHD, booted
# from DOS (SeaBIOS) and from UEFI (OVMF). QEMU's user network forwards
# 127.0.0.1:2222 to the guest's port 22; OpenSSH here then checks:
#   exec (ECHO), an interactive shell (ANSI screen), sftp up and down,
#   the host key fingerprint, and finally powers the guest off over SSH.
#
# Usage: tests/ssh/run.sh [kernel.sys]

set -e
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
KERNEL=$(realpath "${1:-$ROOT/_output/gcc/kgc8632.sys}")
WORK=$(mktemp -d)
trap 'kill $QPID 2>/dev/null || true; rm -rf "$WORK"' EXIT
TEST="$ROOT/test"
. "$TEST/cfg.sh"
OVMF=/usr/share/ovmf/OVMF.fd
PORT=2226
export MTOOLS_SKIP_CHECK=1

echo "== building"
make -s -C "$ROOT/mdvmm"
make -s -C "$ROOT/net/ssh"
"$NASM" -f bin -o "$WORK/poweroff.com" "$ROOT/tests/mdvmm/poweroff.asm"

cd "$WORK"
ssh-keygen -q -t ed25519 -N "" -C tester -f id
printf 'DEVICE=A:\\HIMEMX.EXE\r\nDOS=HIGH\r\nSHELL=A:\\COMMAND.COM A:\\ /E:1024 /P\r\n' > fdconfig.sys
cat > autoexec.bat <<EOF
@ECHO OFF
SET WATTCP.CFG=A:\\
SET TEMP=A:\\
A:\\MDVMM.COM
IF ERRORLEVEL 1 GOTO END
A:\\SSHSLOT.COM 2
IF ERRORLEVEL 1 GOTO END
A:\\PKTDRV.COM
IF ERRORLEVEL 1 GOTO END
A:\\SSHD.EXE
:END
A:\\POWEROFF.COM
EOF
sed -i 's/$/\r/' autoexec.bat
printf 'my_ip = dhcp\r\n' > wattcp.cfg
{ echo "# keys allowed to log in"; cat id.pub; } | sed 's/$/\r/' > authkeys.txt

"$NASM" "$TEST/ldosboot/boot.asm" -w-user -I"$TEST/lmacros/" \
  -D_COMPAT_FREEDOS=1 -D_LBA=0 -D_USE_PART_INFO=0 -D_QUERY_GEOMETRY=0 \
  -D_FAT12 -D_UNIT=00h -o boot.bin
"$NASM" "$TEST/bootimg/bootimg.asm" -I ./ -I"$TEST/bootimg/" -I"$TEST/lmacros/" \
  -D_PAYLOADFILE="::rename,'$KERNEL',KERNEL.SYS,fdconfig.sys" \
  -D_BOOTPATCHFILE="'boot.bin'" \
  -D_WARN_DEFAULT_OFF=1 -D_WARN_TOOMANYFAT=0 -D_WARN_ALIGNDATA=0 \
  -D_MBR_PART_TYPE=ptFAT12 -D_BPE=12 -D_SPC=1 -D_SPI=2880 \
  -D_SPF=9 -D_NUMROOT=224 -D_UNIT=00h -o disk.img
mcopy -i disk.img /opt/fdos/bin/command.com ::COMMAND.COM
mcopy -i disk.img /opt/fdos/bin/himemx.exe ::HIMEMX.EXE
mcopy -i disk.img autoexec.bat ::AUTOEXEC.BAT
mcopy -i disk.img wattcp.cfg ::WATTCP.CFG
mcopy -i disk.img authkeys.txt ::AUTHKEYS.TXT
mcopy -i disk.img "$ROOT/mdvmm/build/MDVMM.COM" ::MDVMM.COM
mcopy -i disk.img "$ROOT/mdvmm/build/PKTDRV.COM" ::PKTDRV.COM
mcopy -i disk.img "$ROOT/mdvmm/build/SSHSLOT.COM" ::SSHSLOT.COM
mcopy -i disk.img "$ROOT/net/ssh/build/sshd.exe" ::SSHD.EXE
mcopy -i disk.img /opt/cwsdpmi/bin/CWSDPMI.EXE ::CWSDPMI.EXE
mcopy -i disk.img poweroff.com ::POWEROFF.COM
echo "floppy: $(mdir -i disk.img -w :: | wc -w) files, $(mdu -i disk.img -s :: 2>/dev/null | tail -1)"

dd if=/dev/zero of=esp.img bs=1M count=16 status=none
mformat -i esp.img -h 64 -s 32 -t 16 ::
mmd -i esp.img ::/EFI ::/EFI/BOOT ::/MDOS
mcopy -i esp.img "$ROOT/mdvmm/build/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
mcopy -i esp.img disk.img ::/MDOS/BOOT.IMG

OPTS=(-o StrictHostKeyChecking=no -o UserKnownHostsFile="$WORK/known" -o LogLevel=ERROR
      -o BatchMode=yes -o IdentitiesOnly=yes -o ConnectTimeout=20 -i "$WORK/id" -p $PORT)
fail=0
check() {   # check "what" command...
  local what=$1; shift
  if "$@" > out.txt 2>&1; then echo "  ok   $name: $what"; else
    echo "  FAIL $name: $what"; sed 's/^/       /' out.txt | head -20; fail=1; fi
}


# stress: the DOS boot's sftp path, many times; a stall is caught with the
# machine's state
N=${N:-30}
timeout --foreground 1500 "$QEMU" -drive file=disk.img,format=raw,if=floppy -m 128 -display none -no-reboot \
  -nic user,model=e1000,hostfwd=tcp:127.0.0.1:$PORT-:22 -debugcon file:debug.log \
  -monitor unix:mon.sock,server,nowait </dev/null &
QPID=$!
for i in $(seq 1 120); do grep -aq "sshd: listening" debug.log 2>/dev/null && break; sleep 1; done
echo "-- started in $i s"
head -c 50000 /dev/urandom > blob
printf 'put blob /A/UP.BIN\nls -l /A\nget /A/UP.BIN back\nrm /A/UP.BIN\nls /\n' > batch
good=0
for n in $(seq 1 $N); do
  rm -f back
  t0=$SECONDS
  if timeout 90 sftp -b batch -P $PORT "${OPTS[@]:0:12}" -i "$WORK/id" dos@127.0.0.1 > out.txt 2>&1 && cmp -s blob back; then
    good=$((good + 1)); echo "   round $n ok ($((SECONDS - t0)) s)"
  else
    echo "  FAIL round $n ($((SECONDS - t0)) s)"; tail -4 out.txt | sed 's/^/       /'
    python3 - <<'PY' 2>/dev/null || true
import socket, time
s = socket.socket(socket.AF_UNIX); s.connect("mon.sock"); time.sleep(0.3); s.recv(65536)
for i in range(6):
    s.sendall(b"info registers\n"); time.sleep(0.5)
    d = s.recv(65536).decode("latin1")
    print("       cpu: " + " ".join(x for x in d.split() if x.startswith(("EIP=", "EFL=", "ESP=", "EAX=", "CR0="))) +
          " | " + " ; ".join(l[:14] for l in d.split("\n") if l.startswith(("CS ", "SS "))))
s.sendall(b"info pic\n"); time.sleep(0.5); print(s.recv(65536).decode("latin1"))
for i in range(3):
    s.sendall(b"sendkey ctrl-alt-f12\n"); time.sleep(1.2)
PY
    grep -a "PANIC\|^kbd: \|^bios: INT\|^v86: a program\|^vm: \|^nic\|^sshd\|^dma\|^fdc" debug.log | tail -70 | sed 's/^/       monitor: /'
    break
  fi
done
kill $QPID 2>/dev/null || true
echo "SSH STRESS: $good of $N rounds"
[ $good = $N ]
