# Network multiplayer and NAT traversal

fheroes2 network games are host-authoritative and run over GameNetworkingSockets (GNS). Direct connections use
plain UDP and require the host's UDP port to be reachable. For players behind typical home routers, the game also
supports rendezvous-based NAT traversal:

- Players connect outbound over TCP to a small rendezvous server.
- The server exchanges GNS signaling messages and provides STUN/TURN services.
- GNS ICE first tries direct UDP hole punching between the players.
- If a direct route is not possible (for example, symmetric NAT), GNS falls back to relaying encrypted traffic
  through the TURN service on the same server.

The rendezvous server never sees plaintext game traffic; GNS encrypts the peer-to-peer/relayed connection.

## Building with NAT traversal support

NAT traversal requires fheroes2 to be built with networking enabled and with GameNetworkingSockets compiled with
ICE support:

```shell
cmake -B build -DENABLE_NETWORKING=ON
```

When building GameNetworkingSockets from source, configure it with `-DENABLE_ICE=ON`.

## Running a rendezvous server

The repository includes a small Python 3 server that provides room signaling, STUN and TURN on one machine:

```shell
python3 script/network/rendezvous_server.py --bind 0.0.0.0 --signaling-port 24568 --udp-port 3478
```

The server must be reachable by both players. On a public VPS or other internet-facing host, allow inbound TCP port
`24568` and UDP port `3478` in the firewall. A home router behind NAT cannot act as the public rendezvous point unless
its ports are forwarded or it has a public address.

To deny relayed connections and allow only direct peer-to-peer ICE connections, start the server with
`--disable-relay` (alias `--no-relay`):

```shell
python3 script/network/rendezvous_server.py --bind 0.0.0.0 --signaling-port 24568 --udp-port 3478 --disable-relay
```

The server still provides room signaling and STUN, but rejects TURN allocation requests with a `403 Forbidden` error.
Players whose NAT does not allow direct hole punching will then fail to connect instead of falling back to a relay.

For a public server, it is recommended to require TURN credentials:

```shell
python3 script/network/rendezvous_server.py --bind 0.0.0.0 --signaling-port 24568 --udp-port 3478 \
    --username fheroes --password change-me
```

Then configure the same TURN username and password in the game (see below). Without credentials, the server accepts
unauthenticated TURN allocations; only run it that way on a trusted or temporary server. If the server itself is
behind a 1:1 NAT (for example, a cloud instance whose public IP is not assigned directly to its network interface),
pass `--external-address <public-ip>` so TURN relay allocations advertise the reachable address.

## Hosting and joining through the rendezvous server

Interactive mode asks whether to use a rendezvous server. Answer YES, enter the server address (for example
`relay.example.com` or `relay.example.com:24568`) and share the room code with the other players. The default room
code is `24567`; use a different room for each simultaneous game on the same server.

The lobby displays the connected server and room, and shows whether a player's connection is **Direct** (ICE UDP
hole punching) or **Relayed** (TURN). If the rendezvous server cannot be reached or a connection times out, the lobby
shows the failure reason instead of waiting indefinitely.

Command-line examples:

```shell
# Host using the default room code 24567
./fheroes2 --network-host 4_dimensions.fh2m --network-relay relay.example.com \
    --network-name Host --network-auto-start

# Client joining the same room
./fheroes2 --network-join relay.example.com --network-room 24567 \
    --network-name Player --network-auto-start
```

If the server requires TURN authentication, add the credentials on both host and client:

```shell
./fheroes2 --network-host 4_dimensions.fh2m --network-relay relay.example.com \
    --network-turn-user fheroes --network-turn-password change-me --network-auto-start
```

Optional advanced flags:

- `--network-stun <servers>` overrides the STUN server list (default: `<relay-host>:3478`).
- `--network-turn <server>` overrides the TURN server address (default: `<relay-host>:3478`).
- `--network-room <code>` selects the rendezvous room; room codes may contain letters, digits, `_`, `-` and `.`.

