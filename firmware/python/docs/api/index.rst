.. SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
.. SPDX-License-Identifier: Apache-2.0

NodeScale application API
=========================

What a NodeScale application can call: the core's ``nodescale`` package, the
frozen ``board`` module, ``machine`` and ``time`` as this core implements
them, ``_onewire``, and the generated ``nodescale_features`` modules. How to use
them together is the `application guide <../index.html>`_.

This reference is generated from the stubs in ``firmware/python/stubs/``
(``.pyi``, which editors read too) and, for the ``nodescale_features`` example,
``firmware/python/docs/api/features/``. The stubs are written from the core's
source:
``firmware/node/mp/`` (``modnodescale.c``, ``modnodescale_dm.c``,
``modnodescale_ble.c``, ``modnodescale_nv.c``, ``modnodescale_net.c``, ``machine_*.c``,
``modmachine_port.c``, ``modtime_port.c``, ``mpconfigport.h``), the reference board's
``ports/wp2/wp2_fg25_app/board.py`` and the MicroPython it builds on. The source wins if they ever differ;
``firmware/python/tests/test_stubs_match_natives.py`` fails when a name is
in one and not the other. Why the core is built this way is
``firmware/docs/TheoryOfOps.md`` (5.10, 8.3).

Start at :mod:`nodescale`: its page has ``API_VERSION`` and the rules every call
follows (errors, callbacks, what a soft restart releases).

.. toctree::
   :maxdepth: 1
   :caption: Modules

   autoapi/nodescale/index
   autoapi/board/index
   autoapi/machine/index
   autoapi/time/index
   autoapi/_onewire/index
   autoapi/nodescale_features/index

The MicroPython runtime
-----------------------

The core runs **MicroPython v1.29.0** at its extra-features level with
single-precision floats.

.. list-table::
   :widths: 20 80

   * - Heap
     - 96 KB GC heap; 16 KB VM stack; 8 scheduled callbacks pending at most
   * - Numbers
     - single-precision floats (``float32``); integers of arbitrary precision
   * - Modules present
     - ``array``, ``asyncio`` (frozen), ``binascii`` (with ``crc32``),
       ``collections`` (``deque``, ``OrderedDict``), ``deflate``
       (decompression), ``errno``, ``gc``, ``heapq``, ``io``, ``json``,
       ``machine``, ``math``, ``micropython``, ``os``, ``platform``,
       ``random`` (seeded from the hardware TRNG), ``re``, ``select``,
       ``struct``, ``sys``, ``time``, ``vfs``, ``_onewire``, ``board``
       (frozen), ``nodescale``
   * - Modules absent
     - ``_thread``, ``network``, ``socket``, ``ssl``, ``bluetooth`` (use
       ``nodescale.ble``), ``framebuf``, ``uctypes``, ``cmath``, ``hashlib``
   * - Language
     - f-strings, ``memoryview``, ``bytes.hex()``, ``str.partition()``,
       ``math.isclose()``, the special methods and descriptors
   * - Native code
     - ``@micropython.native`` and ``@micropython.viper`` in a bytecode
       bundle (compiled by ``mpy-cross`` on the host); not in ``.py``
       source; ``@micropython.asm_thumb`` is refused at import
   * - File system
     - LittleFS at ``/``, 120 KB; ``open()``, ``os.listdir()``,
       ``os.stat()``, ``os.remove()`` as usual. The application directory
       is read-only (ROMFS)

``asyncio`` is MicroPython's own, frozen into the core. To wake a task from
a callback (``nodescale.dm.on_written``, ``nodescale.ble.on_beacon`` or
``on_service_data``, a ``machine.Pin`` interrupt), set an ``asyncio.ThreadSafeFlag``: an
``asyncio.Event`` set there takes effect only when asyncio's current wait
times out.

Using the stubs in an editor
----------------------------

Point the editor's type checker at ``firmware/python/stubs/`` for the core's
modules and at ``firmware/python/gen/`` for the generated ``nodescale_features``
modules. For Pyright or Pylance, in ``pyrightconfig.json``::

    {
      "stubPath": "firmware/python/stubs",
      "extraPaths": ["firmware/python/gen", "firmware/python/lib"],
      "reportMissingModuleSource": false
    }

(A stub has no source beside it, which Pyright otherwise reports for each
import.)

For mypy, set ``mypy_path`` to the same two directories. The ``time`` stub
replaces CPython's on purpose: it is this core's ``time``. The editor still
reads CPython's ``asyncio``, so MicroPython's own names there
(``ThreadSafeFlag``) show as unknown.
