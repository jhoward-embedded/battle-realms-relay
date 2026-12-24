# Battle Realms Relay

A tiny TCP/WebSocket relay for online Battle Realms multiplayer. The host registers a room, players join it, and the relay forwards game traffic between them. It never runs the simulation and contains no game assets.

## Run locally

```sh
g++ -O2 -std=c++20 -pthread -Iengine tools/relay_server.cpp engine/relay.cpp -o relay_server
PORT=8080 ./relay_server
```

The same port accepts:

- raw TCP relay connections,
- WebSocket connections (RFC 6455),
- `GET /health` (returns `200 ok`, used by hosting health checks).

## Deploy on Render

This repository includes `render.yaml` and a `Dockerfile`.

1. In Render, choose **New -> Blueprint** and select this repository.
2. Render creates the `battle-realms-relay` web service from `render.yaml` (free plan, Docker, health check at `/health`).
3. Open the service URL; `GET /health` should return `ok`.

To keep the free instance from sleeping, point a free uptime monitor (or a cron job) at:

```
https://<your-service>.onrender.com/health
```

every 5-10 minutes.

### Multiplayer diagnostics

Open the Render service's **Logs** view and search for `relay_desync` or
`relay_turn`. The relay compares each player's reported turn hash with the
host's authoritative hash and logs a mismatch with a temporary room diagnostic
ID, peer number, turn, and both hashes. It also logs each side's first 16 turns
so missing turn traffic can be distinguished from a hash mismatch. Nearby
`relay_peer_join` lines map peer numbers to the order players connected. It
does not log room codes, player names, or network addresses. These diagnostics
are emitted by the deployed service after this repository's updated build is
live.

## Connecting

In the game's LAN screen, enter:

- **Relay server:** the relay hostname (for example `your-service.onrender.com`)
- **Room:** a shared code (letters, digits, `-`, `_`)
- **WS:** on for Render (HTTPS/WSS)

The host taps **Host Relay**, picks the map, and starts the lobby. Players enter the same relay and room and tap **Join Relay**.

## Notes

- Render terminates TLS, so the public endpoint is `wss://`. The in-game client must use a TLS WebSocket transport for a hosted relay; the relay itself only needs plain HTTP/WebSocket inside the container.
- Room codes are shared secrets. There is no account system or encryption inside the relay; anyone with the room code can join, and the host can kick players.
- The free Render instance may restart, which drops active rooms.
