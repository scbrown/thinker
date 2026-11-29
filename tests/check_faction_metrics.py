#!/usr/bin/env python3
"""The live faction sampler shares world-view metrics and cannot change game state."""

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
text = (ROOT / 'src/neural.cpp').read_text()


def function(name):
    start = text.index(f'static void {name}(')
    return text[start:text.index('\n}\n', start)]


shared = function('na_write_faction_metrics')
world = function('na_write_metrics')
start = text.index('    if (strncmp(line, "faction-metrics", 15) == 0) {')
command = text[start:text.index('\n    if (strcmp(line, "build-stats")', start)]
failures = []


def check(condition, message):
    if not condition:
        failures.append(message)


check('na_write_faction_metrics(w, faction_id, false)' in world,
      'world views must call the shared writer in JSON mode')
check('na_write_faction_metrics(&detail, faction_id, true)' in command,
      'command must call the shared writer in pair mode')
check('"faction=%d", faction_id' in command, 'detail must start with faction ID')
check('na_accumulating_faction' in shared and 'if (totals_ready)' in shared,
      'shared writer must preserve the accumulation guard')
guarded = shared[shared.index('if (totals_ready)'):shared.index('base_count=%d')]
for name in ('energy_income', 'labs_output'):
    check(f'{name}=%d' in guarded, f'{name} must be omitted while accumulating')
metrics = re.findall(r'pairs \? " (\w+)=%d" : "(?:,)?\\"(\w+)\\":%d"', shared)
check(len(metrics) == 9 and all(a == b for a, b in metrics),
      'every faction metric must share its JSON and pair names/values')
check('base_id' not in shared, 'base metrics must stay outside faction metrics')
for token in ("*arg >= '0' && *arg <= '7'", "*arg != '\\0'", 'is_alive(faction_id)',
              '"usage: faction-metrics <0..7>"', '"faction is dead"',
              '!detail.failed', 'na_buf_free(&detail)'):
    check(token in command, f'command missing validation/result property: {token}')
# Keep the read path small: an added engine mutator or operator gate fails closed.
allowed_command = {'if', 'while', 'strncmp', 'is_alive', 'na_cmd_result', 'na_buf_init',
                   'na_buf_printf', 'na_write_faction_metrics', 'na_buf_free'}
allowed_shared = {'if', 'for', 'na_buf_printf', 'whose_territory', 'at_war', 'has_treaty'}
for body, allowed in ((command, allowed_command), (shared, allowed_shared)):
    code = re.sub(r'/\*.*?\*/|//[^\n]*', '', body, flags=re.S)
    code = re.sub(r'"(?:\\.|[^"\\])*"', '""', code)
    calls = set(re.findall(r'\b(\w+)\s*\(', code))
    calls.discard('na_write_faction_metrics')
    check(not calls - allowed, f'unreviewed call on read path: {calls - allowed}')
    check(not re.search(r'(?:Factions|Bases|Vehs)\s*\[[^]]+\]\s*\.\s*\w+\s*=(?!=)', code),
          'read path writes engine state')
check('na_operator_gate' not in command, 'read command must not require operator gate')
if failures:
    print('\n'.join(failures), file=sys.stderr)
    sys.exit(1)
print('faction-metrics is read-only and shares guarded faction metrics with world views')
