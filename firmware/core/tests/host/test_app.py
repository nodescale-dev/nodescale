# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Write a test application, past the decoder's 64 KB window, for the bundle tests.

    python3 host/test_app.py <apps dir>

The bundle tests need a bundle larger than LZMA's 64 KB dictionary, so the
decoder's window wraps, and must not depend on any one pack's application. This
writes "bulk": modules of plain functions with varied names and numbers, the
same bytes on every run.
"""

import json
import pathlib
import random
import sys

APP = "bulk"
MODULES = 28

out = pathlib.Path(sys.argv[1]) / APP
out.mkdir(parents=True, exist_ok=True)
rng = random.Random(1)
words = ["angle", "target", "limit", "heading", "level", "count", "rate", "drive", "sample", "report", "hold",
         "window", "offset", "gain", "trim", "pulse", "stall", "retry", "phase", "bias"]


def module(n):
    lines = ['"""Module %d of the bulk test application."""' % n, ""]
    for f in range(40):
        a, b, c = rng.sample(words, 3)
        k = rng.randrange(1, 10_000)
        lines += [
            "def %s_%s_%d_%d(%s, %s):" % (a, b, n, f, a, c),
            "    if %s > %d:" % (a, k),
            "        return %s * %d - %s // %d" % (c, rng.randrange(2, 99), a, rng.randrange(2, 99)),
            "    total = 0",
            "    for i in range(%d):" % rng.randrange(3, 30),
            "        total += (%s + i) %% %d" % (c, rng.randrange(7, 997)),
            "    return {%r: total, %r: %s, %r: %d}" % (b, a, a, c, k),
            "",
        ]
    return "\n".join(lines) + "\n"


names = ["mod_%02d" % n for n in range(MODULES)]
for n, name in enumerate(names):
    (out / (name + ".py")).write_text(module(n))
(out / "main.py").write_text("".join("import %s\n" % name for name in names))
(out / "app.json").write_text(json.dumps({"name": APP, "version": "0.0.0", "api": 18, "networks": ["wisun"]}) + "\n")
