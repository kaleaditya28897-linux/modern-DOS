#!/bin/bash
# Games for the compatibility tests into /opt/games (used by the
# Containerfile), the packages of the FreeDOS 1.4 games repository, checked
# against their SHA-256:
#
#   kiloblas  Kiloblaster, (c) 1992 Allen Pilgrim / Epic MegaGames,
#             freeware since 2008 (its LICENSE.TXT comes along)
#   liquiwar  Liquid War 5.6.4, (c) Christian Mauduit, GPL v2 (its
#             copying.txt comes along): the DOS program and its data
#
# Only the tests run them (tests/compat/game.sh); they are not part of
# modernDOS.
#
# Usage: build/games.sh [directory with kiloblas.zip and liquiwar.zip]
#        (default: download them)

set -e
URL=https://www.ibiblio.org/pub/micro/pc-stuff/freedos/files/repositories/1.4/games
DEST=${GAMES_DEST:-/opt/games}
FROM=$1

fetch() {   # fetch name sha256: the checked package's path
  local zip
  if [ -n "$FROM" ]; then
    zip=$FROM/$1.zip
  else
    zip=$(mktemp)
    curl -fsSL --retry 5 --retry-delay 5 -o "$zip" "$URL/$1.zip"
  fi
  echo "$2  $zip" | sha256sum -c - >&2
  echo "$zip"
}

ZIP=$(fetch kiloblas 74b580c38063e21d749e76c0e087d069ce69b8ad68ae3c39d7c4ce2f6ded3da6)
rm -rf "$DEST/kiloblas"
mkdir -p "$DEST/kiloblas"
python3 - "$ZIP" "$DEST/kiloblas" <<'PY'
import os, sys, zipfile
z = zipfile.ZipFile(sys.argv[1])
n = 0
for i in z.infolist():
    name = i.filename.upper()
    if name.startswith("GAMES/KILOBLAS/") and not name.endswith("/"):
        open(os.path.join(sys.argv[2], os.path.basename(name)), "wb").write(z.read(i))
        n += 1
print("kiloblas: %d files" % n)
PY

ZIP=$(fetch liquiwar 5ad1a6507883f9aacb0ad1914b7dbc266afc640f081797a0638e7e8de92f9ad9)
rm -rf "$DEST/liquiwar"
mkdir -p "$DEST/liquiwar/DATA"
python3 - "$ZIP" "$DEST/liquiwar" <<'PY'
import os, sys, zipfile
z = zipfile.ZipFile(sys.argv[1])
for src, dst in (("lwdos.exe", "LWDOS.EXE"), ("cwsdpmi.exe", "CWSDPMI.EXE"), ("data/lw.dat", "DATA/LW.DAT"),
                 ("doc/txt/copying.txt", "COPYING.TXT")):
    open(os.path.join(sys.argv[2], dst), "wb").write(z.read("GAMES/LIQUIWAR/" + src))
print("liquiwar: 4 files")
PY
