# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Write a bundle's transit file (.fpz) with the gateway's own writer.

    python3 host/transit_vector.py <bundle.fpk> <out.fpz>

The node's expander (firmware/node/bundle_z.c) is tested against what the
gateway sends: gateway/gateway-server's bundle_transit.py, loaded from its
file so the gateway's dependencies are not needed here.
"""

import importlib.util
import pathlib
import sys

GATEWAY = pathlib.Path(__file__).resolve().parents[4] / "gateway" / "gateway-server"
sys.path.insert(0, str(GATEWAY))
spec = importlib.util.spec_from_file_location(
    "bundle_transit", GATEWAY / "src" / "core" / "firmware" / "rules" / "bundle_transit.py"
)
bundle_transit = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bundle_transit)

bundle = pathlib.Path(sys.argv[1]).read_bytes()
transit = bundle_transit.compress_bundle(bundle)
if transit is None or bundle_transit.expand_transit(transit) != bundle:
    sys.exit(f"{sys.argv[1]}: no transit file")
pathlib.Path(sys.argv[2]).write_bytes(transit)
