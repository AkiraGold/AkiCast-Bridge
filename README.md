# AkiCast Bridge

Headless ALSA capture → AirPlay bridge for Linux (Mac mini / Debian). Captures the selected input, streams it through **[AkiCast-lib](https://github.com/AkiraGold/AkiCast-lib)** to an AirPlay receiver, and exposes a paired HTTP control API for **AkiCast Win**.

## What it does

- Discovers ALSA capture PCMs and advertises only detected inputs (or a built-in test tone without ALSA)
- Passes the negotiated ALSA rate to AkiCast-lib, which resamples to the AirPlay 44.1 kHz output rate
- Enables the selected capture control and sets its hardware gain to 0 dB when supported
- Applies per-input software gain from AkiCast Win
- AirPlay connect / disconnect, volume, latency (auto / fixed)
- One-shot pairing → long-lived bearer token, stored in the data directory
- Measured capture delay (`capture_ms`) and queued audio (`queued`) in the status, so AkiCast Win can show the Bridge's own share of latency
- Reports its version in the status API and in the mDNS announcement
- mDNS advertise `_akicast-bridge._tcp` (TXT: `name`, `ver`, `paired`)
- HTTP JSON API on port **7411** (override with `AKICAST_BRIDGE_PORT`)

## Stack

- **Language:** C++20
- **Native:** AkiCast-lib (static) + OpenSSL 3 + ALSA
- **HTTP:** cpp-httplib (vendored)
- **Container:** Debian bookworm-slim (host networking, `/dev/snd` passed through)
- **Target:** Linux (sine capture fallback when built without ALSA)

## Setup

Needs CMake ≥ 3.19, OpenSSL 3, ALSA (`libasound2-dev`), and a checkout of AkiCast-lib beside this repo (`../AkiCast lib`).

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DAKICAST_LIB_DIR="$HOME/src/AkiCast-lib"
cmake --build build -j

./build/akicast_bridge --data-dir ./data
```

Docker (recommended on the Mini: restarts with the daemon, and the token lives in a host folder):

```bash
./scripts/docker-build.sh
docker run -d --name akicast-bridge --restart unless-stopped \
  --network host --device /dev/snd \
  -v "$HOME/src/AkiCast-Bridge/data:/var/lib/akicast-bridge" \
  akicast-bridge:latest
```

The bind-mounted `data/` folder holds the pairing token. Keep it when you recreate the container, or the paired AkiCast Win will need to pair again.

Env: `AKICAST_BRIDGE_NAME`, `AKICAST_BRIDGE_PORT`, `AKICAST_BRIDGE_ALSA_DEVICE` (selects a discovered device), `AKICAST_BRIDGE_UNPAIR=1`.

### Resetting the pairing

Start the Bridge once with `AKICAST_BRIDGE_UNPAIR=1`, which removes the token at startup. Then recreate it without that variable, so the next pairing survives restarts. Leaving the variable set clears the pairing on every start.

On a firewalled host, allow LAN TCP to the API port:

```bash
sudo ufw allow from 10.0.0.0/24 to any port 7411 proto tcp comment 'AkiCast Bridge HTTP'
```

## API (paired)

`Authorization: Bearer <token>` on all routes except `POST /v1/pair` (unpaired only) and `GET /v1/health`.

| Method | Path | Purpose |
|--------|------|---------|
| GET | `/v1/health` | Liveness, no auth |
| POST | `/v1/pair` | Issue token (once) |
| POST | `/v1/unpair` | Clear token |
| GET | `/v1/status` | Phase, version, volume, latency, capture delay, stats |
| GET | `/v1/sources` | Available ALSA capture inputs |
| POST | `/v1/sources/:id/select` | Select source |
| POST | `/v1/sources/:id/gain` | Set source gain to `{ "value": 0–100 }` |
| POST | `/v1/receivers/discover` | mDNS AirPlay scan |
| GET | `/v1/receivers` | Last scan results |
| POST | `/v1/connect` | `{ "host", "port" }` |
| POST | `/v1/disconnect` | Stop stream |
| POST | `/v1/volume` | `{ "value": 0–100 }` |
| POST | `/v1/latency` | `{ "auto": true }` or `{ "auto": false, "ms": N }` |

**Latency fields in `/v1/status`**

- `latency_now_ms`: the receiver-side setting in use (AirPlay timing offset), not a measured buffer.
- `capture_ms`: measured ALSA capture delay (the period just read plus frames still queued in ALSA), smoothed.
- `queued`: frames waiting in the library's send queue (44.1 kHz stereo; ÷ 44.1 for ms).

The Bridge's own share is `capture_ms + queued / 44.1`. That's the same method AkiCast Win uses in Bridge mode. The HomePod's output delay isn't measured by either side.

## Scripts

```bash
./build/akicast_bridge --data-dir ./data
./scripts/docker-build.sh
```

## Layout

```text
src/bridge.*            session + pairing + status
src/alsa_capture.cpp    ALSA capture (or sine fallback) and capture delay
src/http_api.cpp        JSON control plane
src/mdns_advertise.cpp  _akicast-bridge._tcp announcer
src/version.hpp         reported version
src/main.cpp
third_party/httplib.h
Dockerfile
scripts/docker-build.sh stages lib + sources into a clean build context
```

## License

All rights reserved.
