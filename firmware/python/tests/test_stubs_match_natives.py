# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The API stubs name exactly what the core provides.

    python3 -m pytest -q firmware/python/tests/test_stubs_match_natives.py

firmware/python/stubs/ (the .pyi files the API reference is generated from,
firmware/python/tools/build_api_docs.py, with the nodescale_features example in
firmware/python/docs/api/features/) is written by hand from the core's source. This test reads the source's name tables and fails on a name that is in
one and not the other:

- the natives: the MP_ROM_QSTR keys of each module's globals table and each
  class's locals table, in firmware/node/mp/ and, for the stock classes
  this port configures, firmware/micropython/extmod/. An entry under `#if` counts
  only when the port's configuration enables it: the macros come from
  mp/mpconfigport.h, then the defaults in py/mpconfig.h and extmod/modmachine.h
  (an undefined macro is 0, as in C);
- the frozen board module (the WP2's, ports/wp2/wp2_fg25_app/board.py);
- the generated nodescale_features.envsns module, names and values.

Dependency-free: the standard library and pytest.
"""

import ast
import os
import re

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
PYDIR = os.path.dirname(HERE)
FIRMWARE = os.path.dirname(PYDIR)
STUBS = os.path.join(PYDIR, "stubs")
# The documented example of a generated module; not in STUBS, so that an editor
# given STUBS still finds the generated nodescale_features modules in gen/.
FEATURE_STUBS = os.path.join(PYDIR, "docs", "api", "features")
PORT = os.path.join(FIRMWARE, "node", "mp")
MPY = os.path.join(FIRMWARE, "micropython")
GEN = os.path.join(PYDIR, "gen", "nodescale_features")

# ------------------------------------------------------------ the C side

_DEFINE = re.compile(r"^\s*#\s*define\s+(\w+)(?!\()\s*(.*?)\s*(?://.*)?$")
_ENTRY = re.compile(r"MP_ROM_QSTR\(MP_QSTR_(\w+)\)\s*,")


def _strip_comments(text):
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


class Config:
    """The port's preprocessor macros, as far as the name tables need them."""

    def __init__(self):
        self.macros = {}
        self._read(os.path.join(PORT, "mpconfigport.h"), defaults_only=False)
        for header in (os.path.join(MPY, "py", "mpconfig.h"), os.path.join(MPY, "extmod", "modmachine.h")):
            self._read(header, defaults_only=True)

    def _read(self, path, defaults_only):
        # A backslash-newline joins lines before anything else, as in C.
        text = _strip_comments(open(path, encoding="utf-8").read()).replace("\\\n", " ")
        lines = text.splitlines()
        guard = None   # the macro an #ifndef on the line before named
        for line in lines:
            if not line.strip():
                continue
            m = re.match(r"^\s*#\s*ifndef\s+(\w+)", line)
            if m:
                guard = m.group(1)
                continue
            m = _DEFINE.match(line)
            # A header's default is the #define right under its own #ifndef;
            # the port's are all definitions. The level macros
            # (MICROPY_CONFIG_ROM_LEVEL_*) are unconditional.
            if m and (not defaults_only or guard == m.group(1)
                      or m.group(1).startswith("MICROPY_CONFIG_ROM_LEVEL")):
                self.macros.setdefault(m.group(1), m.group(2))
            guard = None

    def value(self, expr, depth=0):
        """Evaluate a #if expression to an int."""
        if depth > 20:
            raise ValueError("macro recursion in %r" % expr)
        expr = re.sub(r"defined\s*\(\s*(\w+)\s*\)", lambda m: " 1 " if m.group(1) in self.macros else " 0 ", expr)
        expr = re.sub(r"defined\s+(\w+)", lambda m: " 1 " if m.group(1) in self.macros else " 0 ", expr)

        def ident(m):
            word = m.group(0)
            if word in self.macros:
                raw = self.macros[word]
                if raw.startswith('"') or raw == "":
                    return " 1 "
                return " (%d) " % self.value(raw, depth + 1)
            return " 0 "

        expr = re.sub(r"\b[A-Za-z_]\w*\b", ident, expr)
        expr = re.sub(r"(\d+)[uUlL]+\b", r"\1", expr)
        expr = expr.replace("&&", " and ").replace("||", " or ")
        expr = re.sub(r"!(?!=)", " not ", expr)
        return int(eval(expr, {"__builtins__": {}}, {}))

    def defined(self, name):
        return name in self.macros


_CONFIG = None


def config():
    global _CONFIG
    if _CONFIG is None:
        _CONFIG = Config()
    return _CONFIG


def c_table(path, table):
    """The names in the C table @p table of @p path, as this port builds it."""
    text = _strip_comments(open(path, encoding="utf-8").read())
    m = re.search(r"\b%s\s*\[\s*\]\s*=\s*\{(.*?)\n\};" % re.escape(table), text, re.S)
    assert m, "no table %s in %s" % (table, path)
    cfg = config()
    names = []
    stack = []   # (this branch taken, a branch of this #if already taken)

    def active():
        return all(taken for taken, _ in stack)

    for line in m.group(1).splitlines():
        d = re.match(r"^\s*#\s*(\w+)\s*(.*)$", line)
        if d:
            kind, rest = d.group(1), d.group(2).strip()
            if kind == "if":
                taken = bool(cfg.value(rest))
                stack.append((taken, taken))
            elif kind in ("ifdef", "ifndef"):
                taken = cfg.defined(rest) == (kind == "ifdef")
                stack.append((taken, taken))
            elif kind == "elif":
                _, done = stack.pop()
                taken = not done and bool(cfg.value(rest))
                stack.append((taken, done or taken))
            elif kind == "else":
                _, done = stack.pop()
                stack.append((not done, True))
            elif kind == "endif":
                stack.pop()
            continue
        if not active():
            continue
        found = _ENTRY.findall(line)
        if not found:
            # A bare macro that expands to entries (MICROPY_PY_MACHINE_EXTRA_GLOBALS),
            # or to nothing (MICROPY_PY_MACHINE_UART_CLASS_CONSTANTS).
            word = line.strip().rstrip(",")
            if re.fullmatch(r"[A-Z_][A-Z0-9_]*", word or "-"):
                found = _ENTRY.findall(cfg.macros.get(word, "") + ",")
                if not found:
                    # Defined to nothing by the port's own file: look there too.
                    found = _ENTRY.findall(_port_macro(word) + ",")
        names.extend(found)
    return set(names) - {"__name__"}


def _port_macro(name):
    for fname in sorted(os.listdir(PORT)):
        if fname.endswith(".c"):
            for line in open(os.path.join(PORT, fname), encoding="utf-8"):
                m = _DEFINE.match(line)
                if m and m.group(1) == name:
                    return m.group(2)
    return ""

# ------------------------------------------------------------ the stub side


def _module_ast(path):
    return ast.parse(open(path, encoding="utf-8").read(), path)


def _names(body):
    out = set()
    for node in body:
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)):
            out.add(node.name)
        elif isinstance(node, ast.AnnAssign) and isinstance(node.target, ast.Name):
            out.add(node.target.id)
        elif isinstance(node, ast.Assign):
            out.update(t.id for t in node.targets if isinstance(t, ast.Name))
    return out


