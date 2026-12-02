
// Case-insensitive substring, ASCII only. strcasestr is a GNU extension and
// these cores get built against several libcs.
static int contains_ci(const char* hay, const char* needle) {
	if (!hay || !needle || !*needle) return 0;
	for (; *hay; hay++) {
		const char* h = hay;
		const char* n = needle;
		while (*h && *n) {
			int a = (*h >= 'A' && *h <= 'Z') ? *h + 32 : *h;
			int b = (*n >= 'A' && *n <= 'Z') ? *n + 32 : *n;
			if (a != b) break;
			h++; n++;
		}
		if (!*n) return 1;
	}
	return 0;
}

// Cores that emulate a real cable carry their own serial/RFU traffic over the
// netpacket interface, so they get the link path; everything else gets
// shared-screen netplay, which needs only serialize/unserialize and therefore
// works for any core.
//
// Matched on library_name rather than the file name: the pak stages cores under
// cores/override/<platform>/, and the name the core reports is the thing that
// actually identifies it.
static int core_wants_link(void) {
	static const char* LINK_CORES[] = { "gambatte", "gpsp", "mgba dual" };

	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	if (!info.library_name) return 0;

	for (size_t i = 0; i < sizeof(LINK_CORES) / sizeof(LINK_CORES[0]); i++) {
		if (contains_ci(info.library_name, LINK_CORES[i])) return 1;
	}
	/* RACE (Neo Geo Pocket): its Ninoh-FOX dual-link build runs both
	 * consoles on each device and sends only buttons over netpacket, like
	 * gpSP Plus. Whole name only: "race" is inside too many words. A RACE
	 * without the dual link has no netpacket interface and plays alone
	 * here, so it is left to the session to pick shared screen for it. */
	if (!strcmp(info.library_name, "RACE")) return 1;
	return 0;
}

static int core_is_gambatte(void) {
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	return info.library_name && contains_ci(info.library_name, "gambatte");
}

static int core_is_mgba(void) {
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	return info.library_name && contains_ci(info.library_name, "mgba");
}

static int core_is_fceumm(void) {
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	return info.library_name && contains_ci(info.library_name, "fceumm");
}

static int core_is_armgba(void) {
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	return info.library_name && contains_ci(info.library_name, "armgba");
}

/* armGBA carries its own link modes (core option armgba_link_mode):
 * "separate" runs one console per device and carries the cable over the
 * netpacket interface (our link path); "together" runs every console on
 * every device and expects the frontend to exchange controller inputs
 * (our shared-screen path). "off"/"gamecube" need no input exchange, so
 * they take the link path and simply never link. The user's core option
 * is the source of truth, but both devices must open the game with the same
 * one, so joining agrees a value from the two devices' option files and
 * writes it to both sessions (app/netsetup.c, agree_link_options): that
 * armgba_link_mode= line wins. A session armed by a build without the
 * agreement falls back to this device's own: the launcher's
 * NETPLAY_ARMGBA_LINK_MODE (read from the frontend's option file, settled
 * before the core loads), then the frontend variable. The default is
 * separate: it is the mode that works with no input sync. */
