#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# The memory budget and the default split exist in three places that cannot include each other: inneros.h (what the manager accepts), index.html (the create
# slider's start) and app.js (the budget the slider spends).  They must agree, and the default must be a split memory_valid() accepts.
import re
import sys
from pathlib import Path

root = Path(__file__).resolve().parents[2]
header = (root / 'manager/src/inneros.h').read_text()
html = (root / 'manager/web/index.html').read_text()
js = (root / 'manager/web/app.js').read_text()

budget = int(re.search(r'#define MEMORY_BUDGET_MIB (\d+)', header).group(1))
default_ram = int(re.search(r'#define MEMORY_DEFAULT_RAM_GIB (\d+)', header).group(1))
assert int(re.search(r'const memoryBudgetMiB = (\d+);', js).group(1)) == budget, 'app.js budget differs from inneros.h'
create = re.search(r'<input id="create-memory"[^>]*>', html).group(0)
assert int(re.search(r'value="(\d+)"', create).group(1)) == default_ram, 'index.html create slider default differs from inneros.h'
# the create form's first display is computed from the slider, not from a constant that could drift
assert "displayMemory($('create'), Math.min(8192, memoryBudgetMiB - $('create').elements.memory_split.valueAsNumber * 1024))" in js
vram = min(8192, budget - default_ram * 1024)
assert 256 <= vram <= 8192 and vram % 2 == 0, vram
print(f'memory defaults: {default_ram} GiB system RAM, {vram} MiB video RAM, budget {budget} MiB')
sys.exit(0)
