# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Fake of ``nodescale.cli``: commands on the node's console. ``Node.cli(line)`` runs one.

``run()`` checks a line as the node does (``firmware/node/cli.c``'s ``vm_check()``), in its
order, and answers with the reply ``Node.core_commands`` gives the command. Names match in any
case. A command the application registers is a Python command, whatever its name. The core's
commands are every one ``shared/mesh_commands.py`` classes, across boards and meshes, so one a
given node lacks is refused here where the node calls it unknown; one the test gave no reply
raises ``ValueError``, as an unknown command does. On a ``Node(secure=True)`` it refuses what a
secure node refuses: a core command's line the mesh may not run (``OSError(EPERM)``), and a
line too long or holding a NUL (``ValueError``). On a dev node a command runs on the line up to
a NUL or its first 527 bytes. Inside ``dm.batch()`` it raises ``RuntimeError``. Its errors
carry the node's text; ``register()``'s say more than the node's do.

``register()`` refuses a name the test gave a reply for in ``Node.core_commands``, and no other core
name. A node refuses every core command it has, and which it has differs by board: one with ``env``
refuses an application's ``env``, one without takes it. Give the names of the board under test a
reply there to have them refused.
"""

import errno as _errno

from nodescale_sdk._abi import CLI_COMMANDS as _COMMANDS
from nodescale_sdk._abi import CLI_LINE_MAX as _LINE_MAX
from nodescale_sdk._abi import CLI_MAX_ARGS as _MAX_ARGS
from nodescale_sdk._abi import MESH_READ as _MESH_READ

#: The node this copy belongs to: the loader sets it once the module has run.
_node = None

_MAX_COMMANDS = 8


def register(name, handler, help="", /):  # noqa: A002
    if not callable(handler):
        raise TypeError("the handler must be callable")
    if not isinstance(name, str) or not 1 <= len(name) <= 15 or " " in name:
        raise ValueError("a command's name is 1 to 15 characters")
    if _named(_node.commands, name) is not None or _named(_node.core_commands, name) is not None:
        raise ValueError("%s is taken" % name)
    if len(_node.commands) >= _MAX_COMMANDS:
        raise ValueError("8 commands are already registered")
    _node.commands[name] = (handler, str(help)[:47])


def _words(line):
    """The words as the node splits them: on spaces and tabs only."""
    return [w for w in line.replace("\t", " ").split(" ") if w]


def _py_statement(line):
    """Whether ``line`` is ``py <statement>`` (``py`` in any case), which waits for the VM."""
    s = line.lstrip(" \t")
    return s[:2].lower() == "py" and s[2:3] in (" ", "\t") and s[2:].strip(" \t") != ""


def _named(table, name):
    """``name``'s entry in ``table``, its key matched in any case, or None."""
    key = name.lower()
    for k, v in table.items():
        if k.lower() == key:
            return v
    return None


def _mesh_allowed(line):
    words = _words(line)
    for pattern in _MESH_READ:
        want = pattern.split(" ")
        if len(want) == len(words) and all(w == "*" or w == g for w, g in zip(want, words)):
            return True
    return False


def run(line, /):
    if not isinstance(line, (str, bytes)):
        raise TypeError("can't convert '%s' object to str implicitly" % type(line).__name__)
    if _node.batch_depth > 0:
        raise RuntimeError("not inside dm.batch()")
    raw = line if isinstance(line, bytes) else line.encode()
    if _node.secure:
        if b"\0" in raw:
            raise ValueError("a NUL in the line")
        if len(raw) >= _LINE_MAX:
            raise ValueError("line too long")
    # The node compares bytes: latin-1 keeps every byte as one character, so a byte that is
    # not UTF-8 stays in its word, as it does in C.
    cstring = raw.split(b"\0", 1)[0]                     # the node's C string
    whole = cstring.decode("latin-1")
    line = cstring[: _LINE_MAX - 1].decode("latin-1")    # what it splits and runs
    words = _words(line)
    if len(words) > _MAX_ARGS:
        raise ValueError("too many arguments")
    if not words:
        raise ValueError("empty command")
    name = words[0]
    if _py_statement(whole):
        raise ValueError("a Python command: call it directly")
    if _named(_node.commands, name) is not None:
        # The node registers a Python command only under a name no C command holds.
        raise ValueError("a Python command: call it directly")
    core = name.lower() in _COMMANDS or _named(_node.core_commands, name) is not None
    if _node.secure and core and not _mesh_allowed(line):
        raise OSError(_errno.EPERM, "EPERM")   # printed as the node prints it
    reply = _named(_node.core_commands, name)
    if reply is None:
        raise ValueError("unknown command")
    return reply(cstring[: _LINE_MAX - 1].decode(errors="replace")) if callable(reply) else reply
