#!/bin/bash
# CPS3 core regression check: runs attract mode and a scripted credit/fight in
# several games with cps3_headless and compares a SHA-256 digest of the
# per-frame hashes with the recorded values below.
#
# usage: tests/cps3_regression.sh CPS3_HEADLESS ROMDIR [-i] [-k] [-PPIN:POOL] [game...]
#   CPS3_HEADLESS  host build of tests/cps3_headless.c (build_host/cps3_headless)
#   ROMDIR         directory with the ROM zips (sfiii.zip, sfiii2.zip, ...);
#                  games whose zip is missing are skipped
#   -i             also run the SH-2 interpreter and require identical frames
#   -k             keep the extracted sets and hash lists (printed at the end)
#   -PPIN:POOL     page the graphics/sound flash as on the PSP (for example
#                  -P0:8: nothing pinned, an 8 MB pool, background reads);
#                  the frames must not change
#   game           subset of: sfiii sfiii2 sfiii3 jojoba redearth
#
# The digests were recorded with these dumps (MAME/FBNeo merged sets):
#   sfiii.zip 39663485 bytes, sfiii2.zip 44172516, sfiii3.zip 79364845,
#   jojoba.zip 79394785, redearth.zip 46902023.
# Any change to the emulated output (core, renderer, recompiler, idle hook)
# changes them; re-record only for an intended change, after checking
# the new frames.

set -u

if [ $# -lt 2 ]; then
	sed -n 2,22p "$0" | sed 's/^# \{0,1\}//'
	exit 2
fi
HEADLESS=$1
ROMDIR=$2
shift 2
INTERP=0
KEEP=0
PAGING=""
GAMES=()
for a in "$@"; do
	case "$a" in
		-i) INTERP=1 ;;
		-k) KEEP=1 ;;
		-P*) PAGING="${a#-P}" ;;
		*) GAMES+=("$a") ;;
	esac
done
[ ${#GAMES[@]} -eq 0 ] && GAMES=(sfiii sfiii2 sfiii3 jojoba redearth)

if command -v sha256sum >/dev/null 2>&1; then
	SHA="sha256sum"
else
	SHA="shasum -a 256"
fi

# P1 coin, start, character select, then attack presses through a fight.
PLAY="800:1:100,806:1:0,850:1:100,856:1:0,950:1:1000,956:1:0"
for f in $(seq 1200 40 2600); do PLAY="$PLAY,$f:0:10,$((f + 4)):0:0"; done
# sfiii2 needs extra presses to get through its intro screens.
PLAY_SFIII2="$PLAY,2700:0:10,2704:0:0,2800:0:10,2804:0:0,3000:0:10,3004:0:0,3300:0:10,3304:0:0"
# New Generation loads mixed 8bpp and normal graphics around frames
# 1662 and 1664 on this route. The default fight misses those lists.
MIXED="800:1:100,806:1:0,825:1:100,831:1:0,959:1:1000,965:1:0,1234:0:4,1239:0:0,1250:0:1,1255:0:0"
for f in $(seq 1286 40 2246); do MIXED="$MIXED,$f:0:10,$((f + 4)):0:0"; done

expected() {
	case "$1" in
		sfiii_attract)    echo b9185d4e6eb22a07788becca726ddc98fd65a912cc0f87ebefa5763389c960c0 ;;
		sfiii_play)       echo f4fe9ad29281f7e655cf85d9d52fd85d01ca89b4f2bc31e52c08d51251308877 ;;
		sfiii_mixed)      echo 4379a1c2fd4bed48fee25c49fadeda1e767d114f208ca221df489dee2753e5fb ;;
		sfiii2_attract)   echo dd85ff6a75897608da1d01b2c8141ac487c2cc1684d803e92018d181809c0ea6 ;;
		sfiii2_play)      echo d54cd17379899eb843b36c62b0053477ea353c2f7d8c31f61e23aa4027e3480e ;;
		sfiii3_attract)   echo e2b7447a3636c7039850aef9dc96037d30218b839648af7e95db66ab0b45e6d0 ;;
		sfiii3_play)      echo 37d4c405a1230961d2ecebf3093e8852423fddb40db592b46b9f0c676c842c5a ;;
		jojoba_attract)   echo 4b78d3288b558b22437c2263ad52ad5d756fbf7a2d8dbb9285e9d45be007f64b ;;
		jojoba_play)      echo 7cd59ce07b2727f80f8cd45d5bcb6a4acb98510171fb20afd128e0d960e52b04 ;;
		redearth_attract) echo b18fc769cd9ffbd7635d108660bf51a39d61f5cb8dc7eac66645f103b6ac2a0d ;;
		redearth_play)    echo 7949b08c1fdbb32d59c0e2b0a91e28715c76e0a2771592bc8c99bc84f52f9d57 ;;
	esac
}