def stub_path(module):
    parts = module.split(".")
    root = FEATURE_STUBS if parts[0] == "nodescale_features" else STUBS
    pkg = os.path.join(root, *parts, "__init__.pyi")
    return pkg if os.path.exists(pkg) else os.path.join(root, *parts) + ".pyi"


def stub_module_names(module):
    """Public names a stub module defines, with a package's submodules."""
    path = stub_path(module)
    names = {n for n in _names(_module_ast(path).body) if not n.startswith("__")}
    if path.endswith("__init__.pyi"):
        pkg = os.path.dirname(path)
        names |= {f[:-4] for f in os.listdir(pkg) if f.endswith(".pyi") and f != "__init__.pyi"}
        names |= {f for f in os.listdir(pkg) if os.path.exists(os.path.join(pkg, f, "__init__.pyi"))}
    return names


def stub_class_names(module, cls, c_names):
    """A stub class's member names: its own, less dunders the C table lacks."""
    for node in _module_ast(stub_path(module)).body:
        if isinstance(node, ast.ClassDef) and node.name == cls:
            names = _names(node.body)
            return {n for n in names if not (n.startswith("__") and n.endswith("__")) or n in c_names}
    raise AssertionError("%s has no class %s" % (stub_path(module), cls))

# ------------------------------------------------------------- the cases


MODNODESCALE = os.path.join(PORT, "modnodescale.c")
EXT = os.path.join(MPY, "extmod")

