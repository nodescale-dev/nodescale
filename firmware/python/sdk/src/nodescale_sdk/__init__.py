# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""nodescale_sdk: create, declare and build NodeScale node applications.

The ``nodescale`` command is ``nodescale_sdk.cli``. The node ABI a bundle is built for is
``_abi.py``, generated from the core's sources (``firmware/python/tools/gen_sdk_abi.py``).
"""

__version__ = "0.7.1"

from ._abi import API_VERSION, MPY_ARCH, MPY_VERSION

__all__ = ["API_VERSION", "MPY_ARCH", "MPY_VERSION", "__version__"]
