/*
 * delaylink - a point-to-point IP tunnel that adds internet-like latency,
 * for devices whose kernels have TUN but no netem (NextUI Bricks).
 *
 *   delaylink -l LOCAL_TUN_IP -r PEER_TUN_IP -p PEER_REAL_IP
 *             [-i tun9] [-P 55990] [-d BASE_MS] [-j JITTER_MS] [-c CAP_MS]
 *             [-L LOSS_PERMILLE] [-s SEED]
 *
 * Run one on each device, mirrored:
 *   host:  delaylink -l 10.99.0.1 -r 10.99.0.2 -p GUEST_LAN_IP
 *   guest: delaylink -l 10.99.0.2 -r 10.99.0.1 -p HOST_LAN_IP
 * then point Netplay at the peer's tunnel address. Every IP packet leaving
 * through the tunnel is held for BASE + an exponential jitter (mean JITTER,
 * at most CAP) before it crosses the LAN in a UDP datagram, and never
 * overtakes the one before it, as on a real path: one spike delays what is
 * queued behind it. Each side delays only what it sends, so the round trip
 * is twice the one-way figures. Received datagrams go into the tunnel at once.
 *
 * Defaults model the phone-hotspot path measured 2026-11-17 (Tailscale,
 * house WiFi <-> cellular, power save off): RTT min ~105, avg ~165, spikes
 * to ~400 ms, no loss. Two Bricks on house WiFi through it measured
 * 115 / 168 / 380 ms (the LAN adds ~17 ms). Its spikes are less bursty
 * than the real link's, so it flatters lockstep somewhat. It is stopped
 * with `killall delaylink`; tun9 and its address go with it.
 *
 * Build for NextUI aarch64 dynamically (a static glibc wants kernel 4.19;
 * the Bricks run 4.9):
 *   make -C ../build-platforms build PLATFORM=tg5040 PROJECT="$PWD" \
 *     CMD='sh -c "aarch64-nextui-linux-gnu-gcc -O2 -Wall -s \
 *       testing/rollback/delaylink.c -o testing/rollback/delaylink-aarch64 -lm"'
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define QLEN 8192
#define PKT  1600

typedef struct { uint64_t due_us; int len; uint8_t data[PKT]; } Slot;
static Slot q[QLEN];
static unsigned q_head, q_tail;   /* head: next to send; tail: next free */

static volatile sig_atomic_t stopping;
static void on_signal(int s) { (void)s; stopping = 1; }

