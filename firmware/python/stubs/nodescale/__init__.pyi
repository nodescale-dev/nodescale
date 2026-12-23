# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The core's services to an application.

``nodescale`` is a native package compiled into the core
(``firmware/node/mp/modnodescale.c``). Its submodules are imported as
usual::

    import nodescale
    from nodescale import sys, led, cli, dm, ble, nv, net, safe, port

============== ===========================================================
Name           What it is
============== ===========================================================
``sys``        the application's lifecycle, clock and identity (:mod:`nodescale.sys`)
``led``        the board's LED (:mod:`nodescale.led`)
``cli``        commands on the core's console (:mod:`nodescale.cli`)
``dm``         the data model (:mod:`nodescale.dm`)
``ble``        BLE scanning and advertising (:mod:`nodescale.ble`)
``nv``         the application's own NV records (:mod:`nodescale.nv`)
``net``        the node's network, read-only (:mod:`nodescale.net`)
``safe``       outputs the core keeps safe, and keepalives it times (:mod:`nodescale.safe`)
``port``       a board on the expansion header, through the coprocessor (:mod:`nodescale.port`)
``_bundle``    private: the frozen installer's. An application never imports it
``_fetch``     private: a data file from the gateway into the image slot, for
               an application's own updater to send on (such as another
               chip's firmware image). Not a general API
============== ===========================================================

**Errors.** A bad argument raises ``ValueError`` (out of range, unknown
property, refused by a rule) or ``TypeError`` (wrong type). Hardware that
does not answer raises ``OSError``, with ``ETIMEDOUT`` or ``EIO``.

**Callbacks** (``dm.on_written``, ``ble.on_beacon``, ``ble.on_service_data``, ``net.on_change``,
``port.on_event``, ``machine.Pin.irq``, CLI handlers) run in the VM task between the
application's own code, scheduled when the VM next waits; never in an
interrupt. An exception in one is
reported, and the application keeps running.

**A soft restart releases everything** the application set up: callbacks,
CLI commands, BLE scan, listen and advertisement, ``machine`` objects and their
pins, a ``dm.batch()`` hold and keepalives. Registered *feature sets* and
their values are kept, and so are ``nodescale.safe`` outputs' declarations: the
core holds those outputs safe through the restart.
"""

API_VERSION: int
"""What an application may count on: an integer that grows when the API grows.

This core's is **21** (``NODESCALE_API_VERSION`` in ``mp/modnodescale.h``).

=============== ==============================================================
``API_VERSION`` Added
=============== ==============================================================
1               ``nodescale.sys`` (but ``unique_id()`` and ``utc()``), ``nodescale.led``,
                ``nodescale.cli``
2               ``nodescale.dm``; then ``machine.I2C`` and the frozen ``board``
                module, with no change of number
3               ``nodescale.ble``; ``nodescale.sys.unique_id()``
4               ``nodescale.sys.utc()``; ``time.time()``, ``gmtime()``,
                ``localtime()``, ``mktime()`` on the gateway's clock;
                ``machine.Pin`` (with ``irq()``), ``SoftI2C``, ``SPI``, ``UART``,
                ``ADC``, ``PWM``, ``time_pulse_us``, and ``_onewire``
5               ``nodescale.sys.log()`` works: on 4 and below it raises
                ``ValueError`` for every level
6               ``sys.atexit()``: its handler runs at a soft restart
7               ``nodescale.nv``
8               ``nodescale.net``; ``nodescale.cli.run()``
9               ``machine.I2C`` clears a held bus after a timeout or a bus
                error; ``I2C.recover()`` and ``I2C.stats()``
10              ``nodescale.safe``; ``machine.Counter``;
                ``machine.UART``'s ``de=`` (RS-485) and transmit ring
11              ``nodescale.sys.log(level, fmt, *args)``; at ``WARNING`` and above
                the line is also a record in the tokenized log the gateway reads
12              ``nodescale.port``
13              ``nodescale.net.gateway_status()`` and ``nodescale.net.contact()``;
                ``nodescale.dm.set()`` resets an ``RW`` command property
14              ``nodescale.port.call_async()`` and ``nodescale.port.Request``: a
                request the application awaits instead of waiting in the VM
15              ``nodescale.dm.validate()``: the application approves a gateway
                write to a group of properties before any of it applies
16              ``nodescale.port.call_into()``: a reply decoded into the
                application's own lists and bytearrays. Floats are in the
                object word: float arithmetic allocates nothing, and a float
                keeps 21 bits of mantissa (relative precision 2.4e-7), so a
                value that grows without bound (a day count, a running
                total) is reduced before a float holds it.
                ``nodescale.sys.utc_s()``: UTC in seconds since 2026, a small
                int. The core's 64-bit values are small ints while they fit.
                ``nodescale.net.gateway_status(out)`` and ``contact(out)`` fill
                the caller's list of 2 (API 13's returned a new tuple), each
                age held at 2**30 - 1 ms
17              A trial passes after ``ready()`` and then the trial's seconds
                with no failure. An application of another pack on trial has
                ``nodescale.nv`` records of its own, empty at its trial's start,
                that become the node's only when it passes; a failed trial
                leaves the installed pack's as they were (no ``EACCES``
                before ``ready()``)
18              The module is named ``nodescale``, and the generated modules
                ``nodescale_features``
19              ``nodescale.capture``, added in 10, is removed: an application
                that used it declares 10 to 18 and runs only on those cores
20              ``firia``, the module's former name, is removed
21              ``nodescale.ble.listen()`` and ``on_service_data()``: service
                data by 16-bit service UUID, for the application to decode;
                ``nodescale.ble.stats()``'s ``svc_`` keys
=============== ==============================================================

An application declares the lowest version it needs as ``api`` in its
``app.json``. The bundle carries it, and a core whose ``API_VERSION`` is lower
refuses the bundle, at install and at every VM start after a core update
(``app.err`` ``incompatible``). A core with a higher one runs it. Declare the
lowest version that has everything the application calls, so it runs on as
many cores as possible. An application that imports ``nodescale`` declares 18 or
more, the first core with that name; ``envsensor`` declares 18.
"""