The same values can be stored in `fheroes2.cfg`:

```ini
network relay server = relay.example.com:24568
network room = 24567
network turn username = fheroes
network turn password = change-me
```

## Local validation without an external peer

The repository includes a local end-to-end validation script that starts the bundled rendezvous/STUN/TURN server and
fake UPnP/NAT-PMP routers, then runs headless networking tests against the current fheroes2 binary:

```shell
python3 script/network/validate_local.py --fheroes2 ./fheroes2 --map maps/7_deserts.fh2m
```

The binary must be built with GameNetworkingSockets ICE support (`-DENABLE_NETWORKING=ON`, GNS configured with
`-DENABLE_ICE=ON`). The script verifies:

- rendezvous room signaling and STUN binding;
- TURN authentication, allocation, refresh, and an actual GNS connection forced through the TURN relay;
- direct ICE connections with TURN relay denied (`--disable-relay`);
- continuation of an active direct connection when the rendezvous server stops, and signaling reconnect after it
  restarts;
- automatic UPnP IGD and NAT-PMP mapping/unmapping against local fake routers.

This checks the protocol and NAT traversal logic without another machine. It does not replace testing across two
real networks and routers, especially symmetric NAT, CGNAT, and UPnP/NAT-PMP interoperability with specific router
models.

## Automatic player bot

The headless bot runner plays a map through the same order collection, resolution prompt, and battle command paths used
by human players. It does not mutate the world to produce actions. Run it without original game assets:

```shell
./fheroes2 --bot-play maps/7_deserts.fh2m --bot-days 3 --bot-players 2 --bot-seed 12345
```

Options:

- `--bot-play [map]` starts a headless game; the default map is `maps/7_deserts.fh2m`.
- `--bot-days <count>` sets how many game days to simulate.
- `--bot-players <count>` sets how many playable colors are controlled by human bots; the remaining colors are AI.
- `--bot-seed <number>` seeds world generation, bot choices, and prompt answers for repeatable state hashes.

The runner prints the simulated day, submitted order count, answered prompt count, resolved battle count, and final
world state hash. The same run with the same options must produce the same hash. The regression tests
`state.bot.playtest_deterministic` and `state.network.bot_loopback` exercise the local bot flow and a loopback
host/client turn with bot orders and forwarded decisions.

### Multi-process network bot players

A GNS-enabled build can also run each player as a separate process over the real network transport. Start a headless
host and one client process per additional player on the same or different machines:

```shell
./fheroes2 --bot-host maps/7_deserts.fh2m --bot-port 24567 --bot-players 2 \
    --bot-days 3 --bot-seed 12345 --bot-name HostBot

./fheroes2 --bot-join 127.0.0.1 --bot-port 24567 --bot-days 3 --bot-seed 12345 --bot-name Bot2
```

Host options include `--bot-players <count>` (up to the map player count), while clients use `--bot-join
<host[:port]>`. Both support `--bot-days`, `--bot-seed`, `--bot-name`, `--bot-timeout` and `--bot-port`. For 3 or 4
players, launch one host and two or three clients with the matching `--bot-players` count.

The runner script automates local multi-process checks, prints all logs, verifies zero exit codes and compares the
final state hash across every process:

```shell
python3 script/network/run_bot_players.py --fheroes2 ./fheroes2 --map maps/7_deserts.fh2m --players 2 --days 3
```

Client reconnects and fault injection are supported by both the CLI processes and the script:

- `--bot-drop-turn <n>` drops the client transport before submitting orders for turn `n`; the client reconnects with
  its reserved slot/token and resubmits the orders the host requested on resume.
- `--bot-drop-decision` drops the client transport before answering its first forwarded resolution prompt; the host
  resends the pending prompt after the reconnecting client syncs.
