#!/bin/bash
# Build fat32lib for this Mac and wear out a few disk images: run.sh OUTDIR [FAT32LIB.C]
# macOS's own fsck_msdos says whether each is still sound, and macOS reads the
# files back. Nothing needs sudo: the images are attached as this user's.
O=${1:?outdir}; R=$(cd "$(dirname "$0")/../.." && pwd); SRC=${2:-$R/modules/fat32lib/fat32lib.c}
rm -f "$O"/done[0-9]*
mkdir -p "$O/common" "$O/modules/fat32lib" "$O/tools/fat_host" || exit 1
cp "$R"/common/*.h "$O/common/" && cp "$SRC" "$O/modules/fat32lib/fat32lib.c" && cp "$R/tools/fat_host/fattest.c" "$O/tools/fat_host/" || exit 1
# A Mac is not a machine UbiqOS makes system calls on, and this makes none.
sed -i '' 's/^#error "UbiqOS does not know how.*/int32_t ubiqos_syscall(uint32_t id, uint32_t a, uint32_t b, uint32_t c);/' "$O/common/ubiqos_abi.h" || exit 1
echo '#include <string.h>' > "$O/common/ubiqos_string.h"
W=; grep -q fat_dirty "$O/modules/fat32lib/fat32lib.c" && W=-DWRITES_LATER    # an older one can be measured too
grep -q ubiqos_fat_settle "$O/modules/fat32lib/fat32lib.c" && W="$W -DSETTLES"
grep -q fat_touch "$O/modules/fat32lib/fat32lib.c" && W="$W -DKEEPS_TIMES"
clang $W -g -O1 -w -fsanitize=address,undefined -fno-sanitize-recover=undefined "$O/tools/fat_host/fattest.c" -o "$O/fattest" || exit 1

attach() { hdiutil attach -imagekey diskimage-class=CRawDiskImage "$@" 2> /dev/null | head -1 | awk '{print $1}'; }
blank() {  # 300 MB in clusters of 4 kB, which is as a card of that size has them
    mkfile -n 300m "$1" || return 1
    local d; d=$(attach -nomount "$1") || return 1
    newfs_msdos -F 32 -c 8 "${d/disk/rdisk}" > /dev/null 2>&1; local rc=$?
    hdiutil detach "$d" > /dev/null 2>&1; return $rc
}
# What fsck says, beyond its own progress and the free count in FSInfo, which is a
# hint that this code has never kept and macOS puts right by itself.
sound() {
    local d; d=$(attach -nomount -readonly "$1"); fsck_msdos -n "${d/disk/rdisk}" 2>&1 | grep -v "^\*\*\|FSInfo\|^Fix\|^: no"; hdiutil detach "$d" > /dev/null 2>&1
}
blank "$O/blank.img" || { echo "FAIL  could not make an image"; exit 1; }
cp -c "$O/blank.img" "$O/speed.img"; "$O/fattest" "$O/speed.img" speed 2> /dev/null

worn() {
    local i="$O/seed$1.img"; cp -c "$O/blank.img" "$i"
    "$O/fattest" "$i" "$1" 4000 2> "$i.err" || { echo "FAIL  seed $1: $(tail -2 "$i.err")"; return 1; }
    sound "$i" > "$i.fsck"; [ "$(grep -vc "files, .* free" "$i.fsck")" = 0 ] || { echo "FAIL  seed $1: fsck"; cat "$i.fsck"; return 1; }
    local mnt="$O/mnt$1"; mkdir -p "$mnt"; local d; d=$(attach -readonly -nobrowse -mountpoint "$mnt" "$i")
    python3 - "$i.sums" "$mnt" <<'PY' || { hdiutil detach "$d" > /dev/null 2>&1; return 1; }
import os, sys, time
# macOS takes the time of day on a card with the summer time there is now, not the
# one there was then, so a file from the other half of the year is an hour out.
now = time.localtime().tm_gmtoff
shown = lambda t: t and t + time.localtime(t).tm_gmtoff - now
want = {}
for l in open(sys.argv[1]): h, n, t, p = l.rstrip("\n").split(" ", 3); want[p.lower()] = (h, int(n), shown(int(t)))
have = {}
for at, ds, fs in os.walk(sys.argv[2]):
    ds[:] = [d for d in ds if not d.startswith(".")]
    for f in fs:
        if f.startswith("."): continue
        b = open(os.path.join(at, f), "rb").read(); h = 2166136261
        for c in b: h = ((h ^ c) * 16777619) & 0xffffffff
        have["./" + os.path.relpath(os.path.join(at, f), sys.argv[2]).lower()] = (f"{h:08x}", len(b), int(os.stat(os.path.join(at, f)).st_mtime) if any(v[2] for v in want.values()) else 0)
if have != want: print("FAIL  macOS reads something else:", set(have.items()) ^ set(want.items())); sys.exit(1)
print(f"ok    macOS finds the same {len(have)} files with the same dates, and fsck nothing to say")
PY
    hdiutil detach "$d" > /dev/null 2>&1
}
# The power going at some write. Four things may be left, all there by choice and
# explained in fat32lib.c: a file that was growing has its new clusters and still
# its old length, or if it had none, or was being removed, they are nobody's; one in
# the middle of being renamed has both names, and a long name half written or half
# erased is fragments without a file. What may never be
# left is a file that claims what is not its own, or not there.
cut() {
    local i="$O/cut$1.img" doing; cp -c "$O/blank.img" "$i"
    doing=$("$O/fattest" "$i" 7 4000 "$1" 2> /dev/null); [ $? = 3 ] || { echo "FAIL  never got to write $1"; return 1; }
    sound "$i" | grep -v "files, .* free\|^Truncate\|^Remove\|^Reconnect\|^Drop" > "$i.fsck"
    local says; says=$(grep -v "Invalid long filename\|too many clusters allocated\|Found orphan cluster\|Found [0-9]* orphaned cluster" "$i.fsck")
    [ "$doing" = rename ] && says=$(echo "$says" | grep -v "starts with cross-linked cluster\|should at most be 0" | awk '{ if ($0 ~ /chain starting at/ && $(NF) == $(NF-5)) next; print }')
    if [ -n "$says" ]; then echo "FAIL  cut at write $1, in a $doing: $says"; return 1; fi
    echo "ok    cut at write $1, in a $doing: $(grep -c . "$i.fsck") remarks"
}
# Run in the background, six at a time, and counted: a check that stopped before
# it said anything is a failure too.
ran=0; bad=0; pids=()
finish() { for p in "${pids[@]}"; do wait "$p" || bad=$((bad + 1)); done; pids=(); }
for s in 1 2 3 4; do (worn $s && touch "$O/done$s") & pids+=($!); ran=$((ran + 1)); done; finish
for c in ${CUTS:-77 501 1777 2900 4242 5555 6801 7349 8123 9001 9777 10400 11011 12345 13579 14141 15013 16000}; do
    (cut $c && touch "$O/done$c") & pids+=($!); ran=$((ran + 1))
    [ ${#pids[@]} = 6 ] && finish
done
finish
did=$(ls "$O"/done* 2> /dev/null | wc -l)
[ $did = $((ran - bad)) ] || bad=$((ran - did))
echo "$did of $ran passed"; exit $bad
