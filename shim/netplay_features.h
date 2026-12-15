/*
 * Netplay features: what a build can do beyond the netlink protocol it
 * speaks, so a newer build can play with an older one.
 *
 * NETLINK_PROTOCOL (netlink.c) is the floor: two builds whose protocol
 * numbers differ refuse each other at the hello. v1.1.0 speaks protocol 18,
 * as every build since does, so raising it would end play with every v1.1.0
 * device. Everything added since is a feature instead: one bit each, sent
 * right after the hello (CMD_FEATURES) and in the app's core exchange
 * (netplay_features=). A side uses a feature only when both sides have it.
 * A build that sends neither is a legacy build (no bits): v1.1.0.
 *
 * The rules:
 *   - A new message, a new datagram shape, a new meaning for an existing
 *     field, or anything a legacy peer would refuse, misread or wait forever
 *     for is a feature. A change only one side sees is not.
 *   - Bits are never reused or renumbered. A feature that is retired keeps
 *     its bit, marked retired, and newer builds stop setting it.
 *   - A bit says the build can; whether a session uses it is decided where
 *     it always was (the host's settings, the core, the link).
 *   - Only when an old release no longer has to be supported does
 *     NETLINK_PROTOCOL go up, and then the features every supported build
 *     has can become plain protocol.
 *
 * docs/compatibility.md has the table of releases and their features.
 */
#ifndef NETPLAY_FEATURES_H
#define NETPLAY_FEATURES_H

#include <stdint.h>

enum {
	/* v1.2.0 */
	/* CMD_DELAY_SWITCH/_ACK on any transport: the host changes the input
	 * delay during play at a frame both agree. A legacy guest never answers,
	 * and the host would wait at the switch frame for good. */
	NPF_DELAY_SWITCH    = 1u << 0,
	/* Accepts input and hash datagrams carrying up to 8 entries
	 * (UDP_REDUNDANCY_MAX). A legacy build drops any datagram with more
	 * than 3, so every input sent to it that way would be lost. */
	NPF_UDP_REDUNDANCY8 = 1u << 1,
	/* Answers CMD_RTT_PROBE sent as a datagram, beside the stream copy. A
	 * legacy build drops those, which costs nothing, but there is no point
	 * sending them. */
	NPF_RTT_DATAGRAM    = 1u << 2,
	/* Accepts a session identity with rollback's offer bits (RB_MODE_*): a
	 * legacy shim refuses any mode but 1 ("mode differs"). The re-entry
	 * bits inside rollback are agreed there, between rollback builds. */
	NPF_ROLLBACK        = 1u << 3,
	/* v1.3.0 */
	/* Inputs carry the analog sticks: CMD_INPUT entries are {frame, buttons,
	 * analog} (12 bytes) instead of {frame, buttons}, on the stream and in
	 * datagrams. A legacy build drops a datagram or stream input of any other
	 * size, and would run every frame without the peer's input. */
	NPF_ANALOG          = 1u << 4,
	/* Accepts core link packets (CMD_DATA) up to NETLINK_MAX_DATA bytes
	 * instead of NETLINK_MAX_PACKET. A legacy build reads a larger frame as
	 * lost framing and drops the connection. gpSP Plus's dual cable sends
	 * its GBA's state in 16 KB chunks. */
	NPF_BIG_PACKETS     = 1u << 5,
	/* Multi-peer hub (3 or 4 players): host assigns client IDs via
	 * CMD_ASSIGN_ID, relays guest inputs/packets with originating client_id,
	 * and enforces host-assigned sender IDs. A peer without this bit is
	 * strictly 2-player and never receives CMD_ASSIGN_ID. */
	NPF_MULTIPEER       = 1u << 6,
	/* v1.3.2 */
	/* CMD_GBA_CART: which GBA link port each device's game opened on, and
	 * whether its cartridge uses the Wireless Adapter. A device that opened
	 * on the adapter while another player's game cannot use it reopens on
	 * the Link Cable. A legacy build ignores the message; not sent to it. */
	NPF_GBA_CART        = 1u << 7,
	/* next release */
	/* This build's PCSX-ReARMed knows pcsx_rearmed_psxclock=auto-exact
	 * (cores/patches/rollback/pcsx-rearmed-002): the CPU at 50% unless the
	 * game's database entry times it otherwise, so a loaded state runs on
	 * exactly under the recompiler. A rollback host sets it only for a
	 * guest with the bit; an older core reads the value as Auto (57%), and
	 * the two would run apart. */
	NPF_PCSX_EXACT_CLOCK = 1u << 8,
};

/* Everything this build has. */
#define NPF_LOCAL (NPF_DELAY_SWITCH | NPF_UDP_REDUNDANCY8 | NPF_RTT_DATAGRAM | NPF_ROLLBACK | \
                   NPF_ANALOG | NPF_BIG_PACKETS | NPF_MULTIPEER | NPF_GBA_CART | \
                   NPF_PCSX_EXACT_CLOCK)

#endif
