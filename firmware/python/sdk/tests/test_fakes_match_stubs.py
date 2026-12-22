# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The laptop fakes offer nothing the node lacks: each fake's names are in the API stubs.

    python3 -m pytest -q firmware/python/sdk/tests/test_fakes_match_stubs.py

``nodescale_sdk/fakes/`` stands in for the core's modules when ``nodescale app test`` runs an
application on a laptop. A name a fake has and the node does not would let an application pass
its tests and fail on the node, so every public name of a fake (a module's functions, classes
and constants, a class's methods and constants) must be in ``firmware/python/stubs/``, and each
function must take the parameters the stub declares. The reverse is not required: a fake may
leave out what it cannot imitate, and the application meets an ``AttributeError`` on the laptop
instead of on the node. The board fake must equal the core's frozen ``board`` module.

Two fakes have no stub, on purpose: ``asyncio`` is MicroPython's own module (CPython's, with
MicroPython's additions), and ``micropython`` gives only ``const``.
"""

import ast
import os

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
SDK = os.path.dirname(HERE)
PYDIR = os.path.dirname(SDK)
STUBS = os.path.join(PYDIR, "stubs")
FAKES = os.path.join(SDK, "src", "nodescale_sdk", "fakes")
FROZEN_BOARD = os.path.join(PYDIR, "..", "..", "ports", "wp2", "wp2_fg25_app", "board.py")
NO_STUB = {"asyncio.py", "micropython.py", "__init__.py"}


def fake_files():
    for root, _, names in os.walk(FAKES):
        for name in sorted(names):
            rel = os.path.relpath(os.path.join(root, name), FAKES)
            if name.endswith(".py") and rel not in NO_STUB:
                yield rel


def public(name):
    return not name.startswith("_")


def signature(fn):
    a = fn.args
    shape = [("pos", p.arg) for p in a.posonlyargs] + [("arg", p.arg) for p in a.args]
    if shape and shape[0][1] in ("self", "cls"):
        shape = shape[1:]
    shape += [("*", a.vararg.arg)] if a.vararg else []
    shape += [("kw", p.arg) for p in a.kwonlyargs]
    shape += [("**", a.kwarg.arg)] if a.kwarg else []
    return shape


def members(body):
    """name -> ('def', signature) | ('class', members) | ('const', None), public names only."""
    out = {}
    for node in body:
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)) and public(node.name):
            out[node.name] = ("def", signature(node))
        elif isinstance(node, ast.ClassDef) and public(node.name):
            out[node.name] = ("class", members(node.body))
        elif isinstance(node, ast.AnnAssign) and isinstance(node.target, ast.Name) and public(node.target.id):
            out[node.target.id] = ("const", None)
        elif isinstance(node, ast.Assign):
            for t in node.targets:
                if isinstance(t, ast.Name) and public(t.id):
                    out[t.id] = ("const", None)
    return out


def parse(path):
    with open(path, encoding="utf-8") as f:
        return ast.parse(f.read(), path)


def stub_of(rel):
    path = os.path.join(STUBS, rel[:-3] + ".pyi")
    if rel.endswith("__init__.py"):
        path = os.path.join(STUBS, os.path.dirname(rel), "__init__.pyi")
    return path


def mismatches(fake, stub, where):
    found = []
    for name, (kind, detail) in fake.items():
        if name not in stub:
            found.append("%s.%s is not in the stubs" % (where, name))
            continue
        skind, sdetail = stub[name]
        if kind == "const" and skind == "def" or kind != "const" and kind != skind:
            found.append("%s.%s is a %s in the fake, a %s in the stubs" % (where, name, kind, skind))
        elif kind == "def" and detail != sdetail:
            found.append("%s.%s%s differs from the stubs' %s" % (where, name, detail, sdetail))
        elif kind == "class":
            found += mismatches(detail, sdetail, "%s.%s" % (where, name))
    return found


@pytest.mark.parametrize("rel", list(fake_files()))
def test_a_fake_names_only_what_the_stubs_have(rel):
    stub_path = stub_of(rel)
    assert os.path.exists(stub_path), "%s has no stub (%s); fake only modules the node has" % (rel, stub_path)
    fake = members(parse(os.path.join(FAKES, rel)).body)
    stub = members(parse(stub_path).body)
    assert mismatches(fake, stub, rel[:-3].replace(os.sep, ".")) == []


def test_a_planted_extra_name_is_caught():
    fake = members(ast.parse("def ready():\n    pass\ndef shutdown():\n    pass\n").body)
    stub = members(parse(os.path.join(STUBS, "nodescale", "sys.pyi")).body)
    assert mismatches(fake, stub, "nodescale.sys") == ["nodescale.sys.shutdown is not in the stubs"]


def test_a_changed_signature_is_caught():
    fake = members(ast.parse("def log(level, text):\n    pass\n").body)
    stub = members(parse(os.path.join(STUBS, "nodescale", "sys.pyi")).body)
    assert len(mismatches(fake, stub, "nodescale.sys")) == 1


def test_the_board_fake_is_the_frozen_board_module():
    def values(path):
        return {t.id: ast.literal_eval(n.value) for n in parse(path).body if isinstance(n, ast.Assign)
                for t in n.targets if isinstance(t, ast.Name) and public(t.id)}

    assert values(os.path.join(FAKES, "board.py")) == values(FROZEN_BOARD)