# (module, C file, globals table, names the stub leaves out on purpose,
#  names only the stub has: types a function returns, for editors)
MODULES = [
    ("nodescale", MODNODESCALE, "nodescale_globals_table", {"_bundle", "_fetch"}, set()),
    ("nodescale.sys", MODNODESCALE, "sys_globals_table", set(), set()),
    ("nodescale.led", MODNODESCALE, "led_globals_table", set(), set()),
    ("nodescale.cli", MODNODESCALE, "cli_globals_table", set(), set()),
    ("nodescale.dm", os.path.join(PORT, "modnodescale_dm.c"), "dm_globals_table", set(), {"Batch"}),
    ("nodescale.ble", os.path.join(PORT, "modnodescale_ble.c"), "ble_globals_table", set(), set()),
    ("nodescale.nv", os.path.join(PORT, "modnodescale_nv.c"), "nv_globals_table", set(), set()),
    ("nodescale.net", os.path.join(PORT, "modnodescale_net.c"), "net_globals_table", set(), set()),
    ("nodescale.safe", os.path.join(PORT, "modnodescale_safe.c"), "safe_globals_table", set(), set()),
    ("machine", os.path.join(EXT, "modmachine.c"), "machine_module_globals_table", set(), set()),
    ("time", os.path.join(EXT, "modtime.c"), "mp_module_time_globals_table", set(), set()),
    ("_onewire", os.path.join(EXT, "modonewire.c"), "onewire_module_globals_table", set(), set()),
]

# (module, stub class, C file, locals table). SoftI2C shares I2C's table.
CLASSES = [
    ("nodescale.dm", "Batch", os.path.join(PORT, "modnodescale_dm.c"), "batch_locals_table"),
    ("machine", "Pin", os.path.join(PORT, "machine_pin.c"), "machine_pin_locals_dict_table"),
    ("machine", "I2C", os.path.join(EXT, "machine_i2c.c"), "machine_i2c_locals_dict_table"),
    ("machine", "SPI", os.path.join(EXT, "machine_spi.c"), "machine_spi_locals_dict_table"),
    ("machine", "UART", os.path.join(EXT, "machine_uart.c"), "machine_uart_locals_dict_table"),
    ("machine", "ADC", os.path.join(EXT, "machine_adc.c"), "machine_adc_locals_dict_table"),
    ("machine", "PWM", os.path.join(EXT, "machine_pwm.c"), "machine_pwm_locals_dict_table"),
    ("machine", "Counter", os.path.join(PORT, "machine_counter.c"), "machine_counter_locals_dict_table"),
    ("nodescale.safe", "Output", os.path.join(PORT, "modnodescale_safe.c"), "output_locals_table"),
    ("nodescale.safe", "Keepalive", os.path.join(PORT, "modnodescale_safe.c"), "ka_locals_table"),
]

# Methods a port class adds beside extmod's shared table, through its attr()
# (a native type looks in one locals dict only): (module, class) -> tables.
PORT_EXTRAS = {
    ("machine", "I2C"): [(os.path.join(PORT, "machine_i2c.c"), "machine_i2c_port_locals_table")],
}


def _report(what, c_names, stub_names, source):
    only_c = sorted(c_names - stub_names)
    only_stub = sorted(stub_names - c_names)
    lines = []
    if only_c:
        lines.append("%s: in %s but not in the stub: %s" % (what, source, ", ".join(only_c)))
    if only_stub:
        lines.append("%s: in the stub but not in %s: %s" % (what, source, ", ".join(only_stub)))
    if lines:
        lines.append("Edit firmware/python/stubs/ to match the core, then run "
                     "python3 firmware/python/tools/build_api_docs.py")
    return "\n".join(lines)


@pytest.mark.parametrize("module,path,table,omitted,stub_only", MODULES, ids=[m[0] for m in MODULES])
def test_module_names_match(module, path, table, omitted, stub_only):
    c_names = c_table(path, table) - omitted
    stub_names = stub_module_names(module) - stub_only
    problem = _report(module, c_names, stub_names, os.path.relpath(path, FIRMWARE) + " " + table)
    assert not problem, problem


