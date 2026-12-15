# Compatibility between releases

A Netplay device must keep playing with one on an older release: players do
not update together. This page is the contract that makes that possible, and
the record of what each release can do.

## Two layers

**The protocol floor.** `NETLINK_PROTOCOL` (`shim/netlink.c`) is checked at
the hello: two builds whose numbers differ refuse each other. v1.1.0 speaks
protocol 18, and so does every build since. Raising it ends play with every
device still on the older number, so it goes up only when a release is
deliberately left behind.

**Features.** Everything added since v1.1.0 that the other side has to
understand is a feature: one bit in `shim/netplay_features.h` (`NPF_*`). A
build announces its bits twice:

- to the peer's shim, as `CMD_FEATURES`, the first frame after the hello on
  every connection. A peer whose first frame is anything else is a *legacy*
  build with no bits - that is v1.1.0, which reads and ignores the new
  command;
- to the peer's app, as `netplay_features=<hex>` in the core exchange's
  link-options block, so the app can decide a session before any game runs
  (rollback is decided there). A manifest without it is a legacy build.

A feature is used only when **both** builds have it
(`NetLink_featureAgreed`, `peer_features()` in `app/netsetup.c`). Until the
peer's bits are known, none is; the session identity waits for them (the
peer's first frame, at most a heartbeat later even from v1.1.0).

## Rules for a change

- A new message, a new datagram shape, a new meaning for an existing field,
  or anything an older peer would refuse, misread or wait forever for needs a
  feature bit. A change only one side sees does not (sizing the delay from
  another percentile, a local timeout).
- Add the bit, set it in `NPF_LOCAL`, gate every use on agreement, and add
  the release to the table below.
- Bits are never reused or renumbered. A retired feature keeps its bit, marked
  retired here, and newer builds stop setting it.
- A bit says the build *can*. Whether a session uses it is decided where it
  always was: the host's settings, the core, the link.
- When an old release stops being supported, `NETLINK_PROTOCOL` goes up and
  the features every remaining build has can become plain protocol.

## Releases

| Release | Protocol | Features |
|---|---|---|
| v1.0.0 | 18 | none (legacy) |
| v1.1.0 | 18 | none (legacy) |
| v1.2.0 | 18 | `NPF_DELAY_SWITCH`, `NPF_UDP_REDUNDANCY8`, `NPF_RTT_DATAGRAM`, `NPF_ROLLBACK` |
| v1.3.0 | 18 | v1.2.0's, and `NPF_ANALOG`, `NPF_BIG_PACKETS`, `NPF_MULTIPEER` |
| v1.3.2 | 18 | v1.3.0's, and `NPF_GBA_CART` |
| next | 18 | v1.3.2's, and `NPF_PCSX_EXACT_CLOCK` |

| Bit | Feature | What a legacy peer would do without the gate |
|---|---|---|
| 0 | `NPF_DELAY_SWITCH`: the host changes the input delay during play at a frame both agree (`CMD_DELAY_SWITCH`) | never answer; the host waits at the switch frame for good |
| 1 | `NPF_UDP_REDUNDANCY8`: input and hash datagrams carry up to 8 entries | drop every datagram with more than 3, so every input is asked for again over TCP |
| 2 | `NPF_RTT_DATAGRAM`: round-trip probes also go as datagrams, so a state transfer on the stream does not inflate them | drop them (harmless; nothing is sent) |
| 3 | `NPF_ROLLBACK`: the session identity may carry rollback's offer bits; the host decides rollback in the core exchange | refuse the session ("mode differs") |
| 4 | `NPF_ANALOG`: input entries are `{frame, buttons, analog}` (12 bytes) on the stream and in datagrams, the analog word one byte per stick axis; lockstep feeds both players' sticks to the core (rollback and the linked-console modes keep them neutral) | drop every 12-byte input, then stop for want of the peer's input; without the bit both sides run neutral sticks, as before |
| 5 | `NPF_BIG_PACKETS`: a core's link packet (`CMD_DATA`) may be up to `NETLINK_MAX_DATA` (20 KB) instead of 2 KB; gpSP Plus's dual cable sends 16 KB chunks | read the frame as lost framing and drop the connection |
| 6 | `NPF_MULTIPEER`: three and four players; the host assigns client ids (`CMD_ASSIGN_ID`) and relays guests' inputs and packets | stays a two-player peer and is never sent `CMD_ASSIGN_ID` |
| 8 | `NPF_PCSX_EXACT_CLOCK`: the build's PCSX-ReARMed knows `pcsx_rearmed_psxclock=auto-exact` (50%, or the game's own database clock); a rollback host sets it for PlayStation so a loaded state runs on exactly (`pcsx_exact_clock=1` in the session) | read the value as Auto (57%) and run apart from the host; without the bit the session keeps the frontend's clock |
| 7 | `NPF_GBA_CART`: each device tells the others whether its GBA cartridge uses the Wireless Adapter and whether its game opened on it (`CMD_GBA_CART`); a device on the adapter while another player's game cannot use it reopens on the Link Cable | ignore it; without the bit each device keeps the port its own cartridge chose, as before |

