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
and said so, `LEFT`), `peer_nick`, `route=lan|direct|relay`, `rtt_ms`.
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
  NOLINK with no link, a vanished guest seen lost then back, an arming
  exchange told apart, the end reaching the guest).

## Not yet

- Not run on devices: the broker and agent paths, invite.sh's answers and
  the screens are compile-checked only (NextUI tg5040, spruce tg5040).
- The LAN listener takes a link from any device on the network (one at a
  time), as the old invitations took any address on the host's subnet.

## Open (for the end)

- spruce has no Host/Join over Internet yet; its screens are new UI.
- LAN screens keep today's text; whether they should show the link state
  (connected / round trip) too.
- Wording of the in-game invitation results above, and of the lost state
  ("Guest: Bea - reconnecting...", "Host: reconnecting...").
