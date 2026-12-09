# usage: fps.sh tag... (on device) -> fps between porch+5s and the end of the run
for t in "$@"; do
awk -v tag=$t '/on the porch/ && !p {p=$1} /frame [0-9]+ presented/ && p && $1>p+5 {if (!t0) {t0=$1; f0=$4} t1=$1; f1=$4} END {printf "%-8s porch %5.1fs  %5.2f fps (%d frames over %.0fs)\n", tag, p, (f1-f0)/(t1-t0), f1-f0, t1-t0}' /tmp/fnv_$t.log
done
