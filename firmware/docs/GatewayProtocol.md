<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Gateway protocol

The wire protocol between a gateway and its nodes: discovery and registration over UDP, then
requests over CoAP, every message CBOR. One protocol for every node and every mesh:

| Node | Code | Mesh |
|---|---|---|
| The core, on any port | `core/node_proto.c` (advertisement, registration, verbs), `core/coap_server.c`, `core/data_model.c` | any mesh with a `net_port.h` adapter: Wi-SUN (`ports/wisun/node/`), Thread (`ports/thread/node/`) |

The gateway side is `gateway/gateway-server/src/mesh/`: `gateway.py` (advertisement, registration,
poll), `udp6_rpc.py`, `coap_rpc.py`, `ack_protocol.py`, `mesh_sweep.py` (each mesh's tuning). How
the gateway schedules polls, decides a node is offline and recovers its sockets is in those
modules; the folder's [README.md](../../gateway/gateway-server/src/mesh/README.md) maps them.
The data model the requests carry is `shared/features_desc.py` and its fragments.

## 1. Ports and addresses

| Port | Transport | Direction | Carries |
|---|---|---|---|
| 2112 | UDP | gateway to nodes, multicast `ff03::1` | `advertisement` |
| 2113 | UDP | node to gateway, unicast to the advertisement's source | `register` |
| 2114 | UDP | gateway to nodes, multicast `ff03::1` | multicast FOTA fragments, only while a campaign runs; a node opens the port only while enrolled ([MulticastUpdate.md](MulticastUpdate.md)) |
| 5683 | CoAP over UDP | gateway to node, unicast | `POST /rpc` requests and their replies |
| 69 | TFTP | node to gateway | firmware and bundle downloads (§6) |

- `ff03::1` is the realm-local all-nodes group: wsbrd forwards it through the Wi-SUN mesh by MPL,
  OpenThread through the Thread partition. Each mesh gets its own copy of the advertisement, sent
  by that mesh's interface (`tun0` for Wi-SUN, `wpan0` for Thread). On Thread it is sent from a
  fixed source (`OPENTHREAD_GATEWAY_ADDRESS`, default `fdde:ad00:beef::1`), since a node
  registers back to the source it saw.
- The gateway sets a multicast hop limit of 64; a node sends with hop limit 64 and logs a warning
  when an advertisement arrives with a hop limit under 10.
- The gateway polls a node at the address its registration came from, always on port 5683. A
  registration from an address that is on none of the gateway's meshes is dropped
  (`src/mesh/interface_prefixes.py`).

## 2. Message framing

Every UDP message and every CoAP request body is one CBOR array, `[verb, [args...]]`: the verb a
text string of at most 63 bytes, the arguments an array (`core/rpc_frame.c`). A reply is a CoAP
response code and an optional CBOR body. Map keys in requests and replies are the integer keys of
the feature sets and properties, never their names.

A feature-set key is unique within the core and one pack, not across every pack. A core node names
its application's pack in `app.pack` (a core set, so always readable), and the gateway reads the
node's other set keys, in a report and in `node.featSets`, in that pack's namespace beside the
core's (`codec.node_pack()`, `FeatureRegistry.set_for_key()`). It sends a desired value only for a
set whose key names that set in the node's pack: the twin of a set the node has left stays
pending, rather than ride every poll into another pack's set under the same key. A node that
names no pack (one whose bundle names none) is read with the keys
`shared/feature_allocation.lock.yaml` allocated, which no two packs of this repository share
(`firmware/docs/TheoryOfOps.md` 5.3).

## 3. Discovery and registration

### 3.1 Advertisement

```
gateway -> [ff03::1]:2112   ["advertisement", [hash, utc_ms, status_word, window_s, spread_s]]
```

| Argument | CBOR type | Meaning |
|---|---|---|
| `hash` | byte string, 8 bytes | The gateway process's identity, random at each start (`secrets.token_bytes(8)`). A node seeing a new one treats the gateway as new. |
| `utc_ms` | unsigned int | The gateway's UTC, ms since the epoch: the node's time sync. |
| `status_word` | unsigned int | A product-defined word every node receives (the gateway reads it from the broadcast provider a pack gives, `src/mesh/broadcast_status.py`; 0 with none). A change goes out at once on every mesh, outside the interval. |
| `window_s` | unsigned int | The registration window, 5 s (`ADVERTISEMENT_RESPONSE_WINDOW_SEC`). A node that does not read `spread_s` draws its delay from it. It stays below the advertisement interval: such a node may schedule one send per advertisement without cancelling a pending one, from a pool of 16 delayed events. |
| `spread_s` | unsigned int, optional | The registration spread: how long the gateway asks a node holding one pending registration to spread it over, sized to the nodes it expects to register (§3.2). A node that does not read it skips it, since a decoder leaving an array skips what it has not read. A node bounds it to 600 s; 0 or absent means use `window_s`. |

A node rejects an advertisement whose hash is not 8 bytes or that does not decode completely. On
a valid one it takes the time and the status word, and resets its poll-versus-broadcast counter
(§5.3). Then:

- **A new hash** drops the data model's diff snapshot, so the next `get` reports everything, and
  marks registration unconfirmed.
- **Registration unconfirmed** (new hash, or the same gateway not yet heard from since): the node
  records the source address as its gateway, passes it to the TFTP client, and schedules
  `register` after a random delay in `[0, spread_s)`, or `[0, window_s)` when there is no spread.
  It holds one registration pending at a time: an advertisement that arrives while one waits
  schedules nothing, so the next one after it has run is its retry. A pending one still waiting
  30 s past its due time is taken as lost (its delayed event was never run) and replaced. When it
  runs, a registration that a request has confirmed in the meantime is not sent: the gateway has
  the node already, and would read a fresh `register` as a reboot.
- **Registration confirmed**: nothing more. The advertisement only counts as contact.

### 3.2 Registration

```
node -> [gateway]:2113   ["register", [link_mac, device_id]]
```

Each id is an EUI-64 as upper-case colon-separated text, `00:00:5E:EF:10:00:00:01`. The
`device_id` is the EUI-64 of the SoC that runs the core: the unit's identity whichever mesh it is
on. The `link_mac` is the EUI-64 the mesh knows the node by: the same, when the main SoC's own
radio runs the mesh (Wi-SUN on the reference node); the coprocessor's, when the coprocessor runs
it (Thread on the reference node); `TheoryOfOps.md`, section 12, has node identity. The gateway
keys its registry by device id and reads a one-argument registration, the link's MAC alone, as
both (`src/mesh/device_links.py`, `registration_ids`). On real radios it drops a registration
whose ids are not EUI-64s.

A node sends `register` only once it is routable (`net_is_routable`), not merely once its link
is up; a deferred registration waits for the next advertisement. The core sends it from a fresh
UDP endpoint each time.

Nothing acknowledges a registration but a request. The gateway counts every one it receives per
node (`registrationsReceived`, `registrationsRepeated`, `lastRegistrationAt` on the waypoint
detail), and each from a node it does not have online puts that node first on its next sweep,
ahead of the online nodes and of offline nodes that have not registered: a node announcing itself
is the likeliest to answer (the sweep's order is in `gateway.py`).

### 3.3 Confirmation and its loss

The first CoAP request after a registration confirms it: the gateway has the node and can reach
it. While confirmed, advertisements from the same gateway trigger nothing.

The core confirms only a request that follows an advertisement heard since boot
(`s_adv_heard`). After a reboot the gateway polls the node's old address before the node has heard
it, on Wi-SUN while the link is still coming up; the node answers that poll but stays unconfirmed,
and the first advertisement registers it. Confirming the poll instead would be undone at once: the
first advertisement's hash differs from the zeroed one at boot, reads as a new gateway, and clears
the confirmation, so an application would see `nodescale.net` go up, lapse and come back.

Confirmation is lost, and the next advertisement registers again, when:

- the advertisement's hash changes;
- the link goes down (the core: `node_proto_link_changed`);
- both contact clocks run out: no advertisement for 100 s **and** no request for 10 min
  (`core/node_contact.h`). Either path alone keeps it, since the two fail independently.

The gateway also learns of routed nodes that never registered from the border router's routing
graph every 60 s and polls them as offline (`seed_routed_nodes` in `gateway.py`).

## 4. Requests over CoAP

```
gateway -> coap://[node]:5683/rpc   POST, Content-Format 60 (application/cbor), body [verb, [args]]
node    -> gateway                  piggybacked ACK, response code, body CBOR (Content-Format 42)
```

### 4.1 Verbs

| Verb | Args | Reply (2.05 unless noted) | Sent by |
|---|---|---|---|
| `get` | `[desired, targets, ack_seq]` | map of what changed since the last report, plus the targeted properties | the gateway's poll |
| `fget` | `[desired, targets, ack_seq]` | map of every property of every enabled set | the gateway: first poll of a node, a full refresh |
| `cmd` | `[line]` | `[seq, more, text]`, the first chunk of the CLI's answer | the gateway's remote terminal (`MeshService.send_command`) |
| `cmore` | `[seq]` | `[seq, more, text]`, the next chunk | the gateway, while `more` is true |
| `lget` | `[cursor]` or `[cursor, max_bytes]` | `[ring_id, first, next, end, records]`, the tokenized log from `cursor` (§4.6) | the gateway, when `node.logSeq` has passed its cursor |
| `tst` | any | text `"TST executed"` (2.03) | a liveness check by hand |

A verb a node does not have answers 4.05 with the text `"Unknown command"`.

### 4.2 `get` and `fget` arguments

The gateway always sends three elements (`ack_protocol.build_poll_args`):

| Index | Value | Empty value | Read by |
|---|---|---|---|
| 0 | `desired`: `{set_key: {prop_key: value}}`, the writes the gateway wants applied | `{}` (a null here fails the decode: 4.00 `"Invalid args"`) | `get` and `fget` |
| 1 | `targets`: `{set_key: [prop_key, ...]}`, properties to report on this poll whatever their deadband | `{}` | `get` only |
| 2 | `ack_seq`: the `node.reportSeq` of the last reply the gateway decoded | `null` (0 is a live sequence) | `get` only |

The node reads the arguments it knows and skips the rest, so a shorter array (`[]`, `[d]`,
`[d, t]`) is valid, and firmware ignores the elements it does not know. A property the gateway
writes is re-sent on every poll until the node reports it back
(`gateway/gateway-server/CLAUDE.md`, "Digital Twin Framework"), so applying a write must be
idempotent.

### 4.3 The reply

A map keyed like the data model: `{set_key: {prop_key: value}}`. `get` reports a property when it
changed past its deadband since the last acknowledged report, or when `targets` names it; the
node then folds the targeted values into its snapshot, so the next plain `get` does not repeat
them. A set present with an empty map means the node runs it. `fget` reports every property of
every enabled set.

Every reply carries `node.reportSeq` (key 1/34), a counter the node advances on each reply. The
node keeps the non-volatile properties it reported, and reports them again, until the gateway's
`ack_seq` matches its current sequence, so a lost reply loses no change. A stale `ack_seq` is
ignored. The gateway strips `reportSeq` before the twin sees it (`ack_protocol.strip_report_seq`).

An example from the reference application's sets (`shared/features_core.py` `node`, key 1;
`packs/demo/features_demo.py` `envsns`, key 64), the gateway setting `envsns.sample_interval` (4):

```
gateway -> ["get", [{64: {4: 30}}, {}, 211]]
node    -> {1: {4: 86412, 34: 212}, 64: {1: 21.5, 2: 48.0, 4: 30}}
           node.uptime, node.reportSeq; envsns.air_temp, humidity, sample_interval
gateway -> ["get", [{}, {1: [5]}, 212]]                    force-report node.meshRssi
node    -> {1: {5: -71, 34: 213}}
```

### 4.4 `cmd` and `cmore`

`cmd` runs one CLI line (at most 127 bytes) and buffers its answer (at most 2048 bytes); the
reply carries the first 384 bytes as `[seq, more, text]`, where `seq` identifies this command's
answer. The gateway sends `["cmore", [seq]]` while `more` is true, up to 64 chunks, and joins the
text. A `cmore` for an older `seq`, or past the end, answers `[seq, false, ""]`.

On the core a command may answer later (a Python handler, `node_proto_cli_defer`): until it
does, `cmd` and each `cmore` answer `[seq, true, ""]`, which the gateway takes as "ask again",
every 0.25 s for up to 15 s. A newer `cmd` replaces a deferred one.

### 4.5 Response codes

| Code | When |
|---|---|
| 2.05 Content | `get`, `fget`, `cmd`, `cmore`, `lget` |
| 2.03 Valid | `tst` |
| 4.00 Bad Request | empty payload (no body); a malformed frame (the reason as CBOR text); arguments that do not decode (`"Invalid args"`, `"Invalid command string"`, `"Invalid cmore args"`, `"Invalid lget args"`) |
| 4.04 Not Found | any path but `rpc` |
| 4.05 Method Not Allowed | a method other than POST (no body); an unknown verb (`"Unknown command"`) |
| 5.00 Internal Server Error | a reply that could not be built or does not fit 1024 bytes (no body) |
| 5.03 Service Unavailable | the core's `get`/`fget` while the application holds the data model in a `dm.batch()` (`"Data model busy"`; the gateway retries next cycle) |

Any reply is contact: a node that answers with an error heard the request.

### 4.6 `lget`: the tokenized log

The core keeps its WARNING-and-above lines as records in a ring that survives a warm reset
(`TheoryOfOps.md`, "The tokenized log"). `["lget", [cursor, max_bytes]]` reads it:

| Element | Value |
|---|---|
| `ring_id` | drawn when the ring was made anew (a power-on, or a ring that failed its check at boot): a new one means the gateway's cursor is another ring's |
| `first` | the sequence number of the oldest record still in the ring |
| `next` | the record after the last one in `records`: the gateway's next cursor |
| `end` | the record not yet written, `node.logSeq` now |
| `records` | a byte string: whole records from `cursor`, or from `first` when `cursor` is not in `[first, end]`, at most `max_bytes` of them |

`max_bytes` is 384 when the request leaves it out, as `cmore`'s chunk, and at most 960, what one
reply holds with its envelope. Records before `first` that the gateway had not read were
overwritten: `first - cursor` of them. Each record is its length byte and that many bytes:
`shared/log_record.py` has the layout, the token (FNV-1a over the format's text) and the decoder.
The read removes nothing, so a lost reply is only asked again, and a retransmission's cached reply
(§5.1) is still right. `lget` with no cursor answers 4.00 `"Invalid lget args"`.

`node.logSeq` is VOLATILE: the node reports it only when a poll's `targets` names it, so the
gateway asks for it on its own schedule and spends an `lget` only when it has moved.

## 5. Node rules

### 5.1 The CoAP endpoint

Every node serves one resource, `/rpc` on 5683, and answers what the gateway sends and nothing
else. The core's server (`core/coap_server.c`) is its own, and the rules below are its.

- A **CON** request is answered with a piggybacked **ACK** (same message id, token echoed). A
  **NON** request is answered with a NON, message id 0.
- Empty messages (pings), ACKs, RSTs and responses are ignored, as is anything that is not
  well-formed CoAP version 1, and a request with no Uri-Path.
- **A retransmission gets the cached reply.** A request with the same source address, message id
  and token as the last one answered, within `EXCHANGE_LIFETIME` (247 s), is answered with the
  reply it got the first time, not run again (RFC 7252 §4.5): a CON retransmission means the
  gateway lost the reply, and a verb may not be idempotent. One slot is enough because the
  gateway has one exchange in flight per node. The token is part of the key because the gateway
  reseeds its message ids at random when its CoAP context restarts, so a new request can reuse a
  live message id. So the gateway recovers a lost reply with the retransmit alone, and sends a
  failed poll again under a fresh message id only for a product whose firmware drops the
  duplicate unanswered (section 7).
- Then a method other than POST gets 4.05, an empty payload 4.00, a malformed frame 4.00 with the
  reason.
- A reply body is at most 1024 bytes (`COAP_RPC_RESPONSE_BUFFER_SIZE`), one datagram: no
  blockwise transfer, no observe, no resource discovery. Header room is reserved beside the body,
  so any body that fits is sent. The node does not check the request's Content-Format, and labels
  every reply with a body 42 (application/octet-stream).
- **Where the verb runs.** Inline in the application task, its reply sent before the next
  datagram is read.

### 5.2 The application's hooks (the core)

`core/node_proto.c` knows nothing of the device. An image passes `node_proto_init()` a
`node_proto_hooks_t`: time sync, the status word, the gateway's address, registration confirmed,
properties written (with the mask of the sets written, run once the reply is built), the device
id, the CLI for `cmd`, extra verbs, and the poll-versus-broadcast
threshold. A missing hook makes its verb answer as unknown. `firmware/node/net_core.c`
(`net_core_start_gateway_protocol()`) is the one image that fills them.

### 5.3 Sockets that go deaf

A listen socket can stop delivering datagrams across a rejoin. Every node rebuilds the
advertisement socket and the CoAP socket when the link comes back up after a
loss, and rebuilds the advertisement socket when it has answered 5 `get`/`fget` polls with no
advertisement in between (`MAX_POLLS_WITHOUT_BROADCAST` in `firmware/node/net_core.c`): unicast
works, so multicast has stopped. The multicast FOTA receiver rebuilds its own socket after either
([MulticastUpdate.md](MulticastUpdate.md)).

## 6. File transfer

The node is the TFTP client and the gateway the server: the `tftpd-hpa` container
(`deploy/tftpd/`, `deploy/compose.yml`), serving `/srv/tftp`, where gateway-server
puts the firmware library (`FIRMWARE_*` settings). The gateway never pushes a file; it sets a goal
and the node fetches.

| What starts it | Node | File |
|---|---|---|
| `node.fwMainSet` (the main SoC) or `fwCoprocSet` (the coprocessor) above the running version | the core: `firmware/node/ota_mgr.c` over `core/ota/fw_fetch.c` and `tftp_get.c` | `main-v<M>_<m>.gbl`, `coproc-v<M>_<m>.gbl` |
| `app.set = "<app>@<version>"` not staged | the core: `firmware/node/bundle_mgr.c` | the application bundle |

How a download is checked, armed and committed is [TheoryOfOps.md](TheoryOfOps.md) §6. Multicast
FOTA, the push path beside TFTP on port 2114, and the TFTP client's block size and retry rules are
[MulticastUpdate.md](MulticastUpdate.md).

## 7. Timing

The gateway's values are per mesh (`mesh_sweep.default_tuning`), settable through the gateway's
mesh settings (`MeshTuning` in `src/core/gateway/use_cases/schemas/mesh_config_schemas.py`) where
a range is given.

| Value | Default | Range | Where |
|---|---|---|---|
| Advertisement interval | 10 s | 5 to 60 s | gateway, `advertisement_interval` |
| Registration window | 5 s | fixed | gateway, `ADVERTISEMENT_RESPONSE_WINDOW_SEC` |
| Pause between poll cycles | 5 s | 1 to 120 s | gateway, `polling_interval` |
| Request timeout, a floor the transport raises to its own CoAP budget | 10 s | 4 to 30 s | gateway, `rpc_timeout` |
| Concurrent polls per mesh | 20 | fixed | gateway, `MAX_CONCURRENT_POLLS` |
| Failed polls before a node is offline | 3 | 1 to 10 | gateway, `max_failed_polls` |
| Retry of an offline node | 30 s | 5 to 600 s | gateway, `offline_timeout` |
| Failed `fget`s before a cooldown, and the cooldown | 3, 300 s | fixed | gateway, `fget_max_retries`, `fget_cooldown_sec` |
| Routing-graph seed of unregistered nodes | 60 s | on or off: `MESH_SEED_FROM_ROUTING_GRAPH` | gateway |
| Registration latch: no advertisement and no request | 100 s and 10 min | fixed | node, `node_contact.h` |
| Polls with no advertisement before the socket is rebuilt | 5 | fixed | node |
| Reply cache lifetime | 247 s | fixed | node |

**Each exchange's CoAP timing** comes from the node's own round trips (an RFC 6298 RTO per node,
`coap_rpc.NodeRto`) within its mesh's bounds (`coap_rpc.MeshTiming`):

| Mesh | RTO floor, ceiling | Probe wait | Retransmits |
|---|---|---|---|
| Wi-SUN | 3 s, 30 s | 30 to 45 s | 1 |
| Thread | 1 s, 4 s | 8 to 12 s | 1 |

A probe is one frame with the long wait: an offline node, a node not yet measured, and every
`fget`. The node answers a retransmitted request from its reply cache, so the retransmit recovers a
lost reply. The timings are in the comments on `WISUN_TIMING` and `THREAD_TIMING`.

## 8. Security

The protocol has no authentication of its own. It relies on the mesh's link-layer security
(Wi-SUN's group keys, Thread's network key). The advertisement's hash identifies a gateway
process; it does not authenticate it.

So anything on the mesh can send a node `cmd`. A secure build (`firmware/AGENTS.md`, "Secure
builds") limits what `cmd` runs: only the read-only console lines `shared/mesh_commands.py`
classes mesh-read are answered, and every other line, including any command an application
registers, gets the one reply `refused: USB only in a secure build`. The refusal replaces the
reply buffer, so `cmore` cannot fetch an earlier command's output after it. On a secure node the
network rename (`wisun name <name>`) and the `fs format` recovery are therefore USB only; the
bare `wisun name` read stays answered, since Wi-SUN advertises the network name anyway and a
rename reads it to tell a node renamed over USB from one that still needs it. The gateway's
rename records a node that refuses the new name and does not hold it as needing the name over
USB, and does not switch the border router while any does. The mock mesh's `secure: true`
scenario option (`secure_demo`) makes a mock node refuse exactly as a secure build. Data-model
writes (`set`) are not filtered: they stay protected by the mesh credential alone.

## Node implementation

The core's implementation is stack-independent, in `firmware/core/`:

| File | Role |
|---|---|
| `node_proto.c/.h` | The gateway protocol: advertisement, registration and its confirmation, the verbs `get`, `fget`, `cmd`, `cmore`, `lget` and `tst`. The device plugs in through `node_proto_hooks_t` (§5.2). |
| `node_contact.h` | When a registration stops being a fact (§3.3); host-tested in `core/tests/`. |
| `coap_server.c/.h` | The node's one CoAP endpoint, `POST /rpc` on 5683 (§5.1). |
| `rpc_frame.c/.h`, `rpc_reply.c/.h` | The `[verb, [args]]` frame parser and the reply builders, transport-free. |
| `data_model.c/.h`, `dm_schema.c/.h` | The CBOR data model behind `get`/`fget`, and the reader of the schema blob an application registers a set from (`TheoryOfOps.md` 5.3). |
| `ota/` | Multicast FOTA receiver, the TFTP client, the image slot's interface, bundles. |
| `coproc_link/` | The link protocol between the main SoC and a coprocessor (`TheoryOfOps.md` 7.2), over `uart_rpc/`. |
| `uart_rpc/` | COBS/CRC framed CBOR RPC over the `uart_hal.h` a port supplies (`runtime/efr32/uart_hal.c` on the reference node). |
| `cbor/` | QCBOR. |
| `net_port.h` | The only way core reaches the network: link state, EUI-64, UDP endpoints. |
| `core_port.h` | What core needs from the image's event loop: post, post-delayed, random, uptime, the log printer (`core_log_vprint`). |

A radio stack implements `net_port.h` in its mesh's node code: `ports/wisun/node/` on the main
SoC's own radio (joining, certificates and the join watchdog stay there), `ports/thread/node/` for
Thread through a coprocessor that runs OpenThread as a full Thread device and proxies UDP
endpoints to the main SoC (`wp2_mg24_app/svc_net.c`); a one-chip node (`dk_mg24`, built with
`nodescale_core`'s `ONECHIP`) runs OpenThread on its own chip and implements the same interface
over it directly (`ports/thread/node/net_thread_ot.c`), with no link. An image that links both
meshes chooses one at boot (`net/net_port_select.c`). No Wi-SUN SDK call appears outside
`ports/wisun/node/`, no OpenThread call, type or header outside the coprocessor's image
(`wp2_mg24_app/`) and the one-chip adapter, and core includes no header it does not own. A radio coprocessor (RCP) image (`wp2_fg25_rcp_wisun`, `wp2_mg24_rcp_ot`) is outside these rules:
it runs no core, and its radio stack is its whole application.
