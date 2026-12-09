# RSS (and swap) of the running game grouped by mapping: binary, each library, heap/anonymous, files
P=$(pidof fnv_a64gfx); [ -z "$P" ] && exit 0
awk '/^[0-9a-f]+-[0-9a-f]+ /{name=$6; if(name=="") name="[anon]"; sub(/.*\//,"",name); next}
     /^Rss:/{r[name]+=$2} /^Swap:/{s[name]+=$2}
     END{for(k in r) if (r[k]+s[k]>=2048) printf "%8.1f MB rss %7.1f MB swap  %s\n", r[k]/1024, s[k]/1024, k}' /proc/$P/smaps | sort -nr
grep -E "VmRSS|VmSwap" /proc/$P/status
