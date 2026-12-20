# Super Mario 3D All-Stars, program 2 (Super Mario Sunshine, 010049900F546002): the rewriter's code for this game's own builds.
# FRAME_STEP as described in dm/tools/patch_nso.py ("Frame step in whole vsyncs"). The build-keyed cuts are data rows in patches.tsv.

FRAME_STEP = {}

BINDING = [
  {'what': 'Hagi coroutine stack region 1 GB -> 64 MB', 'now': 'build', 'goal': 'game', 'purpose': 'memory',
   'why': "a size inside Hagi's own code: nothing the host sees tells a 1 GB reservation it can shrink from one it cannot", 'checked': 'the final build 1.1.4 (the only build the profile packs)',
   'kept': '1.1.4 is the last update; a match over Hagi would serve no other build of this game'},
]