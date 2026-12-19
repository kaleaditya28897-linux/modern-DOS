#!/bin/bash
# The BIOS edition's SSH server under a long run of commands and file
# transfers, one after the other without a pause (runs inside the build
# container). A round that does not answer in time ends the test with the
# machine's state: registers, interrupt controller, the sessions (Ctrl+Alt+F12).
#
# Usage: tests/matrix/stress.sh [rounds] [qemu options for the machine]

set -e
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
WORK=$(mktemp -d)
VER=0.0.0-stresstest
OUT="$ROOT/_output/release"
trap 'kill $QPID 2>/dev/null || true; rm -rf "$WORK" "$OUT/modernDOS-$VER"*' EXIT
PORT=2227
N=${1:-40}
[ $# -gt 0 ] && shift
[ $# -gt 0 ] || set -- -machine q35 -cpu max -smp 2 -m 4096 -device ahci,id=ahci2 \
  -drive id=sd,file=disk.img,format=raw,if=none -device ide-hd,drive=sd,bus=ahci2.0,bootindex=0
export MTOOLS_SKIP_CHECK=1

cd "$WORK"
mkdir personal
ssh-keygen -q -t ed25519 -N "" -C tester -f id
sed 's/$/\r/' id.pub > personal/AUTHKEYS.TXT
head -c 32 /dev/urandom > personal/HOSTKEY.ED
PERSONAL="$WORK/personal" "$ROOT/release/build.sh" $VER > build.log 2>&1 || { tail -20 build.log; exit 1; }
cp "$OUT/modernDOS-$VER-bios.img" disk.img
head -c 100000 /dev/urandom > there.bin
OPTS=(-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR
      -o BatchMode=yes -o IdentitiesOnly=yes -o ConnectTimeout=20 -o ServerAliveInterval=10
      -o ServerAliveCountMax=3 -i "$WORK/id")
dos() { timeout 60 ssh "${OPTS[@]}" -p $PORT dos@127.0.0.1 "$@" 2>&1 | tr -d '\r'; }

qemu-system-x86_64 -display none $ACCEL "$@" -nic user,hostfwd=tcp:127.0.0.1:$PORT-:22,model=e1000 \
  -debugcon file:debug.log -monitor unix:mon.sock,server,nowait </dev/null > qemu.log 2>&1 &
QPID=$!
for i in $(seq 1 120); do grep -aq "sshd: listening" debug.log 2>/dev/null && break; sleep 1; done
grep -aq "sshd: listening" debug.log || { echo "  FAIL no SSH server"; tail -5 debug.log; exit 1; }
printf 'put there.bin /C/THERE.BIN\nget /C/THERE.BIN back.bin\nrm /C/THERE.BIN\n' > batch
good=0
for n in $(seq 1 $N); do
  t0=$SECONDS; what=; times=
  step() { local t=$SECONDS; "$@"; times="$times $((SECONDS - t))"; }
  s_ver() { dos "VER /R" > out.txt || true; grep -aq "modernDOS kernel" out.txt || what="VER"; }
  s_nosuch() { dos NOSUCH > out.txt || true; }
  s_echo() { dos NOSUCH > out.txt || true; dos "ECHO round $n" > out.txt || true; grep -aq "round $n" out.txt || what="ECHO after a command that is not there"; }
  s_pkg() { dos PKG > out.txt || true; grep -aqi "PKG" out.txt || what="PKG"; }
  s_sftp() { rm -f back.bin; timeout 120 sftp -b batch -P $PORT "${OPTS[@]}" dos@127.0.0.1 > out.txt 2>&1 || true; cmp -s there.bin back.bin || what="sftp"; }
  for st in ${STEPS:-ver echo pkg sftp}; do [ -z "$what" ] && step s_$st; done
  if [ -z "$what" ]; then good=$((good + 1)); echo "   round $n ok ($((SECONDS - t0)) s:$times)"; continue; fi
  echo "  FAIL round $n: $what ($((SECONDS - t0)) s)"; tail -4 out.txt | sed 's/^/       /'
  python3 - <<'PY' 2>/dev/null || true
import socket, time
s = socket.socket(socket.AF_UNIX); s.connect("mon.sock"); time.sleep(0.3); s.recv(65536)
for i in range(6):
    s.sendall(b"info registers\n"); time.sleep(0.5)
    d = s.recv(65536).decode("latin1")
    print("       cpu: " + " ".join(x for x in d.split() if x.startswith(("EIP=", "EFL=", "ESP=", "EAX=", "CR0="))) +
          " | " + " ; ".join(l[:14] for l in d.split("\n") if l.startswith(("CS ", "SS "))))
import collections
h = collections.Counter()
for i in range(300):
    s.sendall(b"info registers\n"); time.sleep(0.03)
    d = s.recv(65536).decode("latin1")
    eip = [x for x in d.split() if x.startswith("EIP=")]
    cs = [l.split()[1] for l in d.split("\n") if l.startswith("CS ")]
    vm = "V" if "EFL=0002" in d or "EFL=0003" in d else " "
    if eip and cs: h[(cs[0], eip[0][4:] if cs[0] != "0008" else eip[0][4:], vm)] += 1
for k, v in h.most_common(25): print("       eip: %4d  %s:%s %s" % (v, k[0], k[1], k[2]))
s.sendall(b"info pic\n"); time.sleep(0.5); print(s.recv(65536).decode("latin1"))
for i in range(3):
    s.sendall(b"sendkey ctrl-alt-f12\n"); time.sleep(1.2)
PY
  grep -a "PANIC\|^kbd: \|^bios: INT\|^v86: a program\|^vm: \|^nic\|^sshd\|^ipxe" debug.log | tail -70 | sed 's/^/       monitor: /'
  break
done
[ -n "$KEEPLOG" ] && cp debug.log "$ROOT/_output/stress-debug.log"
echo "STRESS TEST: $good of $N rounds"
[ $good = $N ]
