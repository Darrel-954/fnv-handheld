#!/usr/bin/env python3
"""skip_ride.py <Skyrim Data dir> <output Data dir>: writes Skip_Intro_Ride.esp and Scripts/FNVSkipRideScript.pex
(Skyrim 2011, issue #4): a new game skips the cart ride to Helgen.

The plugin moves where the ride starts to where it ends: the two carts and their horses stand in Helgen's square (carts
parked), filed under that cell, and the horses' packages lead only there; the markers the intro puts everyone at (MQ101
stage 10), Tullius's and Hadvar's horses move along with their cart. The game then sets the ride up there as usual
(title, fade-in, everyone seated, the carts hitched), so nothing drives through the town. Its script (a start-game quest
of the plugin) waits for MQ101 stage 15 (seated, set moving) and sets the stages the road would have: 20 north gate, 22
Tullius, 25/26 gates closed behind, 30 inside, 35 (ends the ride's dialogue, starts the arrival scene), 37, 40 in the
square. The intro goes on unchanged from there: off the carts, roll call, character creation, the execution.

The script is assembled here (pexlib) and holds only our code and Skyrim.esm form IDs. The plugin copies the moved
references (and their world and cell records) from the user's own Skyrim.esm (world and cell: the last official master)
at build time: no game data in the repo. Load it before Merged_Performance.esp.
"""
import os, struct, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pexlib

SCRIPT = "FNVSkipRideScript"
MQ101 = 0x0003372B
REFS = [("MQ101", MQ101, "Quest")]   # script properties: name, Skyrim.esm form, type
START_AFTER = 15            # MQ101 stage 15: the ride's scene has put everyone in the carts and set them moving
STAGES = [20, 22, 25, 26, 30, 32, 35, 37, 40]   # what the road's triggers set; 32 = past the ledge (releases MQ101TorriLedgeScene, which holds Torri and Torolf: without it MQ101AlduinAttackScene1 never starts and Alduin never lands); 35 ends the ride's dialogue, 40 = in the square
# Each group is placed around its horse, standing where a full ride parks it (PC, 2026-12-29: x y z, rotation x y z in
# radians); everything else keeps its place relative to the horse from the editor, turned to the horse's new heading.
# The carts so stand 211 / 415 units behind their horses as at the normal start (parked, hitched, they are ~230): placed
# at the hitched spacing, a horse appeared on top of its cart's shafts and the two threw each other about.
PARK = {0x000B9DF2: (14870.0, -80822.6, 8222.2, 0.0, 0.0, 6.1399),   # horse 1 (its cart parks at 14905,-81053)
        0x000BB971: (14420.7, -80895.1, 8207.9, 0.0, 0.0, 6.1228)}   # horse 2 (its cart parks at 14469,-81108)
# The groups: the horse, its cart, the markers the intro puts its riders at, Tullius (ahead) or Hadvar (behind).
GROUPS = [
    (0x000B9DF2, [0x000B9DF3, 0x000B9DF2, 0x00046791, 0x00046793, 0x000A9DE9, 0x000A9DEA, 0x000A9DEB,
                  0x00046796, 0x000A9DE7]),   # horse 1, cart 1, Ulfric/guard 2/prisoners 2-4 markers, Tullius's marker + horse
    (0x000BB971, [0x000BB970, 0x000BB971, 0x0004678E, 0x0004678F, 0x00046790, 0x00046792, 0x000A9DE8,
                  0x00046795, 0x000654E1]),   # horse 2, cart 2, player/Lokir/Ralof/guard 1/prisoner 1 markers, Hadvar's marker + horse
]
# The cart horses' packages (MQ101CartHorse1/2Patrol1-5, chosen by GetStage) all lead to the horse's parking spot, so a
# horse never drives off with its cart whatever stage the intro is at when the script (late on the H700) sets the rest.
# Horse 1's last patrol already ends at its marker; horse 2's went from MQ101CartHorse2Marker5 (14640,-81544) to its spot,
# and a horse standing at the end of a patrol drives back to its start first. Patrol5 keeps its fragment (stage 41/39 on
# arrival, which the arrival scene waits for).
PARKED_AT = {0x000B9DF2: 0x000BF474, 0x000BB971: 0x00015B66}   # horse: its parking marker
PACKAGES = {0x000B9E1C: 0x000B9DF2, 0x000C28D5: 0x000B9DF2, 0x000BB981: 0x000B9DF2, 0x000BF473: 0x000B9DF2,
            0x000BF477: 0x000BB971, 0x000C28D7: 0x000BB971, 0x000BF47A: 0x000BB971, 0x000BF47B: 0x000BB971,
            0x000BF47C: 0x000BB971}   # package: the horse it moves