- `--bot-live-moves` makes join clients submit hero movement orders one at a time as host-authoritative live moves
  (including queued management orders as the live-move prefix), with `--bot-live-delay-ms` controlling the delay
  between moves. In live-move mode the bot re-plans after each acknowledged host state update, so a hero that stops
  after a map action continues using its remaining movement points instead of ending its turn early. The bot host
  always uses this adaptive live-move loop for its own heroes and processes live moves from manually playing UI
  clients while waiting for orders. The bot management phase also hires available heroes (for example after the last
  hero dies) before spending gold on troops. The Python runner exposes these as `--live-moves` and `--live-delay-ms`.

### Self-testing with one manual UI and one bot side

Use a GNS-enabled build (for example the macOS bundle executable) to practice either UI side without another person:

- Play the host UI manually while a remote bot player joins:

  ```shell
  ./fheroes2 --network-host maps/4_dimensions.fh2m --network-port 24567 \
      --network-name Host --network-auto-start

  ./fheroes2 --bot-join 127.0.0.1 --bot-port 24567 --bot-name Bot \
      --bot-days 20 --bot-live-moves --bot-live-delay-ms 400
  ```

  The bot joins the real lobby, marks itself ready, answers forwarded prompts and battles, and submits live hero
  movements with delays so you can exercise host UI, town dialogs, animations and network updates while it plays.

- Play the remote client UI manually while a bot hosts:

  ```shell
  ./fheroes2 --bot-host maps/7_deserts.fh2m --bot-port 24567 \
      --bot-players 2 --bot-days 20

  ./fheroes2 --network-join 127.0.0.1 --network-port 24567 \
      --network-name Player --network-auto-start
  ```

  The headless bot host resolves turns, plays its own orders, and processes your client's live moves, prompts and
  interactive battle exchanges.

Note: `maps/7_deserts.fh2m` is used by headless bot tests where player slots are promoted directly; its map
metadata only allows one human player, so use a map such as `maps/4_dimensions.fh2m` for UI network games.

Bots are still headless: they drive the protocol, order, prompt and battle paths, not rendered UI clicks. They are
therefore useful for testing one manual UI side against automated play and for reproducible state-hash checks, while
rendered modal/UI interactions should also be covered by scripted UI tests or manual smoke checks.
- `--bot-drop-turn` / `--bot-drop-decision` on `run_bot_players.py` apply the corresponding fault to every client.

The host waits for every client to verify each authoritative state hash before starting the next turn; any mismatch
is reported to the host, triggers the resync path, and makes the runner exit nonzero. This can also be run across
machines by replacing `127.0.0.1` with the host's address (and forwarding the selected port).

