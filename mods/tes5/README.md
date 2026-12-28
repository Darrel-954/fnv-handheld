# Skyrim performance plugins

`Merged_Performance.esp` combines the 24 plugins in this folder into one, in the order of `order.txt` (the last one wins).
New installs load only the merged file; the originals are here so it can be rebuilt or used separately.

Do not enable the merged file together with the separate ones.

The plugins are other people's work, not the port's. Credits, as recorded in the files themselves:

| Plugin | Author in the file |
|---|---|
| `poor man's skyrim.esp` | Squirrel1256 |
| `declutter_decorative_outside_plants.esp`, `declutter_pots_and_broken_urns.esp`, `declutter_shadow_omnidirectional_lights.esp` | tundrowalker |
| `reduced distance npc greetings.esp` | Cipscis |
| the others | not recorded (`DEFAULT`) |

If you are an author and want a file credited differently or removed, please open an issue.

Rebuild (needs your own game's `Data` folder for the original object positions; removed objects are disabled, not deleted):

    python3 scripts/tes5/merge_esps.py --master <Skyrim>/Data mods/tes5 mods/tes5/order.txt mods/tes5/Merged_Performance.esp
    python3 scripts/tes5/verify_merge.py mods/tes5 mods/tes5/order.txt mods/tes5/Merged_Performance.esp
