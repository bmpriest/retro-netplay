/*
 * Netplay rendezvous - the Cloudflare Worker version of tools/rendezvous/
 * rendezvous.c, same rules, over HTTP instead of a TCP connection.
 *
 *   POST /v1/rdv      body: the lines a device would send the TCP server
 *       NETPLAY-RDV 1
 *       HOST <room> <purpose> <token>    or    JOIN <room> <purpose>
 *       CAND <ipv4> <port>               1 to 4
 *       END
 *   or, to ask without joining (2026-11-28):
 *       CHECK <room> <purpose>
 *       END
 *   answered OK (a host is waiting there for a guest) or ERR noroom. It
 *   changes nothing - a JOIN would spend the room's one introduction - and
 *   counts against the same per-address limit as a JOIN, so it walks the
 *   room numbers no faster. A guest asks first so a mistyped room fails in
 *   seconds instead of after the join's retries; a Worker without it answers
 *   ERR bad, and the guest then joins as before.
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
 * Introducing a guest does not free the room: it stays its host's (by token)
 * for LAPSE_MS, so a guest that only knows the number cannot let another
 * device take the room before the passkey is even tried (2026-11-21).
 *
 * A host's first request of a registration is answered WAIT at once instead
 * of being held: it is registered then, so it can ask for a relay login
 * (below) before its next, held, request carries the relay address.
 *
 *   POST /v1/turn     body: TURN <room> <purpose> <token>
 *       TURN <host> <port> <username> <password>     or    ERR noroom|noturn|busy
 *   Only for a host whose room is registered under that token right now, so a
 *   login cannot be had without holding a room (2026-11-22).
 *   A host offers the relay address it allocates as one more candidate; see
 *   shim/turn.h. Each host gets a login of its own from Metered (METERED_APP,
 *   and the METERED_SECRET secret - the app's secret key, which never leaves
 *   Cloudflare): made for TURN_EXPIRY_S and handed out once. Metered takes up
 *   to 2 minutes to accept a new login, so a TurnPool keeps a few made ahead,
 *   topped up after each one taken and by the cron trigger. A leaked login
 *   then dies on its own instead of serving anyone for as long as the app
 *   lives (2026-11-21). Without METERED_SECRET it falls back to the one
 *   shared login of the read-only METERED_KEY, as before.
 *
 * Candidates may carry a third word, "relay": CAND <ip> <port> relay, passed
 * on as PEER <ip> <port> relay, so a guest tries it only after the direct ones.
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
		else if (w[0] === "CHECK" && w.length === 3 && !req.kind) Object.assign(req, { kind: "check", room: w[1], purpose: w[2] });
		else if (w[0] === "CAND" && (w.length === 3 || (w.length === 4 && w[3] === "relay")) && req.cands.length < 5) {
			const port = Number(w[2]);
			if (!/^(\d{1,3}\.){3}\d{1,3}$/.test(w[1]) || w[1].split(".").some((o) => Number(o) > 255) ||
			    !Number.isInteger(port) || port < 1 || port > 65535) return null;
			req.cands.push(w.length === 4 ? `${w[1]} ${port} relay` : `${w[1]} ${port}`);
		} else if (w[0] === "END") { req.end = true; break; }
		else return null;
	}
	const word = /^[A-Za-z0-9]{1,23}$/;
	if (!req.kind || !req.end || (!req.cands.length && req.kind !== "check") || !/^\d{4}$/.test(req.room) ||
	    !/^[A-Za-z0-9]{1,15}$/.test(req.purpose) ||
	    (req.kind === "host" && !word.test(req.token))) return null;
	return req;
}

// A login stops working the moment it expires, mid-game included, so one is
// handed out only while TURN_USABLE_S of it remain: a game started with it
// has at least that long.
const TURN_EXPIRY_S = 6 * 3600;
const TURN_USABLE_S = 3 * 3600;
const TURN_READY_S = 150;          // Metered: up to 2 minutes before a new login works
const TURN_POOL = 3;
const TURNS_PER_MIN = 6;           // per address; a host asks once per process

function metered(env) { return env.METERED_BASE || `https://${env.METERED_APP}.metered.live`; }

// The relay line for one login, from Metered's ICE server list for its key.
async function turnLine(env, apiKey) {
	const r = await fetch(`${metered(env)}/api/v1/turn/credentials?apiKey=${encodeURIComponent(apiKey)}`);
	if (!r.ok) return null;
	const servers = await r.json();
	// The first plain UDP turn: URL, on port 80 when there is one.
	let best = null;
	for (const s of Array.isArray(servers) ? servers : []) {
		for (const u of [].concat(s.urls || s.url || [])) {
			const m = /^turn:([A-Za-z0-9.-]+):(\d+)$/.exec(u);
			if (!m || !s.username || !s.credential) continue;
			const cand = `TURN ${m[1]} ${m[2]} ${s.username} ${s.credential}\n`;
			if (!best || m[2] === "80") best = cand;
		}
	}
	return best;
}

let turnCache = null;   // { line, until } - the shared fallback login

async function turnShared(env) {
	if (turnCache && Date.now() < turnCache.until) return turnCache.line;
	if (!env.METERED_APP || !env.METERED_KEY) return null;
	const line = await turnLine(env, env.METERED_KEY);
	if (line) turnCache = { line, until: Date.now() + 3600 * 1000 };
	return line;
}

async function turnLogin(env, ctx) {
	if (!env.METERED_SECRET) return turnShared(env);
	const pool = env.TURN.get(env.TURN.idFromName("pool"));
	const line = await pool.take();
	ctx.waitUntil(pool.fill());
	return line;
}

export default {
	async scheduled(event, env, ctx) {
		if (env.METERED_SECRET) ctx.waitUntil(env.TURN.get(env.TURN.idFromName("pool")).fill());
	},

	async fetch(request, env, ctx) {
		const url = new URL(request.url);
		if (request.method === "GET" && url.pathname === "/") return text("netplay rendezvous\n");
		if (request.method === "POST" && url.pathname === "/v1/turn") {
			const ip = request.headers.get("cf-connecting-ip") || "unknown";
			const limiter = env.LIMITS.get(env.LIMITS.idFromName(`turn ${ip}`));
			if (!(await limiter.allow(TURNS_PER_MIN))) return text("ERR busy\n", 429);
			const w = (await request.text()).trim().split(/\s+/);
			if (w.length !== 4 || w[0] !== "TURN" || !/^\d{4}$/.test(w[1]) || !/^[A-Za-z0-9]{1,15}$/.test(w[2]) ||
			    !/^[A-Za-z0-9]{1,23}$/.test(w[3])) return text("ERR bad\n", 400);
			const room = env.ROOMS.get(env.ROOMS.idFromName(`${w[1]}/${w[2]}`));
			if (!(await room.owns(w[3]))) return text("ERR noroom\n", 403);
			const line = await turnLogin(env, ctx).catch(() => null);
			return text(line || "ERR noturn\n", line ? 200 : 503);
		}
		if (request.method !== "POST" || url.pathname !== "/v1/rdv") return text("ERR bad\n", 404);
		const body = await request.text();
		if (body.length > 1024) return text("ERR bad\n", 413);
		const req = parse(body);
		if (!req) return text("ERR bad\n", 400);
		if (req.kind === "join" || req.kind === "check") {
			const ip = request.headers.get("cf-connecting-ip") || "unknown";
			const limiter = env.LIMITS.get(env.LIMITS.idFromName(ip));
			if (!(await limiter.allow(JOINS_PER_MIN))) return text("ERR busy\n", 429);
		}
		const room = env.ROOMS.get(env.ROOMS.idFromName(`${req.room}/${req.purpose}`));
		if (req.kind === "check") return text(await room.check());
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

	owns(token) { const h = this.live(); return !!h && h.token === token; }

	// CHECK: is a host waiting here for a guest? Nothing changes.
	check() { const h = this.live(); return h && !h.introduced ? "OK\n" : "ERR noroom\n"; }

	answer(cands) { return cands.map((c) => `PEER ${c}\n`).join("") + "END\n"; }

	async handle(req) {
		const h = this.live();
		if (req.kind === "join") {
			if (!h || h.introduced) return "ERR noroom\n";
			h.introduced = true;
			h.until = Date.now() + LAPSE_MS;   // still the host's while it tries this guest
			if (h.waiter) { const w = h.waiter; h.waiter = null; w(this.answer(req.cands)); }
			else h.guest = req.cands;          // between two host requests: its next one gets them
			return this.answer(h.cands);
		}
		if (h && h.token !== req.token) return "ERR taken\n";
		if (h && h.waiter) { const w = h.waiter; h.waiter = null; w("ERR replaced\n"); }
		if (h && h.guest) {
			const g = h.guest;
			h.guest = null;
			h.until = Date.now() + LAPSE_MS;
			return this.answer(g);
		}
		if (!h) {   // a new registration: answered at once, so the host can fetch a relay login
			this.host = { token: req.token, cands: req.cands, until: Date.now() + LAPSE_MS, waiter: null, guest: null };
			return "WAIT\n";
		}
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

// Logins made ahead: { line, made } in storage, oldest first. take() hands
// one out once and forgets it; fill() makes new ones up to TURN_POOL.
export class TurnPool extends DurableObject {
	constructor(ctx, env) { super(ctx, env); this.filling = null; }

	async fresh() {
		const now = Date.now();
		const pool = ((await this.ctx.storage.get("pool")) || []).filter((c) => now - c.made < TURN_USABLE_S * 1000);
		return pool;
	}

	async take() {
		const ready = Number(this.env.TURN_READY_S ?? TURN_READY_S) * 1000;
		const pool = await this.fresh();
		const i = pool.findIndex((c) => Date.now() - c.made >= ready);
		const got = i >= 0 ? pool.splice(i, 1)[0] : null;
		await this.ctx.storage.put("pool", pool);
		return got ? got.line : null;
	}

	fill() {
		if (!this.filling) this.filling = this.make().finally(() => { this.filling = null; });
		return this.filling;
	}

	async make() {
		for (let tries = 0; tries < TURN_POOL; tries++) {
			const pool = await this.fresh();
			if (pool.length >= TURN_POOL) { await this.ctx.storage.put("pool", pool); return; }
			const r = await fetch(`${metered(this.env)}/api/v1/turn/credential?secretKey=${encodeURIComponent(this.env.METERED_SECRET)}`, {
				method: "POST",
				headers: { "content-type": "application/json" },
				body: JSON.stringify({ expiryInSeconds: TURN_EXPIRY_S, label: "netplay-host" }),
			});
			if (!r.ok) return;
			const c = await r.json();
			const line = c && c.apiKey ? await turnLine(this.env, c.apiKey) : null;
			if (!line) return;
			const now = await this.fresh();
			now.push({ line, made: Date.now() });
			await this.ctx.storage.put("pool", now);
		}
	}
}
