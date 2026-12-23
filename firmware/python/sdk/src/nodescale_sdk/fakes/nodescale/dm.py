# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Fake of ``nodescale.dm``: the data model, kept by the node (``nodescale_sdk.testing.datamodel``)."""

#: The node this copy belongs to: the loader sets it once the module has run.
_node = None


class Batch:
    def __enter__(self):
        _node.batch_depth += 1
        return self

    def __exit__(self, exc_type, exc, tb):
        _node.batch_depth = max(0, _node.batch_depth - 1)   # one with no enter ends nothing


_BATCH = Batch()


def register(set, *, take_over=False):  # noqa: A002
    return _node.dm.register(set, bool(take_over))


def get(set, prop):  # noqa: A002
    return _node.dm.get(set, prop)


def set(set, prop, value):  # noqa: A001, A002
    _node.dm.set(set, prop, value)


def batch():
    return _BATCH


def alarm_set(set, alarm_id, active):  # noqa: A002
    _node.dm.alarm_set(set, alarm_id, active)


REFUSED_ERROR = 253
REFUSED_BUSY = 254
REFUSED_NO_APP = 255


def validate(set, callback, props=None):  # noqa: A002
    _node.dm.validate(set, callback, props)


def on_written(set, callback):  # noqa: A002
    _node.dm.on_written(set, callback)
