# Address-range residency census of the running game: splits RSS/swap into the guest exe image, the
# recomp binary, the glibc heap, the guest arena [0x40000000,0xa7000000), the BMEM fixed area
# [0xa7000000,0xf7000000), file-backed libs, and other anon. Shows WHERE the working set lives while
# the game traverses (cell changes), which memmap.sh (by name) cannot. usage: sh census.sh <tag> [interval_s] [binary]
# Appends to /tmp/census_<tag>.txt; dumps the Mali driver's mem_allocs once when the game appears.
TAG=$1; IV=${2:-20}; B=${3:-fnv_a64gfx}
OUT=/tmp/census_$TAG.txt
: > $OUT
n=0
while true; do
  P=$(pidof $B); [ -z "$P" ] && { sleep 5; P=$(pidof $B); [ -z "$P" ] && break; }
  n=$((n+1))
  if [ $((n % 3)) -eq 1 ]; then
    { echo "=== mali mem_allocs (sample $n) ==="
      for d in /sys/kernel/debug/mali0/ctx/*/; do echo "-- $d"; cat "$d/mem_allocs" 2>/dev/null; done
    } >> $OUT 2>/dev/null
  fi
  {
    echo "=== t=$(date +%s) pid=$P ==="
    awk '
      function h2d(s,n,i,c,v){ n=0; for(i=1;i<=length(s);i++){ c=substr(s,i,1); v=index("0123456789abcdef",tolower(c))-1; n=n*16+v } return n }
      /^[0-9a-f]+-[0-9a-f]+ /{
        split($1,a,"-"); st=h2d(a[1]); nm=$6; if(nm=="") nm="[anon]";
        if(nm=="[heap]")            cls="glibc-heap";
        else if(st<0x20000000)      cls="guest-exe";
        else if(st<0x40000000)      cls="recomp-bin";
        else if(st<0xa7000000)      cls="arena";
        else if(st<0xf7000000)      cls="fixedBMEM";
        else if(index(nm,"/")>0)    cls="libs";
        else                        cls="anon-other";
        next
      }
      /^Rss:/{r[cls]+=$2} /^Swap:/{s[cls]+=$2}
      END{ for(k in r) printf "%-11s %8.1f %8.1f\n", k, r[k]/1024, s[k]/1024 }
    ' /proc/$P/smaps | sort -k2 -nr
    echo "mali $(awk '/mali0 /{printf "%d MB", $2*4/1024}' /sys/kernel/debug/mali0/gpu_memory)  pressure $(awk '/full/{print $2}' /proc/pressure/memory)"
    grep -E 'VmRSS|VmSwap' /proc/$P/status
  } >> $OUT 2>/dev/null
  sleep $IV
done