@pytest.mark.parametrize("module,cls,path,table", CLASSES, ids=["%s.%s" % (c[0], c[1]) for c in CLASSES])
def test_class_names_match(module, cls, path, table):
    c_names = c_table(path, table)
    for extra_path, extra_table in PORT_EXTRAS.get((module, cls), []):
        c_names |= c_table(extra_path, extra_table)
    stub_names = stub_class_names(module, cls, c_names)
    problem = _report("%s.%s" % (module, cls), c_names, stub_names,
                      os.path.relpath(path, FIRMWARE) + " " + table)
    assert not problem, problem


def test_softi2c_is_documented_as_i2c():
    """SoftI2C's methods are I2C's (one locals table): the stub derives from I2C."""
    for node in _module_ast(stub_path("machine")).body:
        if isinstance(node, ast.ClassDef) and node.name == "SoftI2C":
            assert [b.id for b in node.bases if isinstance(b, ast.Name)] == ["I2C"]
            return
    raise AssertionError("machine.pyi has no SoftI2C")


def _py_constants(path):
    """NAME -> value for a Python module's top-level `NAME = <literal>` or `const(<literal>)`."""
    out = {}
    for node in _module_ast(path).body:
        target = value = None
        if isinstance(node, ast.Assign) and len(node.targets) == 1 and isinstance(node.targets[0], ast.Name):
            target, value = node.targets[0].id, node.value
        elif isinstance(node, ast.AnnAssign) and isinstance(node.target, ast.Name):
            target, value = node.target.id, node.value
        if target is None:
            continue
        if isinstance(value, ast.Call) and getattr(value.func, "id", None) == "const":
            value = value.args[0]
        out[target] = value.value if isinstance(value, ast.Constant) else None
    return out


@pytest.mark.parametrize("module,source", [
    ("board", os.path.join(FIRMWARE, "..", "ports", "wp2", "wp2_fg25_app", "board.py")),
    ("nodescale_features.envsns", os.path.join(GEN, "envsns.py")),
])
def test_python_module_matches(module, source):
    real = _py_constants(source)
    stub = _py_constants(stub_path(module))
    problem = _report(module, set(real), set(stub), os.path.relpath(source, FIRMWARE))
    assert not problem, problem
    # A value the stub states must be the module's (SCHEMA is left out of the stub).
    wrong = sorted("%s: stub %r, module %r" % (k, stub[k], real[k])
                   for k in stub if stub[k] is not None and stub[k] != real[k])
    assert not wrong, "%s: values differ from %s:\n  %s" % (module, source, "\n  ".join(wrong))


def test_machine_configuration_is_what_the_stub_says():
    """A few names the port's configuration decides, checked directly, so a
    mistake in the #if evaluation above shows here first."""
    names = c_table(os.path.join(EXT, "modmachine.c"), "machine_module_globals_table")
    for present in ("Pin", "I2C", "SoftI2C", "SPI", "UART", "ADC", "PWM", "Counter", "time_pulse_us", "idle",
                    "soft_reset"):
        assert present in names, present
    for absent in ("Timer", "WDT", "RTC", "reset", "reset_cause", "bootloader", "freq", "unique_id",
                   "lightsleep", "deepsleep", "mem8", "mem32", "SoftSPI", "Signal", "disable_irq"):
        assert absent not in names, absent


# ------------------------------------------------------------ API_VERSION


def test_api_version_matches_the_core():
    """The stubs give the core's NODESCALE_API_VERSION and say what each version added.

    The name check above cannot see a new version: a version that only changes
    what a call does adds no name. So the version the core reports, the number
    the stub states and the last row of its table must agree, or the API
    reference tells application authors the wrong floor for their ``api``.
    """
    with open(os.path.join(PORT, "modnodescale.h")) as f:
        m = re.search(r"^#define NODESCALE_API_VERSION (\d+)$", f.read(), re.M)
    assert m, "no NODESCALE_API_VERSION in mp/modnodescale.h"
    core = int(m.group(1))
    with open(stub_path("nodescale")) as f:
        stub = f.read()
    stated = re.search(r"This core's is \*\*(\d+)\*\*", stub)
    assert stated and int(stated.group(1)) == core, (
        "stubs/nodescale/__init__.pyi states API_VERSION %s; mp/modnodescale.h has %d"
        % (stated and stated.group(1), core))
    rows = [int(n) for n in re.findall(r"^(\d+) {2,}\S", stub, re.M)]
    assert rows == list(range(1, core + 1)), (
        "the API_VERSION table in stubs/nodescale/__init__.pyi lists %s; expected 1 to %d" % (rows, core))
