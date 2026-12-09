# user vs kernel CPU per thread over 5 s, plus kernel reclaim counters
P=$(pidof fnv_a64gfx); [ -z "$P" ] && exit 0
snap() { for t in /proc/$P/task/*; do echo "$(cat $t/comm | tr ' ' _) $(cut -d' ' -f14,15 $t/stat 2>/dev/null)"; done; }
vm() { grep -E "^(allocstall|pgsteal_direct|pgscan_direct|compact_stall|pgmajfault|pswpout) " /proc/vmstat | tr '\n' ' '; grep -E "allocstall" /proc/vmstat | awk '{s+=$2} END {print "allocstall_total", s}'; }
a=$(snap); v1=$(vm); sleep 5; b=$(snap); v2=$(vm)
echo "$a" > /tmp/sa; echo "$b" > /tmp/sb
awk 'NR==FNR{u[$1]+=$2; k[$1]+=$3; next}{u2[$1]+=$2; k2[$1]+=$3}END{for(n in u2){du=(u2[n]-u[n])/5; dk=(k2[n]-k[n])/5; if(du+dk>=3) printf "%-18s user %4.0f%%  kernel %4.0f%%\n", n, du, dk}}' /tmp/sa /tmp/sb | sort -k3 -nr
echo "before: $v1"; echo "after:  $v2"
