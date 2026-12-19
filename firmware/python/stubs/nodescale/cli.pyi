# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Commands on the core's console.

Native, in ``firmware/node/mp/modnodescale.c``. A command an application
registers answers on the USB console and over the mesh's ``cmd``, and appears
in ``help`` marked ``(Python)``. An application can also run one of the
core's own commands and read what it prints (:func:`run`).
"""

from typing import Any, Callable

def register(name: str, handler: Callable[[str], Any], help: str = "", /) -> None:
    """Add a command to the core's console.

    ``handler(line)`` runs in the VM with the whole command line as a ``str``
    (the command's own name first). What it returns, converted with
    ``str()``, is the reply; ``None`` is an empty reply. An exception's text
    is the reply, and the application keeps running.

    A reply that has not come in 10 s is reported and dropped, so keep
    handlers quick. The command is released at a soft restart; a line that
    arrives for a released command answers "the command is gone".

    The arguments are positional only: ``help`` cannot be passed by keyword.
    A command line is at most 527 characters.

    :param name: 1 to 15 characters, not a core command or one already
        registered.
    :param handler: called with the command line.
    :param help: the text ``help`` shows, cut at 47 characters.
    :raises ValueError: when ``name`` is empty, too long or taken, or 8
        commands are already registered.
    :raises TypeError: when ``handler`` is not callable.
    """

def run(line: str, /) -> str:
    """Run one of the core's own commands and return what it prints.

    The command runs as the gateway's ``cmd`` runs it: in the core, with its
    output captured rather than printed, lines separated by ``\\n``.

    **A secure build runs only the lines the gateway may run over the mesh**
    (``shared/mesh_commands.py``): read-only status, such as ``version``,
    ``sys`` or ``dm <set> <prop>``. Every other line of a core command
    raises ``OSError`` (``EPERM``), among them OpenThread's CLI
    (``ot <line>``), ``repl``, bare ``dfu``, a data-model write and the
    commands that restart the application or reboot the node. Its words must
    match the table's exactly, case included (``Version`` is refused). A line
    it would run cut short raises ``ValueError``: one holding a NUL, or of 528
    bytes or more; so, as in either build, do an unknown command, a Python
    command, ``py <statement>`` and a line of more than 16 words.

    A dev build runs every C command. On Thread, ``run("ot <line>")`` reaches
    OpenThread's CLI, and its answer follows on its own line. Commands meant
    for a person at the USB port (``repl``, ``dfu``) refuse, and their refusal
    is the text returned. A command that restarts the application or reboots
    the node does so. Names match in any case, and a command runs on the line
    up to a NUL or its first 527 bytes.

    **An escape hatch, not an API.** It is for what has no ``nodescale`` call
    yet; a command's wording may change with the core, so parse it loosely
    and ask for a proper call.

    The VM waits for the answer, 15 s at most, with the application's
    callbacks held until it returns; Ctrl-C and a restart still end the wait.
    The output is cut at about 1.2 KB. One at a time.

    :param line: a command line, as typed at the console.
    :returns: what the command printed, without its final newline.
    :raises ValueError: for an empty line, an unknown command, or a Python
        command or ``py <statement>`` (call Python directly; it would wait for
        the VM, which is waiting for it); in a secure build, for a line holding
        a NUL or of 528 bytes or more.
    :raises RuntimeError: inside ``dm.batch()``, whose lock the command may
        need.
    :raises OSError: ``EBUSY`` when the core has not yet taken the last
        request (one that timed out); ``ETIMEDOUT`` when no answer came;
        ``EPERM`` in a secure build for a line the gateway may not run over
        the mesh either (``shared/mesh_commands.py``).
    """