Bot hosts enable a PvP-only manual battle policy: battles are interactive/manual only when both the attacker and the
defender are human-controlled players (for example a player hero attacking another player's hero or castle). Battles
against AI players or neutral monsters are auto-resolved. Tested by `state.network.bot_manual_pvp_policy`.

## Traffic compression

Network protocol version 21 compresses protocol payloads of at least 4 KiB with zlib at a fast compression level
(`1`) when the compressed result is smaller than the original payload. This primarily reduces the size of full
world-state snapshots, live AI/world updates, reconnect state, and resolution prompts that embed world state. Small
messages such as turn orders, live move requests, and battle commands are sent uncompressed. Incompressible payloads
fall back to the uncompressed form.

The receiver validates the compressed and decompressed sizes against the protocol payload limit before accepting a
message. GNS encryption and fragmentation still apply to the compressed wire payload.

## State hash verification and resync

Every authoritative `WorldState` message carries a monotonic revision and a hash of the authoritative game state.
The hash excludes local presentation fields such as the selected player and focus so host and clients can compare the
same canonical state. After applying a snapshot, each client computes its local hash and sends a `StateHashReport`
back to the host.

- Matching reports are counted and stale revisions are ignored.
- A mismatch is logged by the host and triggers an in-session full-resync snapshot to that client only.
- The client enters a resyncing state that blocks new orders, live moves, decisions, and battle commands, clears
  pending live-move previews and deferred snapshots, applies the authoritative snapshot, and reports its new hash.
- After three consecutive mismatches for the same peer, the host records a resync failure and disconnects that peer
  through the normal reconnect/reserved-slot path.
- Reconnecting clients receive the wrapped world-state snapshot with revision and hash metadata, so the resume flow
  uses the same verification path.

Network battle results are also forwarded for auto-resolved battles: the owning client receives the streamed battle
trace and result, replays them locally and shows the standard battle summary dialog. Planned hero move previews are
re-anchored to the authoritative hero position whenever a world snapshot or live move advances that hero while the
local player is still collecting orders. Allied hosts watch an authoritative remote battle through the single active
battle Arena rather than creating a second spectator Arena.

During a simultaneous human turn, hero movement is streamed as host-authoritative live moves, and each player's
remaining submitted order batch is applied as soon as it arrives instead of waiting for every player to submit and
then resolving all batches in one final pass. Management/toggle batches also apply while the host is still collecting
its own orders; hero actions and interactive resolutions are deferred until the host enters the end-of-turn wait or
final pass so they cannot block active order collection. While the local player is actively collecting orders, visible ally live-move
animations are interruptible: normal playback shows the ally's movement, but any local key or mouse input immediately
ends the preview and applies the authoritative movement state so local input remains responsive. Management actions
taken during order collection (castle construction, recruitment, hero/town army transfers, artifact/army state changes,
marketplace trades and dismissals) are streamed and applied as host-authoritative live orders as soon as they happen,
so other players see castle visuals and right-click hero information update without waiting for End Turn. Clients keep
their pending management preview until a matching `LiveOrdersAck`, and the host filters already-applied live order IDs
from the final batch so an action is neither forgotten during another player's update nor applied twice.

While sleeping/waiting after ending the turn, visible remote/AI movement follows with the camera until the local player
manually pans the camera (mouse drag, map-edge scrolling, arrow hotkeys or radar clicks), which disables automatic
following for the rest of that sleeping phase. Movement in fog is never followed. Camera panning, waiting-screen UI
panels/icon buttons, radar, status, system/kingdom inspection hotkeys and heroic-next selection remain responsive while
sleeping; turn-mutating buttons are ignored. Follow/pan state resets at the next turn start.

When a client submits a remote live hero move, the green path arrows remain visible and the waiting text/indicator shows
that the move is queued until the host starts it, instead of flickering between preview updates. `TurnStart` is sent on
the same reliable ordered control channel as the new-day world snapshot so sleeping clients apply the first state of the
new day before beginning their turn. Lobby team numbers cycle forward with left click and backward with right click.

The host still waits for every human player to end their turn before advancing the day and running AI turns.

Lobby team assignments are also applied on clients when the host broadcasts lobby state, so allied visibility and
movement/animation presentation match the host's teams on every connected client.

The protocol version is 21. The headless loopback tests verify:
- `state.network.state_hash_resync`: initial matching reports, forced client-world corruption, host-triggered resync
  recovery, and repeated failure leading to a disconnect.
- `state.network.state_hash_resync_pending_decision`: desync recovery while a resolution dialog is pending.
- `state.network.state_hash_resync_spectator`: spectator hash reporting and resync recovery.
- `state.network.eager_order_resolution`: submitted order batches apply on arrival in order, safe-only background
  resolution defers mixed/hero-action batches, and the final pass skips already-applied batches.
- `state.network.live_management_sync`: management actions stream as live orders in both host-to-client and
  client-to-host directions, survive until host acknowledgement and are filtered from the final order batch.
- `state.decision.diplomacy_monster_join`: verifies a Diplomacy-paid neutral monster stack joins the hero through the
  normal resolution decision path, deducts gold and removes the monster.

`script/network/install_gns.sh <prefix>` builds and installs the pinned GameNetworkingSockets source with ICE support
for local or CI network runs.

## Reconnecting to an in-progress game

If a client loses its connection during a network game, it automatically tries to reconnect and resumes the same
player slot and color. The host keeps the disconnected player's assignment reserved and resends the current
authoritative world snapshot, turn status, pending resolution dialogs, and manual-battle trace/turn state. The host
waits for the disconnected player to return instead of treating the game as ended.

The client stores its reconnect token and endpoint details in `fheroes2.cfg`, including STUN/TURN settings and
whether the player was a spectator. If the game process exits unexpectedly, the next launch shows a `Resume the
last network game as ...?` prompt. Choosing YES reconnects to the saved endpoint/room with the saved player name
and slot; choosing NO clears the stored reconnect session. Joining manually with the same endpoint, room, player
name and port also reclaims the reserved slot. Stale tokens from an ended game are discarded, and a rejected expired
token falls back to a fresh join. Spectators reconnect through the same token flow; when they return during an
interactive battle, the host resends the battle view, setup, and recorded trace entries so playback resumes.

While the host is waiting for a disconnected player it shows `Press ESC to manage disconnected players.`. Pressing
ESC opens a dialog with three choices:

- **KEEP WAITING** — keep the slot reserved for the player to reconnect.
- **REPLACE WITH AI** — drop all currently disconnected players, permanently revoke their reconnect tokens, and
treat their kingdoms as computer-controlled for the rest of the game. If the host was waiting for orders, it can
continue the turn immediately; if waiting on a resolution dialog or manual battle turn, that player's pending
action falls back to automatic resolution.
- **END GAME** — leave the current network game.

While a player is disconnected, the host can continue saving or quick-saving the game from the network waiting
screens whenever no resolution or battle is in progress. The host also automatically saves the game when a joined
player disconnects during an active game and displays a short `Game auto-saved.` notice while waiting for orders; if
the disconnect happens mid-resolution or mid-battle, the autosave is deferred until that resolution or battle
finishes so the saved state is consistent. Autosaves rotate the previous `AUTOSAVE` copy to `AUTOSAVE_PREVIOUS`,
and save files are written through a temporary file before replacing the destination so a failed save does not
corrupt an existing save.

## Recovering after host loss

Clients keep a local recovery copy of the latest host-authoritative world state. The file is written as
`NETWORK_RECOVERY.savm` in the save directory at the start of each client turn, and again when the host closes or
the connection is lost. If the host closes the game, or the client cancels reconnecting with ESC, the client offers
to host the recovered game.

A recovered host opens the network lobby from that recovery save and reuses the previous direct host port or the
same rendezvous server and room, so other players can join the recovered session. Clients reconnecting with tokens
from the old host are accepted as fresh lobby joins and automatically mark themselves ready. The host can reassign
missing player slots (for example to AI where the map allows it) before starting the recovered game. In direct mode,
if the new host is on a different address, share the new host address and port with the other players.

Recovery continues from the latest authoritative snapshot the client received. If the host was lost during a
resolution or battle, any uncommitted actions from that in-progress phase are not present in the recovery copy.

## Direct connections

Without `--network-room` (or when answering NO to the rendezvous prompt), the existing direct mode is used. When
hosting directly, fheroes2 automatically attempts to create a UDP port mapping on the local router using UPnP IGD or
NAT-PMP:

```shell
# Host: automatically maps UDP port 24567 when UPnP/NAT-PMP is available
./fheroes2 --network-host 4_dimensions.fh2m --network-port 24567

# Client
./fheroes2 --network-join 203.0.113.10:24567
```

On success, the host lobby shows the port mapping method (`UPnP` or `NAT-PMP`), the mapped external port, and the
public IP address when the router reports it. The mapping is removed when the host closes the game. If the router
does not support UPnP/NAT-PMP or the port cannot be mapped (for example, behind CGNAT), the host lobby reports the
mapping error; port forwarding or the rendezvous server mode above can still be used. Manual port forwarding or a
virtual LAN tool such as Tailscale or ZeroTier also works.
