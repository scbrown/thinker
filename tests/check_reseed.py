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
for call in (
    "game_srand(seed);",
    "random_reseed(seed);",
    "map_rand.reseed(seed ^ 0xffff);",
):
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
print("reseed validates uint32 decimal input and resets all three game-thread RNGs")
