# Internet play

Netplay today is a LAN protocol: a guest finds the host by broadcast, connects
straight to its address, and trusts whatever arrives on five ports. Playing
over the internet needs three things it does not have: a way for two devices
behind home routers to reach each other, a way to know the other device is the
one the player meant, and a transport that copes with a link ten times slower
and far less steady than house WiFi. This is the plan for those, the decisions
taken so far, what a first measurement showed, and the test plumbing that will
tune it.

Status: design. Branch `feat/internet-play` (v1.1.0 + `feat/rollback`) carries
the measurement tools - `testing/rollback/delaylink.c` and the input-delay
report in `testing/devbridge/device/check.sh` - and the rollback fix the
measurements found. Nothing below the "Measured" section is built yet.

## Measured: is it viable?

Yes. On 2026-11-17 two TrimUI Bricks on NextUI and Netplay v1.1.0 played over
Tailscale, one on house WiFi and one on a phone's cellular hotspot (public
addresses 158.120.x and 172.56.x, so every packet crossed the internet).
Tailscale is only the smoke test: it supplied the NAT traversal so the existing
protocol could be measured unchanged. It is not the plan.

**The path.** Tailscale punched straight through on the first try, no relay:
neither side's NAT varies its mapping by destination, and the house router
offers UPnP and NAT-PMP. Round trip 103-109 ms at best, 160-175 ms on average,
spikes to 400 ms, no loss - once WiFi power save was off on both devices.
With it on: 110-980 ms and 5% loss. `iw dev wlan0 set power_save off` works on
the Brick (unlike the H700's 8821cs, see the H700 notes); internet play must
turn it off.

**Every game played in sync**, with the shim's existing lockstep and paired
cores, but at an input delay nobody would accept:

| Game | Engine | fps | stalls | input delay played |
|---|---|---|---|---|
| River City Ransom | FCEUmm, shared screen | 58.2 | 3.4% | 13 frames, 217 ms |
| Street Fighter II | Snes9x, shared screen | ~54 | 12% | 12 frames, 200 ms |
| Streets of Rage 2 | PicoDrive, shared screen | 57.0 | 5.6% | 11 frames, 183 ms |
| Tetris | paired Gambatte | 59.1 | 2.0% | 20 frames, 333 ms |
| Super Mario Bros. Deluxe | paired Gambatte | 57.9 | 4.0% | 14 frames, 233 ms |
| Mario Kart: Super Circuit | paired mGBA | 59.4 | 1.5% | 14 frames, 233 ms |

The session was armed at delay 5. The shim measures the link at the handshake
and raises the delay to cover it ("measured link raises input delay to 13"),
which is why fps and stalls look like a LAN's: the lag went into the delay,
where those numbers cannot see it. The harness now reports the delay played
(see [Test plumbing](#test-plumbing)).

**Rollback** (`feat/rollback`, merged here) did not hold on this link. At the
app's delay 2 for WiFi it predicted 3-4 frames ahead with room to replay only
1-3 (River City Ransom: a frame costs 5.1-5.9 ms on the NextUI Brick, against
2.1 ms measured on spruce's), stalled 41% of frames, and handed over to
lockstep within 30 s. At delay 5 it stalled 7-9% and still handed over within
a minute. Handing over exposed a real bug: fceumm and picodrive sessions then
desynced at every check, resyncs included, because those cores' loads leave
sound state outside the save, rollback's replays make it differ between the
devices, and lockstep went back to comparing whole states. Fixed on this
branch (`f76d1fa`): a session that agreed rollback with game-memory checks
keeps them.

**A link to test against without a phone.** The Bricks' kernels have TUN but
no netem, so `testing/rollback/delaylink.c` is a small TUN-over-UDP tunnel that
holds each packet for a base delay plus exponential jitter and never lets one
overtake another. Run on both devices on house WiFi, its defaults measured 115
/ 168 / 380 ms against the cellular 105 / 165 / 400. Its spikes are smoother
than the real link's (lockstep Street Fighter II stalled 0.6% on it against 12%
on cellular), so it flatters lockstep; jitter bursts are a planned addition.

On that simulated link, with the rollback fix:

| | delay played | fps | stalls | in sync |
|---|---|---|---|---|
| Lockstep | 15 frames, 250 ms | 60 | < 1% | yes |
| Rollback at delay 5 | 5 (83 ms) for 30-60 s, then lockstep at 13-15 | 55-56 | 7-9% | yes |
| Rollback at delay 2 | 2 (33 ms) for < 30 s, then lockstep at 15 | 48-51 | up to 43% while on | fceumm/picodrive desynced before the fix |

## The player's view

Two new entries, beside the existing ones:

- **Host over Internet.** The device registers a room with the rendezvous
  server and shows its code: a four-digit room number and an eight-button
  passkey, both made up on the device. It waits for a guest, then behaves as an
  armed host does today.
- **Join over Internet.** The player enters the room number with the D-pad,
  then the passkey with the buttons, as the host's friend read them out. The
  device finds the room, proves it knows the passkey, connects, and is an armed
  guest.

Everything after arming - game launch, invitations, the quick menu, session end
- is unchanged for the player.

## Pairing: room number and passkey

**Decision (2026-11-17):** a 4-digit room number to find the session and an
8-symbol passkey to secure it, both generated on the host, never chosen by a
player. Left to themselves players would pick 1111 and press A eight times.

**Room number: 4 digits, public.** It only tells the rendezvous server which two
devices to introduce, and the server sees it, so it carries no secrecy. 10,000
numbers are plenty for rooms that live minutes: the host picks one at random,
the server refuses one already in use, the host draws again. A room expires 10
minutes after it is made if nobody joins, and when the session ends.

Why separate from the passkey: if the room were derived from the passkey, the
server (or anyone who saw a room number go by) could try all 16.7 million
passkeys offline against it. Keeping the public part public and the secret part
secret is what lets the secret be short.

**Passkey: 8 presses from 8 symbols, 24 bits.** Up, Down, Left, Right, A, B, X,
Y. Not L/R, which the entry screen needs for delete and confirm; not Start and
Select, which the menus already own; no chords or diagonals. Three bits a
press, 16.7 million passkeys. The host shows them as button icons so they can
be read aloud ("up, up, A, left, B, ...").

**Is 24 bits enough?** Only because of how it is used. The passkey goes through
a password-authenticated key exchange (below), so an attacker cannot test
guesses offline - not from a captured handshake, not as the server. Each guess
costs a live attempt against the host, and the host allows 5 before it closes
the room and draws a new code. That is a 1 in 3.3 million chance per room,
for a session that lasts minutes. Used directly as an encryption password,
24 bits would fall to a laptop in seconds; the key exchange is what makes it
short enough to type.

If later evidence calls for more margin, a 10th press adds 6 bits; the room
number never needs to change.

## Security

**What needs protecting.** Not the game - inputs and save states are worth
nothing to anyone. The devices: Netplay runs as root, and the shim and broker
accept save states, core manifests and game invitations (which start a game,
running a launcher script) from whoever is connected. On a LAN that is the
household; on the internet it must be exactly the paired device, and nothing
from anyone else may reach a parser.

**Key exchange: CPace over X25519.** Both devices turn the passkey into a
shared session key. CPace is the balanced PAKE the IRTF's CFRG recommends (an
Internet-Draft): hash the passkey and the
room's session id onto the curve (Elligator 2), exchange one ephemeral point
each, and derive the key from the shared point and the transcript. A wrong
passkey gives a different key, which shows as a failed first message; no
information about the passkey leaks either way. Monocypher (one C file,
CC0 / BSD-2, small enough to vendor beside the shim) has X25519,
Elligator 2, BLAKE2b and ChaCha20-Poly1305; CPace on it is about 100 lines.
SPAKE2 would do as well; CPace needs no fixed extra points.

**Every datagram sealed.** ChaCha20-Poly1305 with per-direction keys from the
exchange, the nonce a 64-bit packet counter carried in clear, and a 16-byte
tag: 24 bytes a packet. A packet that fails its tag, or repeats or falls behind
a 64-packet replay window, is dropped before any Netplay code sees it. Cost on
a Cortex-A53: a few microseconds for an input packet.

**Verification** is knowing the passkey. There are no accounts. An optional
extra: both screens show two symbols derived from the session key, which match
unless something sits in the middle.

**What the rendezvous server sees:** room numbers, the devices' public
addresses, and the key-exchange messages, which reveal nothing about the
passkey. It cannot join a session or read one. It can refuse service, which
nothing can prevent.

**Lockout.** The host counts failed exchanges per room and passkey: 5, then
the room is closed - the host stops registering it, so guests find no room -
and only a new code opens another. The count is kept for the whole armed
session in a small file under /tmp named by a hash of room and passkey
(`shim/inet.c`, `np_room_id`), because the broker and every game are separate
processes and each pairing starts a fresh pipe; a guest that proves the
passkey takes its attempt back, so a real guest's reconnects cost nothing.
Until 2026-11-21 the count lived in the pipe and restarted with every pairing,
so a wrong guest could keep guessing one pairing at a time. When the room
locks, the broker leaves a `room-closed` marker in the state directory and
the app ends the session and says "Room closed: too many wrong passkeys.
Host again for a new code." (decided 2026-11-22: no new code drawn by
itself; guests still see only "no room"). The Worker limits joins per
address (60 a minute), not per room, so a flood from many addresses can
still use up the real guest's five; that is a refusal of service, not a way
in, and a per-room cap would only be another way to refuse it (accepted,
2026-11-22).

## Reaching the other device

**Rendezvous (signaling) server: required.** The one piece of infrastructure
Netplay must run. A small HTTPS or WebSocket service: the host opens a room,
the guest asks for it, and the server relays a handful of opaque messages
between them (key exchange, address candidates) until they connect directly.
It holds no state beyond live rooms. This replaces the LAN broadcast (55438)
for internet sessions; LAN play keeps broadcast.

**Built (2026-11-17): `tools/rendezvous/rendezvous.c`.** Simpler than the
above: it never relays key exchange messages, only address candidates. Text
lines over TCP (default port 55440), one exchange per connection:

    client: NETPLAY-RDV 1 / HOST <room> <purpose> <token> | JOIN <room> <purpose>
            CAND <ipv4> <port> (1-4) / END
    host  <- OK waiting, then PEER ... END when a guest arrives
    guest <- PEER ... END at once, or ERR noroom | taken | full | bad

Each device offers its own candidates: its STUN mapping (asked from the
session's UDP socket) and its interface addresses (VPN tunnels skipped). The
server needs only to be reachable and never sees game traffic or the passkey.
The guest sends HELLO to every candidate, the host knocks on every one, and
the path whose handshake answers first is kept - the LAN candidate is what
pairs two devices behind one router, which does not hairpin UDP. A host keeps
its room held for as long as it serves, registering again every 25 s (the
new registration replaces the old before the old closes, so there is no gap,
and the STUN refresh keeps its mapping alive); a guest retries a missing room
for 15 s. One room carries two pairings: purpose `broker` for arming and
`game` for each game. An introduction does not free the room: it stays its
host's token's for 35 s, long enough to pair and register again, so a device
that only knows the number cannot take the room while the passkey is being
tried (both servers; before 2026-11-21 a join released it at once).

**Arming over the internet (app).** `ctl host internet` generates the room
and passkey on the device and arms; its broker serves the core manifest
exchange to internet guests over inet (UDP 55439, `app/internet.c`) instead of
the LAN listener. `ctl join internet ROOM PASSKEY` runs the same exchange
(`NS_compatSyncFd`) over the encrypted path. Both write `transport=enet`,
`inet_room`, `inet_passkey`, `inet_rendezvous` and `inet_stun` into the session
for the game, which pairs again under purpose `game`. Settings:
`ctl set rendezvous HOST:PORT`, `ctl set stun HOST:PORT` (default Cloudflare).

First run (house WiFi host, cellular guest, server on the host Brick reached
over Tailscale only for the TCP registration): the guest armed in 6.6 s,
punching to the host's public address; RCR then played in sync (55 fps,
8-9% stalls, delay 11-20) and Tetris linked (3368 link exchanges, 140 paired
checkpoints agreed, 11-12% stalls, delay 10-15). Not yet over the path:
invitations and the session-end signal, which still go to a LAN address.

**STUN: required, can be public.** Each device asks a STUN server what address
the internet sees it as. Testing uses the free public ones -
`stun.l.google.com:19302` (and `stun1`-`stun4`) and `stun.cloudflare.com:3478`
- which need no account and offer no relay. They promise no uptime and see
each device's public address, so a release keeps them only as a fallback
behind one the rendezvous host runs (coturn).

`testing/internet/stunprobe.c` asks several servers from one socket and says
whether the NAT keeps one mapping for every destination (hole punching works)
or varies it (symmetric: TURN needed). On 2026-11-17 both Bricks on house WiFi
got answers from Google (~40 ms) and Cloudflare (8-17 ms), one mapping across
both, and their local port preserved.

**Hole punching via ICE.** Each device gathers candidates - LAN address,
STUN-learned public address, relay address - the two exchange them through the
rendezvous server, test pairs, and keep the best that answers. libjuice (plain
C, MPL-2.0, no GLib) does this and ships a minimal STUN/TURN server. The
smoke test's two networks punched directly; carrier-grade NAT on some mobile
networks will not.

**TURN relay: the fallback.** For pairs that cannot punch, both send through a
relay. Gameplay costs it almost nothing - inputs are ~60 packets a second of a
few dozen bytes - but state transfers (a PlayStation state is 4.4 MB) are what
would cost bandwidth. Optional for a first version; required before it can be
called reliable.

Built on Metered (`shim/turn.c`, host only). Logins (2026-11-21): the Worker
hands each host one of its own, made for 6 h and given out once, instead of
the single login every host shared, cacheable for an hour, which anyone who
asked could keep using against the app's quota. Metered takes up to 2
minutes to accept a new login and cuts one off mid-game when it expires, so
the Worker's TurnPool makes three ahead (topped up after each taken and by a
2-hourly cron) and hands one out only while 3 h of it remain (shortened from
24 h / 12 h on 2026-11-22: a leaked login dies sooner). A cold pool answers
"no relay" once; the host asks again 5 minutes later. Since 2026-11-22 a
login goes only to a host whose room is registered under its token right
now (`TURN <room> <purpose> <token>`), so asking for one takes holding a
room; for that the Worker answers a new registration WAIT at once instead
of holding it, and the host asks for its login before the next, held,
request carries the relay address. What a login can relay is still bounded
only by the app's whole quota - Metered has no per-login limit.

