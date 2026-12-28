# Skyrim performance plugins

`Merged_Performance.esp` combines the 24 plugins in this folder into one, in the order of `order.txt` (the last one wins).
New installs load only the merged file; the originals are here so it can be rebuilt or used separately.

Do not enable the merged file together with the separate ones.

The plugins are other people's work, not the port's. All credit goes to their authors, who published them on the Steam
Workshop (Skyrim, 2011). The separate files here are unmodified; the merged file combines them.

| Mod | Author | File |
|---|---|---|
| [Declutter: City - Riften](https://steamcommunity.com/sharedfiles/filedetails/?id=314144546) | Team Vladof (tundrowalker) | `declutter_city_riften.esp` |
| [Declutter: City - Whiterun](https://steamcommunity.com/sharedfiles/filedetails/?id=314121446) | Team Vladof (tundrowalker) | `declutter_city_whiterun.esp` |
| [Declutter: Mountain Clouds](https://steamcommunity.com/sharedfiles/filedetails/?id=322175153) | Team Vladof (tundrowalker) | `declutter_clouds.esp` |
| [Declutter: Outdoor Decorative Plants](https://steamcommunity.com/sharedfiles/filedetails/?id=113025361) | Team Vladof (tundrowalker) | `declutter_decorative_outside_plants.esp` |
| [Declutter: Footsteps](https://steamcommunity.com/sharedfiles/filedetails/?id=328533205) | Team Vladof (tundrowalker) | `declutter_footsteps.esp` |
| [Declutter: Floor & Wall Decor](https://steamcommunity.com/sharedfiles/filedetails/?id=312806426) | Team Vladof (tundrowalker) | `declutter_interior_floor_coverings.esp` |
| [Declutter: Worthless Loot](https://steamcommunity.com/sharedfiles/filedetails/?id=315298425) | Team Vladof (tundrowalker) | `declutter_loot.esp` |
| [Declutter: Object Overlays](https://steamcommunity.com/sharedfiles/filedetails/?id=321104260) | Team Vladof (tundrowalker) | `declutter_object_overlays.esp` |
| [Declutter: Plant & Tree Movement](https://steamcommunity.com/sharedfiles/filedetails/?id=320793045) | Team Vladof (tundrowalker) | `declutter_plant_animations.esp` |
| [Declutter: Ruins](https://steamcommunity.com/sharedfiles/filedetails/?id=112806243) | Team Vladof (tundrowalker) | `declutter_pots_and_broken_urns.esp` |
| [Declutter: Roads](https://steamcommunity.com/sharedfiles/filedetails/?id=318654780) | Team Vladof (tundrowalker) | `declutter_roads.esp` |
| [Declutter: Omnidirectional Shadow Lights](https://steamcommunity.com/sharedfiles/filedetails/?id=113299050) | Team Vladof (tundrowalker) | `declutter_shadow_omnidirectional_lights.esp` |
| [Declutter: Small Rocks](https://steamcommunity.com/sharedfiles/filedetails/?id=313588487) | Team Vladof (tundrowalker) | `declutter_small_rocks.esp` |
| [Declutter: Snow & Ice](https://steamcommunity.com/sharedfiles/filedetails/?id=313689457) | Team Vladof (tundrowalker) | `declutter_snow.esp` |
| [Declutter: Water Rapids](https://steamcommunity.com/sharedfiles/filedetails/?id=318937902) | Team Vladof (tundrowalker) | `declutter_water_rapids.esp` |
| [Declutter: Webs](https://steamcommunity.com/sharedfiles/filedetails/?id=315291792) | Team Vladof (tundrowalker) | `declutter_webs.esp` |
| [Skyrim Performance Particles](https://steamcommunity.com/sharedfiles/filedetails/?id=279135136) | TheOtherGuy | `performance decal.esp` |
| [Skyrim Performance Rocks](https://steamcommunity.com/sharedfiles/filedetails/?id=279015478) | TheOtherGuy | `performance rocks.esp` |
| [Skyrim Performance Trees](https://steamcommunity.com/sharedfiles/filedetails/?id=279003259) | TheOtherGuy | `performance tree.esp` |
| [Skyrim Performance Animation](https://steamcommunity.com/sharedfiles/filedetails/?id=283051255) | TheOtherGuy | `skyrim performance animation.esp` |
| [Skyrim Performance Underwater Grass](https://steamcommunity.com/sharedfiles/filedetails/?id=282319716) | TheOtherGuy | `skyrim performance underwater grass.esp` |
| [NoFallingLeaves](https://steamcommunity.com/sharedfiles/filedetails/?id=268916967) | Evangle20 | `zznoleavesvanilla.esp` |
| [Reduced Distance NPC Greetings](https://steamcommunity.com/sharedfiles/filedetails/?id=7492) | Cipscis | `reduced distance npc greetings.esp` |
| [Poor Man's Skyrim](https://steamcommunity.com/sharedfiles/filedetails/?id=130953957) | Squirrel1256 | `poor man's skyrim.esp` |

TheOtherGuy credits Cauug for the idea of the underwater grass mod.

If you are an author and want a file credited differently or removed, please open an issue.

Rebuild (needs your own game's `Data` folder for the original object positions; removed objects are disabled, not deleted):

    python3 scripts/tes5/merge_esps.py --master <Skyrim>/Data mods/tes5 mods/tes5/order.txt mods/tes5/Merged_Performance.esp
    python3 scripts/tes5/verify_merge.py mods/tes5 mods/tes5/order.txt mods/tes5/Merged_Performance.esp
