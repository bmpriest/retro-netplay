# Session link

One connection between the two devices for the whole of an armed session,
on every carrier, carrying what is not a game: who the other player is,
whether they are still there, game invitations and their answers, and the
end of the session. Decided 2026-11-22.

## Why

Before this, each of those was its own UDP datagram to the peer's LAN
address: invitations on 55441 (`NS_inviteSend`), the end of the session on
55440 (`notify_guests_session_end`, the guest agent's polls). Over the
internet there is no LAN address, and the arming connection closes once the
core manifests are exchanged, so an internet session had no invitations, no
end notice, and no way to show whether the other player was connected.

## Decisions (2026-11-22)

- One daemon on each side, after any arming method: the host's broker
  (`netplay-broker.elf`) and the guest's agent (`netplay-broker.elf --guest`),
  both already running for the session.
- One message protocol over one link; the carrier differs:
  - internet: ENet over the sealed pipe (`shim/inet.c`), as arming uses;
  - LAN, ad hoc, USB cable: plain ENet over UDP to the peer's address, no
    encryption (LAN arming has no passkey to key it from).
- A v1.1.0 peer never answers the link: invitations and the session end fall
  back to the old datagrams on LAN, so mixed versions behave as before.
- Invitations look as they do on LAN; the answer now comes back, and the
  inviter sees it in the game's waiting screen.
- Screens (user's design):
  - host, internet, once a guest has joined: the code is replaced by
    `Room 4821` / `Guest: Bea - connected` / `Direct connection, 48 ms`;
  - guest, internet: `Joined Ann's room 4821 over the Internet` /
    `Host: connected (relay, 120 ms)`;
  - spruce's PyUI shows the same status in the same pass.

## Design

**Carrier.** `shim/inet.c` gains a plain mode (`inet_plain=1`): no
rendezvous, no pipe, ENet datagrams sent as they are. The host listens on
UDP 55442; the guest connects to the session's host address. In sealed mode
the guest agent pairs with the host's broker exactly as arming did (room,
passkey, purpose `broker`); a correct passkey costs no lockout attempt. ENet
gives resends, keepalives, a timeout when the peer is gone, and a round-trip
time.

**Which connection is which.** The host's broker serves one internet
connection at a time on its room. The link's first line is `NETPLAY-LINK 1`;
anything else is an arming exchange, served as before and closed. A link is
held until it drops; then the broker serves the room again.

**Messages.** Lines over the ENet stream, fields separated by tabs (paths
and nicknames have spaces):

    HELLO   <version> <role> <nickname>
    INVITE  <nonce> <system> <rom under Roms/> <core> <nickname>
    GOT     <nonce>                     invitation received (the sender's --invite returns)
    RESULT  <nonce> accepted|declined|missing|busy
    END                                 the host ended the session
    ENDED                               the guest heard it
    LEFT                                the guest ended its own session

**Local requests.** The daemon holds the link, so the short-lived
processes that used to send datagrams ask it instead, over a unix datagram
socket (abstract, named from the state directory - the SD card cannot
hold a socket file):
- `netplay-broker.elf --invite SYSTEM ROM CORE` (the launcher, before a
  game opens): forwarded as INVITE; returns when GOT arrives, or after 4 s.
  With no link up it uses the old datagrams (LAN).
- `netplay-broker.elf --invite-result NONCE RESULT` (invite.sh, after the
  player answers): forwarded as RESULT.
- the host's session end (`NS_disarm`): END, waiting up to 2 s for ENDED,
  then the old datagrams as well on LAN.

**Status.** Each daemon writes its view for the app into `link.status`:
`link=waiting|connected|lost|left` (left: the guest ended its own session
and said so, `LEFT`, or the host dropped it after a minute lost),
`peer_nick`, `route=lan|direct|relay`, `rtt_ms`.

**Dropping a lost guest (2026-12-12).** On the host, a guest's record shows
`lost` from the moment its stream ends. After a minute (`LOST_DROP_MS`;
`NETPLAY_LOST_DROP_MS` for tests), while another guest is still linked (a
pair's only guest stays `lost`), the host marks it `left`, so the app forgets
it as it does a guest that left (`prune_guests`, 10 s after its last sync),
recounts the players, decides the cores again and sends `CHANGED`. The record
stays: a dropped guest that links again under its nickname takes it back, and
its seat if that is free, and the host sends it `CHANGED` so it syncs and is
admitted again. A game already running keeps the player count it was launched
with.
`NS_sessionInfo` reads it; the NextUI screens and spruce's `ctl status` show
it.

**Invitation result in the game.** The inviter's daemon writes
`invite-result` (nonce, result, peer nickname, time). The shim, while it
waits for the other player at the start of a session, shows a result newer
than its own launch instead of "Waiting for other player...":
accepted - `Bea accepted - waiting for them...`; declined -
`Bea declined the invitation`; missing - `Bea doesn't have this game`;
busy - `Bea is busy (in a game)`.

## Where it lives (built 2026-11-22)

- `app/sessionlink.c` / `.h`: the daemon side - one thread serving the local
  socket and the link, the protocol, `link.status`, `invite-result`.
  `app/linkreq.c`: `SL_request`, for every program that links netsetup.c.
- `shim/inet.c`: `inet_plain=1` (no rendezvous, no pipe), `Inet_linkInfo`.
- `app/internet.c`: `NI_linkStart` - the host's LAN listener (UDP 55442) and
  the guest's caller (plain to the host's address, or the room over the
  internet, again every 2-5 s while the link is down); the internet host's
  `serve_loop` tells a link (`NETPLAY-LINK 1`) from an arming exchange.
- `app/broker.c`: the broker and `--guest` start the link; `--invite` goes
  over it, else the old datagrams; `--invite-result` is invite.sh's answer.
- `app/netsetup.c`: `NS_disarm` sends END over the link before the old
  notice; the guest agent ends the session on the link's END too, and runs
  for an internet session (no host address) on the link alone;
  `NS_sessionInfo` reads `link.status`.
- `launcher/*/invite.sh`: take the nonce, answer accepted / declined /
  missing / busy.
- `shim/shim.c`: `invite_wait_message` in the waiting screens (shared screen
  and paired consoles) while the other player has not connected.
- Screens: `app/main.c` (NextUI internet host and guest), `control.c`'s
  `ctl status` (`link`, `peer_nick`, `link_route`, `link_rtt_ms`) and
  `app/spruce/__main__.py`'s session row and view.
- Test: `shim/test/session-link.sh` (two stand-in daemons, `link_daemon.c`,
  plain and sealed: hello, invitations both ways with the answer back,
  NOLINK with no link, a vanished guest seen lost then back, one lost past
  the limit dropped and counted in again on its return, an arming
  exchange told apart, the end reaching the guest).

## On devices (2026-11-22)

Two NextUI Bricks (.144, .180) and the spruce H700 (.44), house Wi-Fi:
- internet session (Brick host, Brick guest, live rendezvous): link up in a
  few seconds, direct, 16-45 ms; both screens as designed (the guest's
  headline needed two lines, see below); an invitation from a game launch
  reached the other Brick's NextUI menu as the usual prompt - declined,
  the inviter's game read "Benji declined the invitation"; accepted, the
  guest's game opened and the pair played Alleyway in agreement; with
  DevBridge in front the answer was "busy"; the host's End reached the
  guest over the link and ended its session; a guest that ended its own
  session showed on the host as "Guest: Benji - left the session".
- LAN session (Brick host on WiFi, spruce H700 guest): plain link, "lan",
  ~27 ms; an invitation to the H700 with an app menu up came back "busy";
  spruce's row read "Joined TrimUI Brick · Host: connected" and its view
  added "Local connection, 14 ms"; the host's End reached it over the link.

Found and fixed on the devices: the host's END went out only from
NS_disarm, but the app's X and `ctl end` end through NS_endSession - it now
goes from notify_guests_session_end, which both call (and skips the 4 s of
datagrams once the one guest has answered). The guest's one-line headline
was wider than the Brick's screen in the large font even with a short
nickname: it is two lines now ("Joined Ann's room 4821" / "over the
Internet"), wrapping small for a long nickname.

## Not yet

- Not tried: a v1.1.0 peer (the fallback to the old datagrams), the TURN
  relay route, ad hoc and USB cable carriers, an invitation from spruce.
- The LAN listener takes a link from any device on the network (one at a
  time), as the old invitations took any address on the host's subnet.

## Decided (2026-11-22, after the device tests)

- spruce gets Host and Join over Internet: NextUI's flow in spruce's look
  (below). Built.
- LAN screens stay as they are for now; how the link state fits NextUI's
  screens is still to be worked out (they are getting cramped).
- The internet guest's two-line headline stays.

## spruce: Host and Join over Internet

- Host > "Host over Internet" opens a room (`ctl host internet`) and shows
  the code screen: "On the other device: Join over Internet, then enter",
  ROOM | PASSWORD over the 4 digits and 8 button badges, "Waiting for the
  other player...". It goes back to the menu by itself once the guest's link
  is up; until then the session row reads "Hosting over the Internet · Room
  5598 · waiting for a guest" and VIEW shows the code again.
- Join is now a list, as NextUI's: Find hosts, Join over USB cable (where
  there is one), Join over Internet - the code entry: UP/DOWN chooses each
  room digit and A goes on, then each password button as shown; L deletes,
  R moves on, START cancels (B, X and the D-pad are password buttons; PyUI
  reports one button at a time, so not NextUI's START+SELECT).
- Badges (`glyphs.code_symbol`) are drawn in the theme's badge colours: A B
  X Y lettered, the D-pad a cross with the pressed arm in ink. All eight are
  made before a code screen shows: making the first one stalled PyUI long
  enough to lose a quick press.
- `ctl status` gives `inet_room` and `inet_passkey` for it.
- On the H700 (spruce, .44) with a Brick: entered a room from the code
  screen and joined; hosted one, the Brick joined with the code the screen
  showed, and the screen gave way to "Guest: Benji - connected".

Seen on the way: with the H700's Wi-Fi poor (pings of 0.2-2 s), three
joins in a row paired the pipe but ENet never connected, and the host
locked its room ("aaaaa"): from the host a guest whose confirmation never
arrives cannot be told from a wrong guess, so a lossy link can use up the
five attempts. Working as designed, but a real guest on a bad link can lock
a room in two tries (see Open).

## Decided (2026-11-23)

- The wording of the in-game invitation results and the link states stays as
  above.
- A lossy link that locks a room is left as it is: a guest struggling that
  much to join would not have a playable session.

Tests still outstanding are listed in [upcoming.md](../upcoming.md).