Rollback's own later additions (re-entry, `RB_MODE_REENTER`) are agreed inside
rollback's identity bits, between builds that both have `NPF_ROLLBACK`.

## The app's own messages

The app announces the same bits outside the game too, so a device can tell
what a host or a session peer can do before anything is armed:

- **Host announcements** (UDP 55438): a version 3 packet with `features`,
  sent after the version 1 and 2 packets every time. It starts with a whole
  version 2 packet, and a build before it receives into a version 2 buffer,
  so to v1.1.0 it arrives cut to that size and reads as one more version 2 -
  the same fields again. A host whose version 3 never arrives is a legacy
  build. `--ctl peers` prints the bits as its last column (`NS_Peer.features`).
- **The session link** (invitations and the session end between two
  current builds): `HELLO` carries the bits as its fifth field, and
  `link.status` shows the peer's as `peer_features=`. A `HELLO` without
  one is a build from before it. New link messages are gated on these.
- **The datagram fallbacks** - invitations (`NETPLAY-INVITE 1`, UDP 55441)
  and the session end (`NETPLAY-END 1`, UDP 55440) - are what v1.1.0
  speaks. They are frozen: a v1.1.0 receiver takes an invitation of exactly
  six lines and nothing else, so nothing is added to them. Anything new goes
  on the session link instead.

The internet rendezvous is only spoken by builds after v1.1.0, and has no
bits yet; the first change to it an older build would misread adds them
the same way.

## Tests

- `shim/test/compat.sh` builds the shim of each release in `COMPAT_RELEASES`
  (v1.1.0 and v1.2.0 by default) from its git tag and plays it against this
  build in both roles, with rollback asked for and a link that turns fast
  mid-game. Against v1.1.0 the current side must see a legacy build, offer no
  rollback and never switch the delay; against v1.2.0, which has feature bits,
  it must read them, and rollback runs on both. Every pair must stay in sync
  and the old build must get its inputs by datagram. Removing the redundancy
  gate makes it fail (the old build asked for ~80 inputs again).
- `NETLINK_TEST_FEATURES=legacy` makes a shim send no features, and hex bits
  make it announce fewer (`shim/test/adapt.sh` uses it for a legacy guest).
- `shim/test/analog.sh`: with `NPF_ANALOG` on both sides each core sees both
  players' sticks on the right ports, by datagram and over the stream, in
  sync; against `NETLINK_TEST_FEATURES=legacy` both run neutral sticks.
- `shim/test/link.sh` (last section): a 16 KB link packet crosses whole
  between current builds; to `NETLINK_TEST_FEATURES=legacy` the sender
  refuses it and the link carries on (`NPF_BIG_PACKETS`).
- `testing/test-rollback-agree.sh` covers the app's side: rollback only for a
  peer with `NPF_ROLLBACK`.
- `testing/test-announce-features.sh`: a legacy host's two announcements give
  no bits, a current host's three give `NPF_LOCAL`, and the version 3 packet
  cut to a version 2 buffer (as v1.1.0 receives it) reads as that version 2.
- `shim/test/session-link.sh`: both sides of a link see each other's bits.