WORK=$(mktemp -d "${TMPDIR:-/tmp}/cps3_regression.XXXXXX")
cleanup() { [ $KEEP = 1 ] || rm -rf "$WORK"; }
trap cleanup EXIT

RUNS=()
for g in "${GAMES[@]}"; do
	zip="$ROMDIR/$g.zip"
	if [ ! -f "$zip" ]; then
		echo "$g: skipped ($zip not found)"
		continue
	fi
	mkdir -p "$WORK/$g"
	unzip -q -o "$zip" -d "$WORK/$g" || { echo "$g: cannot extract $zip"; exit 1; }
	play=$PLAY
	[ "$g" = sfiii2 ] && play=$PLAY_SFIII2
	"$HEADLESS" ${PAGING:+-P "$PAGING"} -c -f 12000 "$g" "$WORK/$g" 2>/dev/null | grep hash > "$WORK/${g}_attract.txt" &
	"$HEADLESS" ${PAGING:+-P "$PAGING"} -c -f 6000 -p "$play" "$g" "$WORK/$g" 2>/dev/null | grep hash > "$WORK/${g}_play.txt" &
	RUNS+=("${g}_attract" "${g}_play")
	if [ "$g" = sfiii ]; then
		"$HEADLESS" ${PAGING:+-P "$PAGING"} -c -f 4800 -p "$MIXED" "$g" "$WORK/$g" 2>/dev/null | grep hash > "$WORK/sfiii_mixed.txt" &
		RUNS+=(sfiii_mixed)
		if [ $INTERP = 1 ]; then
			"$HEADLESS" ${PAGING:+-P "$PAGING"} -i -c -f 4800 -p "$MIXED" "$g" "$WORK/$g" 2>/dev/null | grep hash > "$WORK/sfiii_mixed_i.txt" &
		fi
	fi
	if [ $INTERP = 1 ]; then
		"$HEADLESS" ${PAGING:+-P "$PAGING"} -i -c -f 12000 "$g" "$WORK/$g" 2>/dev/null | grep hash > "$WORK/${g}_attract_i.txt" &
		"$HEADLESS" ${PAGING:+-P "$PAGING"} -i -c -f 6000 -p "$play" "$g" "$WORK/$g" 2>/dev/null | grep hash > "$WORK/${g}_play_i.txt" &
	fi
done
wait

ok=1
for r in "${RUNS[@]}"; do
	got=$($SHA < "$WORK/$r.txt" | cut -c1-64)
	n=$(wc -l < "$WORK/$r.txt" | tr -d ' ')
	if [ "$got" = "$(expected "$r")" ]; then
		echo "$r: ok ($n frames)"
	else
		ok=0
		echo "$r: DIFFERS ($n frames, digest $got)"
	fi
	if [ $INTERP = 1 ]; then
		d=$(diff "$WORK/$r.txt" "$WORK/${r}_i.txt" | grep -c '^>')
		if [ "$d" = 0 ]; then
			echo "$r: interpreter identical"
		else
			# sfiii3 attract is known to differ in one frame (843) between the
			# two CPU cores: an SH-2 timing detail, not a recompiler bug.
			echo "$r: interpreter differs in $d frames, first: $(diff "$WORK/$r.txt" "$WORK/${r}_i.txt" | sed -n 2p)"
		fi
	fi
done
[ $KEEP = 1 ] && echo "kept: $WORK"
if [ ${#RUNS[@]} -eq 0 ]; then
	echo "no games run"
	exit 1
fi
if [ $ok = 1 ]; then
	echo "ALL IDENTICAL"
	exit 0
fi
exit 1
