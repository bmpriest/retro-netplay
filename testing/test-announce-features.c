/* A host's announcements carry its netplay features in a third, version 3
 * packet; a host that sends only the two older ones (v1.1.0) has none.
 * docs/compatibility.md. */
#include <assert.h>
#include "../app/netsetup.c"

static void send_to_discovery(int fd, const void* p, size_t n) {
	struct sockaddr_in to;
	memset(&to, 0, sizeof(to));
	to.sin_family = AF_INET;
	to.sin_port = htons(DISCOVERY_PORT);
	to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	assert(sendto(fd, p, n, 0, (struct sockaddr*)&to, sizeof(to)) == (ssize_t)n);
}

static int discover(NS_Peer* peers) {
	int n = 0;
	for (int i = 0; i < 20; i++) {
		n = NS_discoverTick(peers, NS_MAX_PEERS);
		usleep(10000);
	}
	return n;
}

int main(void) {
	NS_discoverStart();
	assert(discover_fd >= 0);
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	assert(fd >= 0);

	NS_Announce a;
	memset(&a, 0, sizeof(a));
	a.magic = htonl(DISCOVERY_MAGIC);
	a.version = htonl(1);
	snprintf(a.platform, sizeof(a.platform), "tg5040");
	NS_Announce2 a2;
	memset(&a2, 0, sizeof(a2));
	a2.v1 = a;
	a2.v1.version = htonl(2);
	snprintf(a2.nick, sizeof(a2.nick), "old");

	/* A legacy host: versions 1 and 2 only. */
	NS_Peer peers[NS_MAX_PEERS];
	NS_discoverTick(NULL, 0);
	send_to_discovery(fd, &a, sizeof(a));
	send_to_discovery(fd, &a2, sizeof(a2));
	int n = discover(peers);
	assert(n == 1 && !strcmp(peers[0].nick, "old") && peers[0].features == 0);
	printf("PASS a host sending versions 1 and 2 only has no features\n");

	/* A current host: all three, in the order NS_announceTick sends them. */
	NS_discoverTick(NULL, 0);
	NS_Announce3 a3;
	memset(&a3, 0, sizeof(a3));
	a3.v2 = a2;
	a3.v2.v1.version = htonl(3);
	snprintf(a3.v2.nick, sizeof(a3.v2.nick), "new");
	a3.features = htonl(NPF_LOCAL);
	send_to_discovery(fd, &a, sizeof(a));
	send_to_discovery(fd, &a2, sizeof(a2));
	send_to_discovery(fd, &a3, sizeof(a3));
	n = discover(peers);
	assert(n == 1 && peers[0].features == NPF_LOCAL);
	printf("PASS a version 3 announcement records the host's features (%x)\n", (unsigned)peers[0].features);

	/* Version 3 alone still makes an entry, nickname and all. */
	NS_discoverTick(NULL, 0);
	send_to_discovery(fd, &a3, sizeof(a3));
	n = discover(peers);
	assert(n == 1 && !strcmp(peers[0].nick, "new") && peers[0].features == NPF_LOCAL);
	printf("PASS a version 3 announcement alone is a whole entry\n");

	/* An older build (v1.1.0) receives into a version 2 buffer: the version
	 * 3 datagram arrives cut to that size, and must then read as the same
	 * version 2 packet the host sent before it. */
	{
		int rx = socket(AF_INET, SOCK_DGRAM, 0);
		struct sockaddr_in me;
		memset(&me, 0, sizeof(me));
		me.sin_family = AF_INET;
		me.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		assert(rx >= 0 && bind(rx, (struct sockaddr*)&me, sizeof(me)) == 0);
		socklen_t ml = sizeof(me);
		assert(getsockname(rx, (struct sockaddr*)&me, &ml) == 0);
		assert(sendto(fd, &a3, sizeof(a3), 0, (struct sockaddr*)&me, sizeof(me)) == (ssize_t)sizeof(a3));
		NS_Announce2 old;
		ssize_t got = recv(rx, &old, sizeof(old), 0);
		assert(got == (ssize_t)sizeof(NS_Announce2) && ntohl(old.v1.magic) == DISCOVERY_MAGIC &&
		       ntohl(old.v1.version) >= 2 && !memcmp(&old.protocol, &a3.v2.protocol, sizeof(old.protocol)) &&
		       !strcmp(old.nick, "new") && !strcmp(old.v1.platform, "tg5040"));
		close(rx);
	}
	printf("PASS an older build reads a version 3 packet as the version 2 inside it\n");

	close(fd);
	NS_discoverStop();
	return 0;
}
