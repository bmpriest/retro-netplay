
// Drive the core's netpacket callbacks to match the link state. Called once per
// frame from retro_run, before the core runs.
static void pump_netpacket(void) {
	if (!have_netpacket || !session_active) return;

	/* On a client, wait until host assigns our client_id (instant for legacy
	 * or right after CMD_FEATURES) before starting the core's netpacket API. */
	if (NetLink_getRole() == NETLINK_ROLE_CLIENT && NetLink_isConnected() && !NetLink_idAssigned())
		return;

	bool joined;
	uint16_t peer_id;
	while (NetLink_consumePeerEvent(&joined, &peer_id)) {
		if (!joined) {
			if (netpacket_started) {
				if (core_netpacket.disconnected)
					core_netpacket.disconnected(peer_id);
				if (NetLink_connectedCount() == 0) {
					if (core_netpacket.stop) core_netpacket.stop();
					netpacket_started = 0;
					shim_log("netpacket session stopped\n");
				}
			}
			continue;
		}
		if (!netpacket_started) {
			core_netpacket.start(NetLink_localClientId(),
			                     shim_netpacket_send,
			                     shim_netpacket_poll_receive);
			netpacket_started = 1;
			shim_log("netpacket session started (local_id=%u)\n", NetLink_localClientId());
		}
		if (core_netpacket.connected) {
			core_netpacket.connected(peer_id);
		}
	}

	if (!netpacket_started) return;

	/* One budget per frontend frame, refilled here and spent by both this drain
	 * and any poll_receive the core makes before the frame ends. */
	netpacket_budget = MAX_PACKETS_PER_FRAME;
	deliver_packets();

	if (core_netpacket.poll) core_netpacket.poll();
}
