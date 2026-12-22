# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# Frozen into wp2_fg25_app (TheoryOfOps.md 8.3). Applications never are.
# The files are named because a freeze with no list takes a folder in the
# filesystem's directory order, which differs between macOS and Linux and
# would make one tree freeze different images. The order is fixed, since it
# shapes the image. A new module in modules/ must be added here, at the end, so
# the modules before it keep their places; firmware/python/tests/test_frozen_imports.py
# fails on an import of a module the node has neither frozen nor built in.
# board.py is the board's own (nodescale_core's BOARD): the names of the pins and
# buses its machine_board.h gives applications.
freeze("$(BOARD_DIR)", "board.py")
freeze("$(PORT_DIR)/modules", ("_paths.py", "_boot.py", "_install.py", "_romfs.py"))
# The build's secure profile, which _boot.py reads (cmake/secure_profile.cmake).
freeze("$(NODESCALE_PROFILE_DIR)", "_profile.py")
include("$(MPY_DIR)/extmod/asyncio")
