# usage (on device via ssh): [BIN=./fnv_a64pan] [END=s] [FROM=s] [TO=s] gfxrun.sh <tag> [ENV=..]: graphics run; reports the mean of the
# game's 5-second fps reports between FROM and TO seconds after arrival. END: when the run stops and the screenshot
# is taken. With an explicit FNV_START (quick, strip...): 30..60, END 140 (the DLC message boxes arrive ~10 s after the
# porch and are dismissed). The save was made once by: END=130 gfxrun.sh mksave FNV_START=quick FNV_SAVE=porch,45
# Default: load the porch save (Saves/porch.fos, DLC plugins.txt) and measure 10..40 s after arrival, stop at 100 s.
TAG=$1; shift
case "$*" in *FNV_START=*) DEF_FROM=30; DEF_TO=60; DEF_END=140;; *) set -- FNV_START=load:porch "$@"; DEF_FROM=10; DEF_TO=40; DEF_END=100;; esac
FROM=${FROM:-$DEF_FROM}; TO=${TO:-$DEF_TO}
sh /storage/roms/ports/fnv/devgfx.sh $TAG ${BIN:-./fnv_a64gfx} "${END:-$DEF_END}" "$@" >/dev/null 2>&1
awk '/\[boot\] stage/ { t=$1+0; if (!a && /on the porch/) a=t
       if (a && t>=a+from && t<=a+to) { for(i=1;i<=NF;i++) if ($(i+1)=="fps,") { s+=$i; n++ } } }
     END { if (n) printf "%s: %.2f fps (%d samples, arrived %.0f s)\n", tag, s/n, n, a; else print tag ": no samples (arrived " a ")" }' \
  tag=$TAG from=$FROM to=$TO /tmp/fnv_$TAG.log
grep "\[boot\] stage" /tmp/fnv_$TAG.log | tail -1 | sed 's/.*rss/  rss/' | cut -c1-100
echo "  message boxes: $(grep -c 'message box up' /tmp/fnv_$TAG.log), crashes: $(grep -c 'signal 11' /tmp/fnv_$TAG.log)"
grep -E "\[start\] (save|load)" /tmp/fnv_$TAG.log | sed 's/^/  /'
