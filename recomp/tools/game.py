"""Which game the tools work on: FNV_GAME=fnv (default, FalloutNV.exe 1.4.0.525), fo3 (Fallout3.exe, the Steam GOTY
build of 2021, Visual Studio 2019) or tes5 (TESV.exe, Skyrim 2011 edition, final patch of 2013, Visual Studio 2008,
after Steamless; a feasibility test). Each game has its own output and cache folders and its own hook lists, so the two
never mix; New Vegas keeps the original paths."""
import os
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GAME = os.environ.get('FNV_GAME', 'fnv')
if GAME not in ('fnv', 'fo3', 'tes5'):
    raise SystemExit('FNV_GAME must be fnv, fo3 or tes5, not %r' % GAME)
FNV = GAME == 'fnv'
FO3 = GAME == 'fo3'
TES5 = GAME == 'tes5'
OUT = ROOT / ('out/recomp' if FNV else 'out/recomp_' + GAME)        # lifted shards, import table, report
CACHE = ROOT / ('out/cache' if FNV else 'out/cache_' + GAME)          # recomp.py's lift cache
HOOKS = GAME + '_hooks.txt'                                           # port/recomp/<game>_hooks.txt
UNALIGNED = GAME + '_unaligned_fp.txt'
