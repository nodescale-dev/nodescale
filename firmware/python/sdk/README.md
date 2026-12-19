<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# nodescale-sdk

Build applications for NodeScale nodes without a clone of the platform.

```bash
pip install nodescale-sdk          # until it is published: the wheel `uv build --wheel firmware/python/sdk` makes
nodescale app new climate          # a new application in ./climate
nodescale app test climate         # its tests/, on this machine (pip install 'nodescale-sdk[test]')
nodescale app check climate        # what would stop it on a node, before it is uploaded
nodescale app build climate        # ./climate-0.1.0.fpk
nodescale app show climate-0.1.0.fpk
nodescale app deploy climate-0.1.0.fpk --gateway https://gateway.local --user admin --rollout node-a1b2
```

An application is MicroPython: `main.py`, its modules, `app.json`, and the feature sets it
declares itself in `sets/<name>.json`, with how to show them in `spec.json`. To add a reading,
add a property to the set's declaration, say how to show it in `spec.json`, and set it from
`main.py`. Upload the bundle on the gateway's firmware page: the gateway learns the set from the
bundle, and its console shows the new reading with its label and unit, with no gateway release.

The full guide is the Application Guide (`firmware/python/docs/AppGuide.md`), section 3.6 for
declaring a set and 6.1 for `spec.json`.

## Testing an application on a laptop

`nodescale app test [APP] [PYTEST ARGS]` runs pytest on the application's `tests/` folder, which
`app new` starts with one test and which is never part of the bundle. Each test's `node`
fixture is the application running under CPython on fakes of the node's modules (`nodescale.dm`,
`sys`, `cli`, `net`, `nv`, `led`, `ble`, `safe`, `machine`, `board`, `time`, `micropython`),
on an event loop with a virtual clock: a minute of the application's tasks runs at once, and
the same way every run. The test plays the gateway and the world:

```python
def test_a_high_reading_raises_its_alarm(node):
    node.attach_i2c(0, 0x44, MySensorModel(temp=80.0))   # a device: write(data), read(n)
    node.start()                    # main.py, until nodescale.sys.ready(); TrialFailed if not in time
    node.run_for(15)                # 15 s of virtual time
    active, returned, state = node.alarms("climate")
    assert active == {0} and state == 1
    node.write("climate", "temp_high", 90.0)   # a gateway write: on_written runs next
    node.net_down(); node.net_up()  # nodescale.net's on_change callback sees both
```

`node.read()`, `node.ack()`, `node.cli(line)`, `node.set_pin()`, `node.uart_feed()`,
`node.gateway_silent()` (the gateway unheard, for `nodescale.net.contact()`, until `net_up()`),
`node.logs` and `node.errors` cover the rest; a write a `dm.validate()` group refused keeps the
old value and is listed in `node.dm.by_name(set).refusals` with its code; `make_node(network="thread", utc_ms=None, ...)`
makes a node with other options, and `make_node(secure=True)` one whose `nodescale.cli.run()`
refuses what a secure node's does. The fakes keep the node's rules (the application may not
write a property the gateway writes, a value out of its type's range raises, an alarm that
clears waits for its acknowledgement), and offer no name the node's API stubs lack, which a
test in this package checks. What they cannot show needs a node: the MicroPython VM itself,
`.mpy` loading, the heap's limits, native code and real timing.

## Checking an application before it is uploaded

`nodescale app check [APP] [--previous BUNDLE]` reports every problem that would stop the
application on a node, one line each, and exits 1 if there are any:

- `app.json`, each `sets/<name>.json` and `spec.json` against their JSON Schemas (`nodescale app
  schema app|set|spec` prints them, for an editor), then against the formats' own rules;
- an `api` newer than the newest core this SDK knows (an older core refuses the bundle);
- a real build: every module compiled, and the node's limits (64 files, paths of 47
  characters, a 4 KB header, code that fits a 112 KB application partition, a 232 KB bundle,
  eight sets of its own). The bundle tool and the
  gateway read the same limits, from `shared/spec/bundle_limits.py`;
- a property key whose name or type changed. A key is a reading's identity on the wire: a
  twin's history, an alarm and a stored desired value follow it, so a renamed or retyped key
  would read old data as a different property. Keys are compared with an earlier bundle
  (`--previous`) and with the application's build history, `.nodescale-keys.json`, which
  `app build` keeps beside `app.json` and which belongs in version control. `app build`
  refuses such a change too. A key may be added or dropped. To reuse one on purpose, delete
  its entry from the history.

## Deploying to a gateway

`nodescale app deploy BUNDLE --gateway URL --user NAME` logs in to the gateway, uploads the
bundle to its firmware library, and logs out. The password comes from `NODESCALE_PASSWORD`
(`--password-env` names another variable), else from a prompt. It is used for one session and
never stored. `--rollout NODE[,NODE]` then rolls the bundle out to those nodes, in one stage.
Uploading and rolling out need an operator or an owner; `--skip-upload` rolls out a bundle that
is already in the library. A viewer can do neither. `--overwrite` replaces a bundle of
the same name. `--cafile` trusts a gateway whose certificate a private CA signed. The client
calls the gateway's own routes, and a test holds each one, with its fields, to the gateway's
OpenAPI snapshot.

## Packs

A pack (what a product adds to the platform off the node: gateway code, console pages, its
data-model fragment, node applications, cloud commands) declares itself in
`packs/<name>/pack.yaml`, schema `pack.schema.json` in this package. `nodescale pack check`
checks one manifest against the core alone: the schema, that the name is its folder's, that
each path exists, the key range against the allocation lock when there is one, that each
application it lists names the pack, that it does not depend on itself, and that the
framework's `VERSION` (beside the lock) meets its `requires.nodescale`, a list of comparisons
such as `">=0.6.0, <1.0.0"`. A pack's `depends` names the packs it needs; a product must
list each of them before it, which the product's generator checks. `pack-contract.md` in this
package labels every manifest key and gateway registration field stable or experimental.

```bash
pip install 'nodescale-sdk[pack]'          # PyYAML and jsonschema
nodescale pack new air_quality --owner "Your team"  # writes packs/air_quality/pack.yaml, checked
nodescale pack check packs/demo --root .  # paths are relative to --root
```

The package carries the bundle tool and its formats from `firmware/python/`, copied in at build
time (`hatch_build.py`), so it builds the same bytes as the tree does, and its sdist builds the
same wheel with no clone. `_abi.py`, the node ABI it builds for, is generated from the core's
sources by `firmware/python/tools/gen_sdk_abi.py`. Its tests:

```bash
uv run --no-project --with pytest==8.4.2 --with pyyaml==6.0.1 --with jsonschema==4.23.0 \
  --with-requirements firmware/python/tools/requirements.txt python -m pytest -q firmware/python/sdk/tests
python3 firmware/python/sdk/tests/clean_venv_acceptance.py   # wheel, clean venv, mock gateway
python3 firmware/python/sdk/tests/container_acceptance.py    # release dry run: containers only
```

`container_acceptance.py` is the release dry run: the sdist and the wheel built from it, a clean
Python container with nothing but the wheelhouse, and a container of the public gateway image
(`deploy/build-images.sh`) with login on, claimed as owner with a setup code from `gw-setup-code new`.
`scripts/check-release` checks the packages themselves (twine, versions). Nothing is uploaded.