static int armgba_mode_agreed;
static const char* armgba_link_mode(const char* session_path) {
	static char mode[32];
	if (session_path) {
		FILE* f = fopen(session_path, "r");
		if (f) {
			char line[256];
			while (fgets(line, sizeof(line), f)) {
				if (!strncmp(line, "armgba_link_mode=", 17)) {
					char* v = line + 17;
					v[strcspn(v, "\r\n")] = '\0';
					if (*v) {
						snprintf(mode, sizeof(mode), "%s", v);
						fclose(f);
						armgba_mode_agreed = 1;
						return mode;
					}
				}
			}
			fclose(f);
		}
	}
	const char* env = getenv("NETPLAY_ARMGBA_LINK_MODE");
	if (env && *env) {
		snprintf(mode, sizeof(mode), "%s", env);
		return mode;
	}
	if (fe_environment) {
		struct retro_variable var = { "armgba_link_mode", NULL };
		if (fe_environment(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value && *var.value) {
			snprintf(mode, sizeof(mode), "%s", var.value);
			return mode;
		}
	}
	return "separate";
}

/* armGBA Together runs every console on every device; the client index
 * (GET_NETPLAY_CLIENT_INDEX: host 0, guest 1) tells it which is this
 * device's. Show only that console, and keep it that way: R2 and L2 change
 * the layout mid-game, so they never leave this device (GBA and Game Boy
 * have no such buttons), and the controller-switch combo is off on both.
 * Screens are this device's own business - nothing here is host-decided -
 * but the switch combo moves inputs between consoles, so both run it off. */
static int armgba_session;
static int armgba_together;
static void armgba_together_local_view(void) {
	armgba_together = 1;
	static const char* const screens[NETLINK_MAX_PLAYERS] = {
		"player 1", "player 2", "player 3", "player 4"
	};
	unsigned slot = NetLink_localClientId();
	if (slot >= NETLINK_MAX_PLAYERS) slot = 0;
	const char* screen = screens[slot];
	set_option_override("armgba_link_screens", screen);
	if (NetLink_maxPlayers() > 2) {
		static const char* const counts[NETLINK_MAX_PLAYERS + 1] = { "2", "2", "2", "3", "4" };
		set_option_override("armgba_link_players", counts[NetLink_maxPlayers()]);
	}
	set_option_override("armgba_r2_follows", "auto");
	set_option_override("armgba_switch_controller", "off");
	shim_log("armGBA Together: this device shows and plays %s only; L2/R2 layout "
	         "changes and controller switching are off\n", screen);
}

static int core_is_gearsystem(void) {
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	return info.library_name && contains_ci(info.library_name, "gearsystem");
}

/* Gear-to-Gear. Gearsystem 3.9.20+ runs two Game Gears and the cable between
 * them inside one core: pad 1 plays console 1, pad 2 console 2, and one state
 * holds both. So a shared-screen session already carries a real link game -
 * both devices run both consoles in lockstep - and all that differs per
 * device is which console it shows and hears: the host console 1, the guest
 * console 2. The link switch itself is the same on both (the core only links
 * native Game Gear games; a Master System game runs as one console). Older
 * Gearsystems have none of these options and never ask. */
static void gearsystem_link_local_view(void) {
	const char* screen = NetLink_getRole() == NETLINK_ROLE_CLIENT ? "Screen 2" : "Screen 1";
	set_option_override("gearsystem_link_enable", "Enabled");
	set_option_override("gearsystem_link_screen", screen);
	set_option_override("gearsystem_link_audio", screen);
	set_option_override("gearsystem_link_switch", "Disabled");
	shim_log("Gearsystem Gear-to-Gear: both consoles run here; this device shows and hears %s\n",
	         screen);
}

/* Squirbie's handheld-link-cores dual cores (Beetle WonderSwan Dual, Beetle
 * NeoPop Dual): like Gearsystem's, two consoles and the cable in one core, pad
 * 1 on console 1P and pad 2 on 2P, so shared screen carries the link game and
 * only the console shown and heard differs: host 1P, guest 2P. The link is
 * forced on: a device with it off runs one console and a different game. */
static const char* hlc_dual_prefix(void) {
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	if (!info.library_name) return NULL;
	if (!strcmp(info.library_name, "Beetle WonderSwan Dual")) return "wswan";
	if (!strcmp(info.library_name, "Beetle NeoPop Dual"))     return "ngp";
	return NULL;
}

static void hlc_dual_local_view(const char* prefix) {
	const char* screen = NetLink_getRole() == NETLINK_ROLE_CLIENT ? "2P" : "1P";
	char key[48];
	snprintf(key, sizeof(key), "%s_dual_screen", prefix);
	set_option_override(key, screen);
	snprintf(key, sizeof(key), "%s_dual_link", prefix);
	set_option_override(key, "on");
	shim_log("%s dual: both consoles run here; this device shows and hears %s\n",
	         prefix, screen);
}
