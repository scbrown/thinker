#!/usr/bin/env python3
"""Keep the harness reseed command on the game thread and reset every RNG."""

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
text = (ROOT / "src/neural.cpp").read_text()
start = text.index('    // Harness-only: reset all game RNG streams')
end = text.index('    if (strcmp(line, "game-state") == 0)', start)
body = text[start:end]
failures = []
# The streams to reset are derived from the places the game itself seeds them, so a stream
# seeded there but missing here (game_reseed was once) fails this check.
SEEDERS = re.compile(r"\b(game_srand|game_reseed|random_reseed|map_rand\.reseed)\(")
random_src = (ROOT / "src/random.cpp").read_text()
setup = random_src[random_src.index("void setup_random()"):]
setup = setup[: setup.index("}")]
game_src = (ROOT / "src/game.cpp").read_text()
init_seed = game_src[game_src.index("size_t seed = na_new_game_requested()"):]
init_seed = init_seed[: init_seed.index("debug(")]
streams = set(SEEDERS.findall(setup)) | set(SEEDERS.findall(init_seed))
if not {"game_srand", "game_reseed", "random_reseed", "map_rand.reseed"} <= streams:
    failures.append(f"could not find the game's own seeding sites (found {sorted(streams)})")
calls = {
    "game_srand": "game_srand(seed);",
    "game_reseed": "game_reseed(seed);",
    "random_reseed": "random_reseed(seed);",
    "map_rand.reseed": "map_rand.reseed(seed ^ 0xffff);",
}
for stream in sorted(streams):
    if stream not in calls:
        failures.append(f"the game seeds {stream}, which reseed does not reset")
for call in (calls[s] for s in sorted(streams) if s in calls):
    if body.count(call) != 1:
        failures.append(f"expected exactly one {call}")
    elif body.index(call) < body.index("if (!valid)"):
        failures.append(f"{call} must follow validation")
for required in (
    'strcmp(line, "reseed") == 0',
    'strncmp(line, "reseed ", 7) == 0',
    "bool valid = *digits != '\\0'",
    "*p < '0' || *p > '9'",
    "seed > (UINT32_MAX - digit) / 10",
    'na_cmd_result("reseed", "usage: reseed <uint32 decimal 0..4294967295>", false)',
    '"reseed=%u", seed',
    'na_cmd_result("reseed", detail, true)',
):
    if required not in body:
        failures.append(f"missing validation or result: {required}")
if not text.index("void na_command_tick(") < start:
    failures.append("reseed must remain in the game-thread command handler")
if re.search(r'\*(?:CurrentTurn|GameState|GameHalted|MapRandomSeed)\s*=', body):
    failures.append("reseed must not mutate game state beyond the RNG")
if 'python3 "$here/check_reseed.py"' not in (ROOT / "tests/run-na-tests.sh").read_text():
    failures.append("reseed check is missing from the test runner")
if failures:
    print("reseed check FAILED:\n  " + "\n  ".join(failures), file=sys.stderr)
    sys.exit(1)
print("reseed validates uint32 decimal input and resets every game-seeded RNG stream")
