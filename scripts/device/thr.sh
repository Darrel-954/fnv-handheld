# per-thread CPU % over 5 s for the running game, per-core busy, and major page faults (disk reads, swap-ins)
P=$(pidof fnv_a64gfx); [ -z "$P" ] && exit 0
snap() { for t in /proc/$P/task/*; do echo "$(cat $t/comm | tr ' ' _) $(cut -d' ' -f14,15 $t/stat 2>/dev/null)" ; done | awk '{print $1, $2+$3}' | sort; }
mf() { cut -d' ' -f12 /proc/$P/stat; }
a=$(snap); c1=$(grep "^cpu" /proc/stat); m1=$(mf); sw1=$(grep -E "pswpin|pswpout" /proc/vmstat | tr '\n' ' ')
sleep 5
b=$(snap); c2=$(grep "^cpu" /proc/stat); m2=$(mf); sw2=$(grep -E "pswpin|pswpout" /proc/vmstat | tr '\n' ' ')
echo "$a" > /tmp/ta; echo "$b" > /tmp/tb
awk 'NR==FNR{x[$1]+=$2;next}{y[$1]+=$2}END{for(k in y){d=(y[k]-x[k])/5; if(d>=2) printf "%-18s %5.0f%%\n",k,d}}' /tmp/ta /tmp/tb | sort -k2 -nr
echo "$c1" > /tmp/ca; echo "$c2" > /tmp/cb
awk 'NR==FNR{for(i=2;i<=NF;i++)t+=$i; a[$1]=t; i5[$1]=$5+$6; t=0; next}{for(i=2;i<=NF;i++)t+=$i; dt=t-a[$1]; di=$5+$6-i5[$1]; printf "%s busy %3.0f%% (iowait incl. idle)\n",$1,100*(dt-di)/dt; t=0}' /tmp/ca /tmp/cb | head -1
echo "major faults: $((m2-m1)); vmstat before: $sw1 after: $sw2"
