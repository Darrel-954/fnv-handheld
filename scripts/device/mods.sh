# On the device: porch graphics runs for each mod configuration (2026-12-08 mod survey). Restores the user's
# plugins.txt and the NVMIM folder names at the end. Check that the user is not playing first.
D=/storage/roms/ports/fnv/Data; P=/storage/roms/ports/fnv/docs/FalloutNV/plugins.txt
cp $P $P.mods-backup
cd $D; [ -d meshes ] && mv meshes meshes.nvmim; [ -d textures ] && mv textures textures.nvmim
DLC="FalloutNV.esm\r\nDeadMoney.esm\r\nHonestHearts.esm\r\nOldWorldBlues.esm\r\nLonesomeRoad.esm\r\nGunRunnersArsenal.esm\r\n"
run() { # tag plugins-extra [env]
  printf "$DLC$2" > $P
  sh /storage/roms/ports/fnv/gfxrun.sh "$1" $3
}
run dlc ""
run titans "PerformanceOfTheTitans.esm\r\n"
run gods "Performance Of The Gods.esp\r\n"
run opt "FNV_Optimization.esm\r\n"
cd $D; mv meshes.nvmim meshes; mv textures.nvmim textures
run nvmim "NVMIM.esp\r\n" "FNV_INI_EXTRA=bInvalidateOlderFiles:Archive=1;SInvalidationFile:Archive="
run all "PerformanceOfTheTitans.esm\r\nFNV_Optimization.esm\r\nPFTP - Merged.esm\r\nNVMIM.esp\r\nPerformance Of The Gods.esp\r\n" "FNV_INI_EXTRA=bInvalidateOlderFiles:Archive=1;SInvalidationFile:Archive="
cd $D; mv meshes meshes.nvmim; mv textures textures.nvmim
mv $P.mods-backup $P
echo done
