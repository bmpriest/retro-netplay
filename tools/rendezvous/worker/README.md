# Netplay rendezvous on Cloudflare Workers

The rendezvous server (`../rendezvous.c`) as a Worker: it introduces two
devices that want to play over the internet and nothing else - no game
traffic, no passkey. Same rules as the C server, over one HTTP POST:

    POST /v1/rdv            (text/plain)
    NETPLAY-RDV 1
    HOST <room> <purpose> <token>     or   JOIN <room> <purpose>
    CAND <ipv4> <port>                1 to 4
    END

The answer is `PEER <ip> <port>` lines and `END`, `WAIT` (a host nobody joined
within 25 s; it asks again at once), or `ERR noroom|taken|replaced|bad|busy`.
A Durable Object per room holds the waiting host in memory; another per client
address limits joins to 60 a minute, so walking the 10000 room numbers is slow.
Nothing is written to storage.

## Deploy (once)

    cd tools/rendezvous/worker
    npm install
    npx wrangler login
    npx wrangler secret put METERED_SECRET   # Metered app's secret key
    npx wrangler deploy

`METERED_SECRET` gives each host a TURN login of its own (6 h, handed out
once, only to a host with its room registered, made a few at a time ahead
because Metered needs up to 2 minutes to accept a new one; a cron trigger
keeps them made). Without it the Worker hands every registered host the same
login from the read-only `METERED_KEY`. That is how the live Worker runs
(2026-11-28): with `METERED_SECRET` set, Metered took about 3 minutes to
issue a new login, longer than a host waits, and those sessions found no
relay. Most sessions should go direct; leave `METERED_KEY` unset to turn
TURN off.

Then, in the Cloudflare dashboard, give it a hostname on your domain: Workers &
Pages > netplay-rendezvous > Settings > Domains & Routes > Add > Custom domain,
e.g. `netplay.example.com`.

**Plain HTTP must reach it.** Stock NextUI has no CA bundle, so devices cannot
verify HTTPS; they talk `http://`. Under SSL/TLS > Edge Certificates, "Always
Use HTTPS" must be off - or, to keep it on for the rest of the domain, add a
Configuration Rule for this hostname that turns it off. That is safe here:
pairing is protected by the passkey's key exchange (shim/pipe.c), not by the
transport; the rendezvous only ever carries room numbers and addresses.
A device that has a CA bundle and libcurl can use `https://` as well.

On each device:

    ctl set rendezvous http://netplay.example.com

Free plan: 100k Worker requests a day; a waiting host makes about 150 an hour.

## Test locally

`shim/test/inet.sh` runs it under `wrangler dev` and pairs two harnesses
through it once `npm install` has been done here. By hand:

    npx wrangler dev --port 8787
    curl -X POST --data-binary $'JOIN 1234 game\nCAND 1.2.3.4 5\nEND\n' http://127.0.0.1:8787/v1/rdv