static uint64_t now_us(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static double uniform01(void) { return (random() + 1.0) / (RAND_MAX + 2.0); }

int main(int argc, char** argv) {
	const char *ifname = "tun9", *local = NULL, *remote = NULL, *peer = NULL;
	int port = 55990, loss_permille = 0;
	double base_ms = 48, jitter_ms = 20, cap_ms = 170;
	unsigned seed = (unsigned)time(NULL) ^ (unsigned)getpid();
	int opt;
	while ((opt = getopt(argc, argv, "i:l:r:p:P:d:j:c:L:s:")) != -1) {
		switch (opt) {
		case 'i': ifname = optarg; break;
		case 'l': local = optarg; break;
		case 'r': remote = optarg; break;
		case 'p': peer = optarg; break;
		case 'P': port = atoi(optarg); break;
		case 'd': base_ms = atof(optarg); break;
		case 'j': jitter_ms = atof(optarg); break;
		case 'c': cap_ms = atof(optarg); break;
		case 'L': loss_permille = atoi(optarg); break;
		case 's': seed = (unsigned)strtoul(optarg, NULL, 0); break;
		default: goto usage;
		}
	}
	if (!local || !remote || !peer) {
usage:
		fprintf(stderr, "usage: %s -l LOCAL_TUN_IP -r PEER_TUN_IP -p PEER_REAL_IP "
		        "[-i tun9] [-P 55990] [-d base_ms] [-j jitter_ms] [-c cap_ms] "
		        "[-L loss_permille] [-s seed]\n", argv[0]);
		return 2;
	}
	srandom(seed);

	int tun = open("/dev/net/tun", O_RDWR);
	if (tun < 0) { perror("/dev/net/tun"); return 1; }
	struct ifreq ifr;
	memset(&ifr, 0, sizeof(ifr));
	ifr.ifr_flags = IFF_TUN | IFF_NO_PI;
	snprintf(ifr.ifr_name, IFNAMSIZ, "%s", ifname);
	if (ioctl(tun, TUNSETIFF, &ifr) < 0) { perror("TUNSETIFF"); return 1; }

	char cmd[256];
	snprintf(cmd, sizeof(cmd), "ip addr add %s peer %s dev %s && ip link set %s mtu 1400 up",
	         local, remote, ifname, ifname);
	if (system(cmd) != 0) { fprintf(stderr, "failed: %s\n", cmd); return 1; }

	int udp = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in me = { .sin_family = AF_INET, .sin_port = htons(port),
	                          .sin_addr.s_addr = INADDR_ANY };
	if (udp < 0 || bind(udp, (struct sockaddr*)&me, sizeof(me)) < 0) { perror("udp bind"); return 1; }
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(port) };
	if (inet_pton(AF_INET, peer, &to.sin_addr) != 1) { fprintf(stderr, "bad peer %s\n", peer); return 1; }

	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	fprintf(stderr, "delaylink %s %s -> %s via %s:%d, one-way %.0f ms + exp(%.0f) <= %.0f, loss %d/1000\n",
	        ifname, local, remote, peer, port, base_ms, jitter_ms, cap_ms, loss_permille);

	uint64_t last_due = 0, stat_at = now_us() + 10000000u;
	unsigned long sent = 0, recvd = 0, dropped = 0, overflow = 0;
	double delay_sum = 0, delay_max = 0;
	while (!stopping) {
		uint64_t now = now_us();
		while (q_head != q_tail && q[q_head % QLEN].due_us <= now) {
			Slot* s = &q[q_head % QLEN];
			sendto(udp, s->data, (size_t)s->len, 0, (struct sockaddr*)&to, sizeof(to));
			q_head++;
			sent++;
		}
		if (now >= stat_at) {
			fprintf(stderr, "sent %lu recv %lu lost %lu overflow %lu queued %u, held avg %.1f max %.1f ms\n",
			        sent, recvd, dropped, overflow, q_tail - q_head,
			        sent ? delay_sum / sent : 0, delay_max);
			stat_at = now + 10000000u;
		}
		int timeout = 50;
		if (q_head != q_tail) {
			uint64_t due = q[q_head % QLEN].due_us;
			timeout = due > now ? (int)((due - now + 999) / 1000) : 0;
		}
		struct pollfd fds[2] = { { tun, POLLIN, 0 }, { udp, POLLIN, 0 } };
		if (poll(fds, 2, timeout) < 0) { if (errno == EINTR) continue; perror("poll"); break; }
		if (fds[0].revents & POLLIN) {
			uint8_t buf[PKT];
			ssize_t n = read(tun, buf, sizeof(buf));
			if (n > 0) {
				if (loss_permille && (int)(uniform01() * 1000) < loss_permille) { dropped++; }
				else if (q_tail - q_head >= QLEN) { overflow++; }
				else {
					double d = base_ms - jitter_ms * log(uniform01());
					if (d > cap_ms) d = cap_ms;
					uint64_t t = now_us(), due = t + (uint64_t)(d * 1000.0);
					if (due < last_due) due = last_due;   /* no overtaking */
					last_due = due;
					double held = (due - t) / 1000.0;
					delay_sum += held;
					if (held > delay_max) delay_max = held;
					Slot* s = &q[q_tail % QLEN];
					s->due_us = due;
					s->len = (int)n;
					memcpy(s->data, buf, (size_t)n);
					q_tail++;
				}
			}
		}
		if (fds[1].revents & POLLIN) {
			uint8_t buf[PKT];
			struct sockaddr_in from;
			socklen_t fl = sizeof(from);
			ssize_t n = recvfrom(udp, buf, sizeof(buf), 0, (struct sockaddr*)&from, &fl);
			if (n > 0 && from.sin_addr.s_addr == to.sin_addr.s_addr) {
				if (write(tun, buf, (size_t)n) == n) recvd++;
			}
		}
	}
	close(tun);   /* the interface and its address go with it */
	return 0;
}
