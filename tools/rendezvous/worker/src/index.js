/*
 * Netplay rendezvous - the Cloudflare Worker version of tools/rendezvous/
 * rendezvous.c, same rules, over HTTP instead of a TCP connection.
 *
 *   POST /v1/rdv      body: the lines a device would send the TCP server
 *       NETPLAY-RDV 1
 *       HOST <room> <purpose> <token>    or    JOIN <room> <purpose>
 *       CAND <ipv4> <port>               1 to 4
 *       END
 *   answer (text/plain):
 *       PEER <ipv4> <port> ... END       the other device's candidates
 *       WAIT                             host: nobody came in HOLD_MS, ask again
 *       ERR noroom|taken|replaced|bad|busy
 *
 * A host's request is held open until a guest joins or HOLD_MS passes; it then
 * asks again at once, and its room stays registered for LAPSE_MS after each
 * request, so a guest arriving between two requests is still introduced: it
 * gets the host's candidates and the host's next request gets the guest's.
 * One guest per registration. It never sees game traffic or the passkey.
 *
 * One Durable Object per room+purpose keeps the state; another per client
 * address counts joins (60 a minute), so walking the 10000 room numbers is slow.
 */

const HOLD_MS = 25000;
const LAPSE_MS = 35000;
// A guest waiting for its host asks every 3 s (20 a minute); a game's reconnects
// and the arming exchange come from the same address. 60 still makes walking
// the 10000 room numbers take hours from one address.
const JOINS_PER_MIN = 60;

function text(body, status = 200) {
	return new Response(body, { status, headers: { "content-type": "text/plain", "cache-control": "no-store" } });
}

function parse(body) {
	const req = { cands: [] };
	for (const raw of body.split("\n")) {
		const w = raw.trim().split(/\s+/);
		if (!w[0] || w[0] === "NETPLAY-RDV") continue;
		if (w[0] === "HOST" && w.length === 4 && !req.kind) Object.assign(req, { kind: "host", room: w[1], purpose: w[2], token: w[3] });
		else if (w[0] === "JOIN" && w.length === 3 && !req.kind) Object.assign(req, { kind: "join", room: w[1], purpose: w[2] });
		else if (w[0] === "CAND" && w.length === 3 && req.cands.length < 4) {
			const port = Number(w[2]);
			if (!/^(\d{1,3}\.){3}\d{1,3}$/.test(w[1]) || w[1].split(".").some((o) => Number(o) > 255) ||
			    !Number.isInteger(port) || port < 1 || port > 65535) return null;
			req.cands.push(`${w[1]} ${port}`);
		} else if (w[0] === "END") { req.end = true; break; }
		else return null;
	}
	const word = /^[A-Za-z0-9]{1,23}$/;
	if (!req.kind || !req.end || !req.cands.length || !/^\d{4}$/.test(req.room) || !/^[A-Za-z0-9]{1,15}$/.test(req.purpose) ||
	    (req.kind === "host" && !word.test(req.token))) return null;
	return req;
}

export default {
	async fetch(request, env) {
		const url = new URL(request.url);
		if (request.method === "GET" && url.pathname === "/") return text("netplay rendezvous\n");
		if (request.method !== "POST" || url.pathname !== "/v1/rdv") return text("ERR bad\n", 404);
		const body = await request.text();
		if (body.length > 1024) return text("ERR bad\n", 413);
		const req = parse(body);
		if (!req) return text("ERR bad\n", 400);
		if (req.kind === "join") {
			const ip = request.headers.get("cf-connecting-ip") || "unknown";
			const limiter = env.LIMITS.get(env.LIMITS.idFromName(ip));
			if (!(await limiter.allow(JOINS_PER_MIN))) return text("ERR busy\n", 429);
		}
		const room = env.ROOMS.get(env.ROOMS.idFromName(`${req.room}/${req.purpose}`));
		return text(await room.handle(req));
	},
};

import { DurableObject } from "cloudflare:workers";

export class Room extends DurableObject {
	constructor(ctx, env) {
		super(ctx, env);
		this.host = null;      // { token, cands, until, waiter: resolve fn | null, guest: cands | null }
	}

	live() {
		if (this.host && !this.host.waiter && Date.now() > this.host.until) this.host = null;
		return this.host;
	}

	answer(cands) { return cands.map((c) => `PEER ${c}\n`).join("") + "END\n"; }

	async handle(req) {
		const h = this.live();
		if (req.kind === "join") {
			if (!h || h.introduced) return "ERR noroom\n";
			h.introduced = true;
			if (h.waiter) { const w = h.waiter; h.waiter = null; w(this.answer(req.cands)); this.host = null; }
			else h.guest = req.cands;          // between two host requests: its next one gets them
			return this.answer(h.cands);
		}
		if (h && h.token !== req.token) return "ERR taken\n";
		if (h && h.waiter) { const w = h.waiter; h.waiter = null; w("ERR replaced\n"); }
		if (h && h.guest) { const g = h.guest; this.host = null; return this.answer(g); }
		const reg = { token: req.token, cands: req.cands, until: Date.now() + HOLD_MS + LAPSE_MS, waiter: null, guest: null };
		this.host = reg;
		return await new Promise((resolve) => {
			reg.waiter = resolve;
			setTimeout(() => {
				if (reg.waiter !== resolve) return;
				reg.waiter = null;
				reg.until = Date.now() + LAPSE_MS;
				resolve("WAIT\n");
			}, HOLD_MS);
		});
	}
}

export class Limiter extends DurableObject {
	constructor(ctx, env) { super(ctx, env); this.hits = []; }
	async allow(perMinute) {
		const now = Date.now();
		this.hits = this.hits.filter((t) => now - t < 60000);
		if (this.hits.length >= perMinute) return false;
		this.hits.push(now);
		return true;
	}
}