# A persistent reference moved inside Tamriel's persistent cell stays filed under the cell of its old place (3 cells away):
# moved carts had no cell and never loaded; re-filing them by script (MoveTo) came too late on the H700 (its script engine
# starts this quest after stage 12 has hitched and seated everyone), and new carts behind MQ101's aliases kept a new game
# from starting. Placed in their exterior cell's own persistent group, the carts are filed there from the start, and the
# intro hitches and seats them by itself. Horses (actors) and the markers need no such help.
CART_CELL, CART_CELL_XY, CART_BLOCK, CART_SUBBLOCK = 0x0000982B, (3, -20), (0, -1), (0, -3)
CARTS = (0x000B9DF3, 0x000BB970)
TAMRIEL, PERSISTENT_CELL = 0x0000003C, 0x00000D74
# The world and persistent-cell records come along as parents of the moved references; each official master overrides
# them, so they are taken from the last one present. Load this plugin before other plugins that override them (the
# performance merge): theirs then still win.
OFFICIAL = ["Skyrim.esm", "Update.esm", "Dawnguard.esm", "HearthFires.esm", "Dragonborn.esm"]

def build_pex():
    S = []
    def s(x):
        x = x.encode("cp1252")
        if x not in S: S.append(x)
        return S.index(x)
    I = lambda n: ("i", s(n)); INT = lambda v: ("int", v); F = lambda v: ("f", v); B = lambda v: ("b", int(v)); NONE = ("n",)
    def call(name, obj, dest, *args): return (23, [I(name), I(obj), I(dest), INT(len(args))] + list(args))
    def fn(ret, params, locals_, code): return {"ret": s(ret), "doc": s(""), "uflags": 0, "flags": 0,
        "params": [(s(a), s(b)) for a, b in params], "locals": [(s(a), s(b)) for a, b in locals_], "code": code}
    name = s(SCRIPT); parent = s("Quest"); empty = s("")
    # an existing save that gets this plugin starts the quest too: past the arrival (roll call), do nothing. Not stage 12:
    # on the H700 the cells load before the script engine starts this quest, so a new game can be past 12 already.
    guard = [call("GetStageDone", "::MQ101_var", "::temp0", INT(70)), (22, [I("::temp0"), INT(3)]), call("Stop", "self", "::nonevar"), (26, [NONE])]
    on_init = fn("None", [], [("::temp0", "Bool"), ("::nonevar", "None")],
                 guard + [call("RegisterForSingleUpdate", "self", "::nonevar", F(float(os.environ.get("SKIP_TEST_DELAY", 0.1)))), (26, [NONE])])
    # Alternate Start - Live Another Life (the user's own copy) works too: its "escaped Helgen" start sets MQ101 70 and
    # more (stop); its vanilla start sets MQ101 10 later, so the intro runs as usual and is skipped; its other starts
    # never run MQ101 (checked every 2 s instead of 0.1 s while MQ101 is not running).
    code = guard + [call("GetStageDone", "::MQ101_var", "::temp0", INT(START_AFTER)), (21, [I("::temp0"), INT(7)]),
            call("IsRunning", "::MQ101_var", "::temp0"), (22, [I("::temp0"), INT(3)]),
            call("RegisterForSingleUpdate", "self", "::nonevar", F(0.1)), (26, [NONE]),
            call("RegisterForSingleUpdate", "self", "::nonevar", F(2.0)), (26, [NONE])]
    for st in STAGES:
        code.append(call("SetStage", "::MQ101_var", "::temp0", INT(st)))
    code += [call("Stop", "self", "::nonevar"), (26, [NONE])]
    on_update = fn("None", [], [("::temp0", "Bool"), ("::nonevar", "None")], code)
    goto = fn("None", [("newState", "String")], [("::NoneVar", "None")],
              [call("onEndState", "self", "::NoneVar"), (13, [I("::state"), I("newState")]), call("onBeginState", "self", "::NoneVar")])
    get = fn("String", [], [], [(26, [I("::state")])])
    obj = {"name": name, "parent": parent, "doc": empty, "uflags": 0, "autostate": empty,
           "vars": [(s(f"::{p}_var"), s(t), 0, NONE) for p, _, t in REFS],
           "props": [{"name": s(p), "type": s(t), "doc": empty, "uflags": 0, "flags": 7, "auto": s(f"::{p}_var")} for p, _, t in REFS],
           "states": [(empty, [(s("OnInit"), on_init), (s("OnUpdate"), on_update), (s("GotoState"), goto), (s("GetState"), get)])]}
    s("hidden"); s("conditional")
    P = {"hdr": (0xFA57C0DE, 3, 2, 1, int(time.time())), "src": f"{SCRIPT}.psc".encode(), "user": b"fnv-handheld",
         "machine": b"skip_ride.py", "strings": S, "debug": None, "uflags": [(s("hidden"), 0), (s("conditional"), 1)], "objects": [obj]}
    return pexlib.write(P)

