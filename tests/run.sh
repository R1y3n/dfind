#!/bin/sh
# Regression tests: every result is compared with GNU find.
#   live walker : always
#   ext2/3/4    : when mke2fs is available (images are built with `mke2fs -d`,
#                 no root or mounting needed; the raw engine reads the image)
# Usage: make test
set -u
D="$(cd "$(dirname "$0")/.." && pwd)/build/dfind"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
PASS=0; FAIL=0

# ---- a nasty tree: odd names, links, fifos, empty dirs, depth > PATH_MAX ----
python3 - "$T/tree" <<'PY'
import os, random, sys
random.seed(1); root = sys.argv[1]; os.makedirs(root); dirs = [root]
for i in range(300):
    d = os.path.join(random.choice(dirs), random.choice(['d','sub','x y','Ünï','a.b','.hid']) + str(i))
    os.makedirs(d); dirs.append(d)
n = 0
for d in dirs:
    for k in range(random.randint(0, 12)):
        f = os.path.join(d, 'file%d%s' % (n, random.choice(['.log','.txt','.C','',' sp.log']))); n += 1
        open(f, 'wb').write(b'x' * random.choice([0, 0, 10, 5000, 70000]))
    if random.random() < .1: os.symlink('../t%d.log' % n, os.path.join(d, 'lnk%d' % n))
    if random.random() < .05: os.mkfifo(os.path.join(d, 'fifo%d' % n))
cwd = os.getcwd(); os.chdir(root); os.makedirs('deep'); os.chdir('deep')
for i in range(500):
    os.mkdir('abcdefgh%d' % (i % 10)); os.chdir('abcdefgh%d' % (i % 10))
open('needle.log', 'w').close(); os.chdir(cwd)
PY

QUERIES='|-type f|-type d|-type l|-type p|-name *.log|-iname FILE1*|-name file1?.txt|-maxdepth 2|-mindepth 2 -maxdepth 4 -type f|-empty|-empty -type d|-type f -size +4k|-type f -size 0|-path */sub*/*.log|-lname *.log|-type f -mtime +30|-name .hid*|-name needle.log|-perm 644 -type f'

check() { # label, expected-file, actual-file
  if cmp -s "$2" "$3"; then PASS=$((PASS+1)); else FAIL=$((FAIL+1)); echo "FAIL: $1"; diff "$2" "$3" | head -3 | cut -c1-120; fi
}

echo "== live walker"
OLDIFS=$IFS; IFS='|'; set -f
for q in $QUERIES; do
  IFS=$OLDIFS
  ( cd "$T" && find tree $q 2>/dev/null | sort ) > "$T/a"
  ( cd "$T" && "$D" tree -live $q 2>/dev/null | sort ) > "$T/b"
  check "live $q" "$T/a" "$T/b"
  IFS='|'
done
IFS=$OLDIFS; set +f

if command -v mke2fs >/dev/null 2>&1; then
  echo "== ext engine (images)"
  rm -rf "$T/src"; cp -a "$T/tree" "$T/src" 2>/dev/null; rm -rf "$T/src/deep" 2>/dev/null   # mke2fs -d cannot import >PATH_MAX
  for cfg in "ext4:" "ext4:-b 1024" "ext2:" "ext3:-b 2048" "ext4:-O 64bit,^resize_inode,meta_bg" "ext4:-O inline_data -I 256" "ext2:-O ^filetype"; do
    fs=${cfg%%:*}; opts=${cfg#*:}
    img="$T/e.img"; rm -f "$img"; truncate -s 600M "$img"
    mke2fs -q -F -t "$fs" -N 20000 $opts -d "$T/src" "$img" >/dev/null 2>&1 || { echo "skip: mke2fs $cfg"; continue; }
    IFS='|'; set -f
    for q in $QUERIES; do
      IFS=$OLDIFS
      ( cd "$T" && find src $q 2>/dev/null | sed -e 's|^src$|/|' -e 's|^src/|/|' | grep -vx '/lost+found' | sort ) > "$T/a"
      "$D" / --dev "$img" -table $q 2>/dev/null | grep -vx '/lost+found' | sort > "$T/b"
      check "ext [$fs $opts] $q" "$T/a" "$T/b"
      IFS='|'
    done
    IFS=$OLDIFS; set +f
  done
else
  echo "mke2fs not found: skipping ext engine tests"
fi

echo "passed=$PASS failed=$FAIL"
[ "$FAIL" -eq 0 ]