**Keepalives.** A NAT forgets an idle UDP mapping in about 30 s. Menus, pauses
and long transfers must keep a packet going every few seconds (ICE's consent
checks do this).

**IPv6.** Many home connections have it, often with no NAT at all, which makes
direct connection nearly certain. Every socket in Netplay is `AF_INET`; ICE
gathers v6 candidates if the transport accepts them. Later, not first.

## Transport: one encrypted UDP flow

Hole punching yields one UDP address pair. Netplay today uses TCP and UDP on
55437, TCP on 55439, and UDP on 55440 and 55441, and TCP does not punch
reliably. So an internet session carries everything in one flow:

```
shim / broker / app
  |-- inputs and hashes: unreliable, 3-entry redundancy (today's UDP path, unchanged)
  `-- states, control, manifests, invitations, session end: reliable channel
        |-- ENet  or  KCP   (chosen per session: the comparison below)
encrypted datagram pipe (CPace key, ChaCha20-Poly1305, replay window)
one hole-punched UDP flow (ICE, STUN, TURN fallback)
```

**The reliable channel is where ENet and KCP compete.** Inputs already have
their own loss handling (each datagram carries the last three) and stay as raw
datagrams under either.

- **ENet** (vendored in `cores/drastic-wifi/src/radio/enet/`, used today by the
  DS radio): channels, reliable and unreliable sequencing, fragmentation,
  bandwidth throttling. It owns its socket, so it reaches the pipe either
  through a small patch to the vendored `unix.c` send/receive, or over a local
  socketpair.
- **KCP**: an ARQ protocol and nothing else - the application supplies an
  output callback and feeds received datagrams in - so it sits on the pipe
  directly. Tuned for latency over bandwidth (`nodelay`, short intervals, fast
  resend), at some cost in retransmitted bytes.

**Session setting `transport=lan|enet|kcp`.** `lan` is today's TCP+UDP and
stays the LAN default. The other two run the same shim over the pipe, so the
harness can run identical games through each.

**What has to change in the existing code** (found reading `shim/netlink.c`,
`app/netsetup.c` and `app/broker.c`):

- `netlink.c` connects TCP to the host and opens UDP beside it. Both become
  channels of the one flow.
- `drain_udp()` accepts a datagram only from the TCP peer's address and its
  advertised port. Through NAT the port is rewritten, through TURN the address
  is the relay's. The peer becomes "whoever holds the session key", which the
  pipe has already checked.
- The broker's manifest and compatibility exchange (55439), session end
  (55440) and invitations (55441) move onto the reliable channel.
- State transfers must be cut to the path MTU (~1200 bytes safe), and
  compressed; uploads from home connections are slow, and a desync recovery
  will take longer than on a LAN.
- `NS_localIP()` takes the first IPv4 address in `ip addr` order. With
  Tailscale running that is `tailscale0`, so status lines name the Tailscale
  address and the invitation same-subnet check compares against the wrong
  network. Internet sessions do not use it; the LAN path should prefer the
  interface on the default route.
- WiFi power save off for the whole session, on every device that allows it.

### ENet against KCP: first measurements (2026-11-17)

`shim/test/relcheck.c` runs both libraries under one workload through the
pipe (see its header): 60 Hz inputs outside the library, a control message
every 100 ms echoed back, and states of 14 KB, 700 KB and 4.4 MB timed to an
intact acknowledgement. `testing/internet/relmatrix.sh` runs configurations
between two devices and tabulates them; `REPEAT=n` repeats each, which this
link needs. Two Bricks on house WiFi, through delaylink's 165 ms profile.

**The libraries' defaults are both wrong for this.** KCP's fast mode
(congestion control off, 1024 segments in flight) flooded the WiFi: 35-67%
of input datagrams lost, up to 7x the payload on the wire. ENet lost almost
no inputs but queued a whole state ahead of every later control message -
it keeps one outgoing queue per peer, so its channels do not separate them -
and moved 4.4 MB at ~80 KB/s even on the LAN. Turning KCP's congestion
control on protected inputs and control (control p50 208 ms during a
transfer, against 191 idle) but collapsed its throughput: 700 KB in 25 s, and
4.4 MB did not finish in 120 s.

The two best on that profile, four runs each (the spread is the result -
single runs mislead; and see below: real cellular ranked them the other way):

| | 14 KB | 700 KB | 4.4 MB | wire | control during transfers, p50 / max | inputs lost |
|---|---|---|---|---|---|---|
| KCP: window 64, congestion control off, no fast resend, 64 KB chunks | 0.27-0.71 s | 5.2-11.6 s | 38-65 s | 1.22-1.41x | 0.3-0.6 / 1.5-4.1 s | under 1% |
| ENet: 64 KB chunks | 0.29-0.67 s | 7.8-12.7 s | 44-73 s | 1.37-1.47x | 1.0-1.4 / 3.1-5.8 s | under 0.2% |

KCP with a small fixed window is ahead on state time and on how long control
waits; ENet loses fewer inputs. ENet with 16 KB chunks was far worse in its
one run (700 KB in 30 s, 4.4 MB timed out, 7.5% of inputs lost); a 1 MB/s
ENet bandwidth limit changed nothing.

**What this does and does not say.** delaylink drops nothing, so the 22-47%
extra on the wire is retransmission of packets that were only late: both
libraries' timers misjudge a link whose round trip swings 105-380 ms. Its
jitter is also per packet with no overtaking, so a burst waits for its
slowest packet; a real cellular path is limited more by bandwidth than by
that, so this profile probably understates bulk throughput. The numbers rank
configurations on this profile; they need confirming on a real cellular link
before a default is picked.

**What it means for the design already:** a 14 KB state (fceumm) takes about
a third of a second and a 700 KB one (picodrive) 5-12 s; a 4.4 MB PlayStation
state takes about a minute, so over the internet PlayStation either syncs by
delta only (the shim's block deltas already cut Crash Team Racing's resync to
16 KB) or is not offered. States go in chunks paced by the library's queue -
never whole - so control is not stuck behind them. Inputs stay outside the
reliable library, which is what kept them intact once KCP's flooding stopped.

**On a real cellular link the order reverses (later the same day).** The
purple Brick on the phone's hotspot (cellular, 172.56.x, its NAT one mapping
per socket for every destination) and the other on house WiFi
(158.120.39.141), paired by a hole punch of our own: each side asked
Cloudflare's STUN server from its relcheck socket, the test script handed
each the other's address (`relpair.sh ... punch`), both sent at once. It
connected directly on every attempt, 7 of 7, with no relay. Idle round trip
115 ms median. Three runs each:

| | 14 KB | 700 KB | 4.4 MB | wire | control during transfers, p50 / max | inputs lost |
|---|---|---|---|---|---|---|
| ENet: 64 KB chunks | 0.13-0.14 s | 1.6-2.4 s | 11.7-13.1 s | 1.24-1.26x | 218-226 / 625-1457 ms | none |
| KCP: window 64, congestion control off, no fast resend, 64 KB chunks | 0.14-0.20 s | 2.2-6.9 s | 15-36 s | 1.24-1.32x | 136-354 / 620-2466 ms | none |

ENet with chunked states is faster, steadier from run to run, and its control
messages wait less in the worst case; KCP's control median is sometimes lower.
Nothing was lost in either. A 4.4 MB state in about 12 s is ENet's 64 KB
protocol window over this round trip, so its throughput ceiling is now the
window, not the link.

**delaylink misranked them.** Its per-packet exponential jitter with no
overtaking makes every burst wait for its slowest packet and swings the round
trip far more than this cellular link did (105-380 ms against 115 ms with a
p95 near 150), which punished ENet's timers hardest. It is still the right
tool for checking that things work at a high round trip with no phone; it is
not yet a tuning tool. Before ranking anything on it again, its jitter needs
modelling on measured paths (bursts and slow drift, not independent
per-packet draws) and checking against a run like this one.

### netlink over ENet (transport=enet, `shim/inet.c`)

Built as the plan above has it, with one simplification: netlink's protocol
is untouched. `Inet_connect()` pairs through the pipe (STUN and a knock when
there is a peer address), connects ENet on the same socket, and hands the
worker one end of a socketpair in place of its TCP connection; a bridge
thread carries that stream over ENet's reliable channel. Input and hash
datagrams keep their own redundant path, sealed beside ENet, through the
same token check as on a LAN. `shim/test/inet.sh` pairs two harnesses on
loopback in `make test`.

**First real game, 2026-11-17.** River City Ransom, house WiFi and the
phone's cellular hotspot; armed over Tailscale (the broker still speaks only
LAN), then played over our own path: `testing/internet/inetplay.sh` added the
inet lines and stood in for the rendezvous server. Both shims got their STUN
mapping, the host knocked, the pipe paired on the first attempt, ENet
connected, netlink measured the link and agreed delay 9. 5790 frames, every
checkpoint agreed. Once the stream went silent for 5 s; netlink dropped,
re-punched, re-paired and resynced in half a second and play went on.

But play was poor: 15-33% of frames stalled in some 10 s windows, the longest
stalls 1-2 s, against 3.4% for the same game over Tailscale's TCP that
morning. The cause is in the logs: cellular loss came in bursts longer than
the three copies each input datagram carries, 295 inputs had to be asked
for again, and the request and the resend both cross the ENet stream - whose
retransmission backs off far more than TCP's (ENet doubles its timeout from
a round trip plus four deviations; Linux TCP retries from about 200 ms). The
5 s silence was the same thing at its worst.

**Fixed the same day:** internet sessions carry 8 entries per input datagram
instead of 3, and ask for a lost input by sealed datagram - repeated every
100 ms until it arrives, answered by datagram with up to 32 frames - with the
stream request kept as a backstop. Under netem burst loss on loopback (~10%
in runs of ~11 packets, `shim/test/inet.sh`) the old build ran 865 of 1200
frames with 582 stalled and failed; the new one 1082 with 147. The same game
over cellular again: no disconnect, 53.6 fps, 12% of frames stalled (longest
67), against 49.8 fps, a reconnect and windows of 15-33%. It still asked for
245 inputs, but with 8 copies only 1.8% of datagrams were lost the worse way
round: the shim asks on the first frame an input is late, so most requests
were for inputs still in flight. What stalls now is cellular jitter beyond
a 150 ms delay - a matter for the delay and for rollback, not the transport.

**The 5 s silence was a deadlock, not ENet.** netlink's worker blocks writing
into its stream and reads only between writes, and the bridge blocked
writing ENet's deliveries into the same socketpair the other way. Small
frames fill a unix socket's buffer fast (each costs ~1 KB of it), so with
both directions full each side waited on the other until a 5 s write timeout
dropped the session. The bridge now queues and never blocks. A flood test in
`shim/test/inet.sh` (3000 link packets each way in one frame) reproduces the
old failure's exact log signature and passes with the fix. Over inet an
authenticated datagram also counts as the peer being alive, and ENet's own
peer timeout (now 15 s) is what ends a session whose link is really gone.
ENet's retransmission backoff itself has no cap without editing ENet; with
inputs off the stream and the deadlock gone it has not mattered since.

**Three games over cellular with every fix (2026-11-17).** No session
dropped; all checkpoints agreed.

| game | delay played | fps | stalls (host / guest) | longest |
|---|---|---|---|---|
| Street Fighter II | 9 frames, 150 ms | 52.8 | 14.0% / 11.9% | 61 |
| Streets of Rage 2 | 10 frames, 167 ms | 53.5 | 12.5% / 10.4% | 47 |
| River City Ransom | 20 frames, 333 ms | 56.7 | 6.3% / 4.7% | 41 |

River City Ransom's 20 frames is the handshake's doing, not the link's: each
side times three round trips and takes the maximum, and both adopt the
higher proposal. The guest's three were 135, 135 and 314 ms, so one spike
set 333 ms of lag for the whole session. Its low stall share is that lag,
not a better link. The other two measured 110-149 ms at most and chose 8-10.

**The delay rule, and fewer requests (same day, `b4525f5`).** Internet
sessions now wait for 12 round trips at the handshake and size the delay
from their 90th percentile. During play the host re-judges it every ten
seconds from ~6 s of round trips and, when two reports in a row agree it
should fall by 2 or rise by 3, changes it at a resync barrier: the new delay
travels just ahead of the resync on the same stream and both sides switch at
its resume frame - at most every 20 s, never below the app's floor. Missing
inputs are asked for once ~4 frames late, not on the first.

Round trips by datagram (2026-11-21). The probes went only over the
stream, and ENet carries the stream in order, so a probe sent during a state
transfer waited for the transfer to drain and up to 1.5 s of that counted
as round trip. Each probe now also goes as a sealed datagram with the same
token, and whichever echo arrives first is the sample; a peer from before
this echoes only the stream copy, as it always did. A second ENet channel
for control would not have helped: the bridge hands ENet a whole state at
once and ENet sends queued commands in order whichever channel they are on,
so the probe would still wait behind the state. The bridge also now ends
the link if ENet refuses part of the stream (it cannot allocate, or the peer
is gone) instead of leaving an unseen hole in it.

Control ahead of state (2026-11-22). The rest of the control - pause and
resume, the delay switch and its answer - still waited behind a state
transfer. The bridge now reads netlink's stream as frames
(`Inet_streamClasses`): state chunks wait in the bridge and go to ENet only
while it has fewer than 16 commands unsent, and urgent frames go at once,
so they wait behind at most what ENet is already sending. Urgent are the
frames whose effect does not depend on arriving after a state - flags read
at the next frame (pause/resume, the delay switch and its answer) and
frame-numbered ones that also go as datagrams (inputs, hashes, input
requests, probes, pings). The rest, a resync's begin/ack/commit above all,
keeps its place behind the held state. One ENet channel still, so what is on
the wire arrives in order. inet.sh's check: a host's menu pause during a
400 KB state over a 2 Mbit link reached the guest in ~16 ms, against ~5 s
(the end of the transfer) before. The same test showed ENet using about a
quarter of such a link for the state - its throttle shrinks the window to
about one packet as netem's queue grows the round trip - on either bridge.

Changing the delay mid-session surfaced false desyncs on FCEUmm and
PicoDrive: forcing one change in River City Ransom and dumping both sides'
checked states showed every mismatch confined to FAC1/FAC2, FCEUmm's
sound-filter accumulators, which drift apart after a load while the game is
identical. Internet sessions on those cores compare game memory, as Genesis
Plus GX and Gearsystem already do; LAN keeps whole states (the same false
desync could follow a rare LAN resync - a decision for later).

Over cellular, each game crossing a forced change and 2-3 natural ones:

| game | delay played (average) | fps | stalls host / guest | requests a side |
|---|---|---|---|---|
| Street Fighter II | 10-14, 11.5 frames | 55.7 | 8.2% / 7.4% | 26 / 32 |
| Streets of Rage 2 | 10-18, 11.7 frames | 54.5 | 10.9% / 8.0% | 58 / 54 |
| River City Ransom | 10-14, 12.0 frames | 55.0 | 9.2% / 7.7% | 35 / 41 |

No desync; the delay settled back at 10-12 after each forced rise (the
forced 14 and one natural 18 inflate the averages). Stalls were 10-14%
the run before; requests 72-205 a side before the change.

**Rollback over cellular (`8ac7377`, `cf62d7e`).** Internet rollback takes
its delay from the link - one way of the median round trip plus a frame, 5
on this cellular link - re-derived on every connection, and leaves for
lockstep only at 25% of frames waiting (15% on a LAN). Every game then stayed
in rollback the whole session:

| | input delay | fps | stalls |
|---|---|---|---|
| lockstep, delay rule (three games) | 10-12 frames, ~190 ms | ~55 | 7-11% |
| rollback: Street Fighter II | 5 frames, 83 ms | 49.8 | 17% |
| rollback: Streets of Rage 2 | 5 frames, 83 ms | 52.0 | 13% (one desync, repaired) |
| rollback: River City Ransom | 5 frames, 83 ms | 47.2 | 21% |

Rollback halves the input lag and roughly doubles the stalls. What limits it
is the replay window - 1 frame for FCEUmm, 2 for Snes9x, 3-4 for PicoDrive on
the NextUI Brick - against cellular jitter of several frames. FCEUmm's 5.5 ms
frame is not the clock: holding the CPU at 1.8 GHz (raising scaling_min_freq;
NextUI's "performance" mode never took effect) left it unchanged. Which way
to trade is a choice for the player or a per-game default; a rollback delay
of 6-7 would sit between the two.

Next, in order:
1. The broker's exchange (55439) over the same path, so arming needs no
   Tailscale; then a real rendezvous server.
2. Where FCEUmm's 5.5 ms a frame goes on the NextUI Brick (2.1 ms measured
   on spruce's) - the replay window, and so rollback, hangs on it.
3. Whether LAN sessions should compare game memory on FCEUmm and PicoDrive.
A second carrier and a second house network remain owed: one pair of
networks is one data point.

## Rollback over the internet

What the measurements say rollback needs before it can be the internet default:

- **A starting delay from the link, not a constant.** The app writes
  `rollback_delay=2` for WiFi; the shim already measures the round trip at
  the handshake and should derive rollback's delay from it - about a one-way
  trip in frames, 5 on the cellular link - leaving prediction to cover the
  jitter rather than the whole trip.
- **More replay room.** The run-ahead window is what fits in 80% of a frame:
  1 for fceumm, 2 for Snes9x, 3 for PicoDrive on the NextUI Brick. fceumm's
  frame costs 2.5 times what it did on spruce's Brick; finding out why (CPU
  governor during sessions, the frontend's share of the tick) is worth more
  than any rollback tuning.
- **A test for leaving on stalls.** `shim/test/rollback.sh` leaves rollback
  only on a second mismatch. The internet's way out - both devices finding
  they mostly wait, at the same pacing report - was the untested one that
  broke.

## Test plumbing

**A repeatable link.** `delaylink` on both devices (see its header for build
and use), so every configuration meets the same latency. To add: burst
jitter (a spike holding several packets, as cellular does), loss, and a seed
in the session log so a run can be replayed.

**The input delay played.** `check.sh` now prints it from the pacing windows,
per stretch and on average, marking rollback's, e.g. `input delay: 2 frames
(33 ms) rollback for 44%, 11 frames (183 ms) for 37%, 13 frames (217 ms) for
16%, 14 frames (233 ms) for 3%; average 7.5 frames (124 ms)`, and
`INPUT_DELAY_MAX_MS` fails a session over a limit. This is the number to
minimise; fps and stalls are the constraints. The frontend's own latency
(input poll to display) comes on top and is the same in every configuration.

**The comparison matrix.** The unattended `matrix.py` already arms, plays and
judges cells. Internet cells add, per run:

- transport: `enet`, `kcp` (and `lan` through the tunnel as the baseline)
- link profile: delaylink settings, from house-WiFi-like to bad cellular
- sync: lockstep, rollback at a fixed delay, rollback at a link-derived delay
- games: the shared-screen set (River City Ransom, Street Fighter II, Streets
  of Rage 2) and the link set (Tetris, Mario Kart: Super Circuit)

Each cell reports delay played, fps, stalls, waits, rollbacks and replay depth,
retransmitted bytes, and time to complete a state transfer, from both devices.

**Settings these runs will tune:**

- KCP: `nodelay`, `interval`, `resend`, `nc`, send and receive windows
- ENet: packet throttle, reliable resend timing, channel layout
- input redundancy (3 today; more is cheap on a lossy link)
- state transfer chunk size and compression
- rollback: starting delay, window cap, replay budget, the stall threshold for
  giving up
- the lockstep delay the handshake picks from a measured round trip

## Open questions

- Who hosts the rendezvous, STUN and TURN services, and on what budget.
- Whether a first version ships without TURN (and says so when a pair cannot
  connect), or waits for it.
- How the passkey and room entry screens draw on each firmware (NextUI's
  minui-list, spruce's PyUI, the A30 and Mini).
- Cross-firmware sessions: everything above is in the shim and app, so spruce
  and NextUI should pair, but the RetroArch-protocol path (`raproto.c`) is a
  different transport and stays LAN-only.
- Whether the DS radio (melonDS LAN protocol on 7063/7064) rides the same pipe
  or stays local-only.

## Plan

1. Datagram pipe with CPace and AEAD, and a loopback test pairing two
   processes with right and wrong passkeys.
2. Transport interface in `netlink.c` (`lan` as today), then KCP and ENet
   behind it, run through `delaylink`.
3. Broker, session end and invitations onto the reliable channel.
4. Rendezvous server and STUN (done: own candidates and punch, no libjuice);
   app and broker arm over it (done). Left: invitations and session end over
   the path, a public deployment, caps.
5. Host over Internet / Join over Internet entries, room and passkey screens.
6. The matrix runs; tune; pick the default transport.
7. TURN fallback; link-derived rollback delay; IPv6.