def build_esp(esms):
    import math, zlib, esplib
    sub = lambda t, v: t + struct.pack("<H", len(v)) + v
    ws = lambda x: struct.pack("<H", len(x)) + x.encode()
    raw = lambda r: zlib.decompress(r.data[4:]) if r.flags & 0x40000 else r.data
    pack = lambda r, data, flags: r.sig + struct.pack("<III", len(data), flags, r.fid) + r.tail + data
    want = {TAMRIEL, PERSISTENT_CELL, CART_CELL} | {f for _, g in GROUPS for f in g} | set(PACKAGES)
    R = {}
    for i, path in enumerate(esms):   # the official masters in load order: each record as the last one leaves it
        _, masters, tree = esplib.load(path)
        if (i == 0) != (not masters) or masters[:1] not in ([], ["Skyrim.esm"]): sys.exit(f"{path}: unexpected masters {masters}")
        def walk(k):
            for x in k:
                if isinstance(x, esplib.G): walk(x.kids)
                elif x.fid in want: R[x.fid] = x   # Skyrim.esm forms keep index 00 in every official master
        walk(tree)
    if set(R) != want: sys.exit(f"{esms[0]}: not Skyrim.esm as expected (missing {sorted(want - set(R))})")
    if struct.unpack_from("<ii", dict(esplib.subs(raw(R[CART_CELL])))[b"XCLC"]) != CART_CELL_XY: sys.exit("skip_ride: cart cell moved")
    def pose(f):
        d = dict(esplib.subs(raw(R[f])))[b"DATA"]; return list(struct.unpack("<6f", d))
    refs = b""; cellrefs = []
    for anchor, members in GROUPS:
        A, T = pose(anchor), PARK[anchor]; a, t = A[5], T[5]
        for f in members:
            P = pose(f); dx, dy = P[0] - A[0], P[1] - A[1]
            lf, lr = dx * math.sin(a) + dy * math.cos(a), dx * math.cos(a) - dy * math.sin(a)   # ahead of / right of the cart
            x = T[0] + lf * math.sin(t) + lr * math.cos(t); y = T[1] + lf * math.cos(t) - lr * math.sin(t)
            z = T[2] + P[2] - A[2]; rx, ry, yaw = P[3], P[4], (P[5] + t - a) % (2 * math.pi)
            if f in PARK: x, y, z, rx, ry, yaw = PARK[f]
            out = b""
            if f in CARTS:
                if (int(x // 4096), int(y // 4096)) != CART_CELL_XY: sys.exit("skip_ride: a cart outside its cell")
                for k, v in esplib.subs(raw(R[f])):
                    if k == b"XRGD" and os.environ.get("SKIP_TEST_NOXRGD"): continue
                    out += sub(k, struct.pack("<6f", x, y, z, rx, ry, yaw) if k == b"DATA" else v)
                cellrefs.append(pack(R[f], out, R[f].flags & ~0x40000)); continue
            for k, v in esplib.subs(raw(R[f])):
                out += sub(k, struct.pack("<6f", x, y, z, rx, ry, yaw) if k == b"DATA" else v)
            refs += pack(R[f], out, R[f].flags & ~0x40000)
    packs = b""
    for f, horse in sorted(PACKAGES.items()):
        out = b""
        for k, v in esplib.subs(raw(R[f])):
            if k == b"PTDA":
                if struct.unpack_from("<I", v)[0] != 0: sys.exit("skip_ride: unexpected package target")
                v = v[:4] + struct.pack("<I", PARKED_AT[horse]) + v[8:]
            out += sub(k, v)
        packs += pack(R[f], out, R[f].flags & ~0x40000)
    grp = lambda label, gt, body: b"GRUP" + struct.pack("<I", len(body) + 24) + label + struct.pack("<I", gt) + bytes(8) + body
    w, c = R[TAMRIEL], R[PERSISTENT_CELL]
    wd = b"".join(sub(k, v) for k, v in esplib.subs(raw(w)) if k != b"OFST")   # the cell offset table: not needed in a plugin
    world = pack(w, wd, w.flags & ~0x40000) + grp(struct.pack("<I", TAMRIEL), 1, pack(c, c.data, c.flags)
            + grp(struct.pack("<I", PERSISTENT_CELL), 6, grp(struct.pack("<I", PERSISTENT_CELL), 8, refs))
            + grp(struct.pack("<hh", CART_BLOCK[1], CART_BLOCK[0]), 4, grp(struct.pack("<hh", CART_SUBBLOCK[1], CART_SUBBLOCK[0]), 5,
                  pack(R[CART_CELL], R[CART_CELL].data, R[CART_CELL].flags)
                  + grp(struct.pack("<I", CART_CELL), 6, grp(struct.pack("<I", CART_CELL), 8, b"".join(cellrefs))))))
    count = 3 + sum(len(g) for _, g in GROUPS) + 7 + 1 + 1 + len(PACKAGES) + 1   # world, 2 cells, references, 7 groups, quest, packages, groups
    vm = struct.pack("<HHH", 5, 2, 1) + ws(SCRIPT) + b"\0" + struct.pack("<H", len(REFS))
    for p, form, _ in REFS: vm += ws(p) + struct.pack("<BB", 1, 1) + struct.pack("<HhI", 0, -1, form)
    fid = 0x01000800                                                # first new form of a plugin with one master
    body = sub(b"EDID", b"FNVSkipRide\0") + sub(b"VMAD", vm) + sub(b"DNAM", struct.pack("<HBBII", 0x0011, 0, 0, 0, 0)) \
        + sub(b"NEXT", b"") + sub(b"ANAM", struct.pack("<I", 0))
    quest = b"QUST" + struct.pack("<III", len(body), 0, fid) + struct.pack("<IHH", 0, 43, 0) + body
    hd = sub(b"HEDR", struct.pack("<fII", 1.7, count + 1, 0x801)) + sub(b"CNAM", b"skip_ride.py\0") \
        + sub(b"SNAM", b"Skips the intro cart ride: a new game starts at the arrival in Helgen (fnv-handheld, issue #4)\0") \
        + sub(b"MAST", b"Skyrim.esm\0") + sub(b"DATA", bytes(8))
    return b"TES4" + struct.pack("<III", len(hd), 0, 0) + struct.pack("<IHH", 0, 43, 0) + hd + grp(b"QUST", 0, quest) + grp(b"PACK", 0, packs) + grp(b"WRLD", 0, world)

if __name__ == "__main__":
    if len(sys.argv) != 3: sys.exit(__doc__)
    d = sys.argv[2]; os.makedirs(os.path.join(d, "Scripts"), exist_ok=True)
    esms = [os.path.join(sys.argv[1], m) for m in OFFICIAL if os.path.exists(os.path.join(sys.argv[1], m))]
    esp = build_esp(esms)
    open(os.path.join(d, "Skip_Intro_Ride.esp"), "wb").write(esp)
    open(os.path.join(d, "Scripts", SCRIPT + ".pex"), "wb").write(build_pex())
    print("wrote", os.path.join(d, "Skip_Intro_Ride.esp"), "and", os.path.join(d, "Scripts", SCRIPT + ".pex"))
