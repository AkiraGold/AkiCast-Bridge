# AkiCast Bridge

Headless ALSA capture → AirPlay bridge for Linux (Mac mini / Debian). Captures the selected input, streams it through **[AkiCast-lib](https://github.com/AkiraGold/AkiCast-lib)** to an AirPlay receiver, and exposes a paired HTTP control API for **AkiCast Win** and **AkiCast Mac**. Several apps can control it at once.

## What it does

- Discovers ALSA capture PCMs and advertises only detected inputs (or a built-in test tone without ALSA)
- Stream format 44.1 or 48 kHz, 16 or 24-bit. Capture opens at the stream rate (32-bit samples for 24-bit streams); AkiCast-lib resamples only if the hardware negotiates another rate
- Enables the selected capture control and sets its hardware gain to 0 dB when supported
- Mixes any number of inputs, each with its own software gain and on/off switch. Set from the apps and remembered across restarts. If none of the chosen inputs is connected, the first available one stands in until the stream ends
- One input sets the pace and the others are kept in step with it, so separate sound cards can be mixed without clicks. A single input passes through with only its gain applied
- AirPlay connect / disconnect, volume, latency (auto / fixed)
- Pairing with a 6-digit code. Each device gets its own token and can be removed on its own; only token hashes are stored
- Measured capture delay (`capture_ms`) and queued audio (`queued`) in the status, so the apps can show the Bridge's own share of latency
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

Docker (recommended on the Mini: restarts with the daemon, and pairings live in a host folder):

```bash
./scripts/docker-build.sh
docker run -d --name akicast-bridge --restart unless-stopped \
  --network host --device /dev/snd \
  -v "$HOME/src/AkiCast-Bridge/data:/var/lib/akicast-bridge" \
  akicast-bridge:latest
```

The bind-mounted `data/` folder holds the paired devices, the stream format, and the chosen inputs with their gains. Keep it when you recreate the container, or every app will need to pair again.

Env: `AKICAST_BRIDGE_NAME`, `AKICAST_BRIDGE_PORT`, `AKICAST_BRIDGE_ALSA_DEVICE` (selects a discovered device), `AKICAST_BRIDGE_OPEN_PAIRING=1` (see Pairing).

### Pairing

- **First device:** press **Bridge** in AkiCast Win, or open AkiCast Mac. The Bridge writes a code to its log: `docker logs akicast-bridge`.
- **More devices:** press **Add device** in an app that's already paired and type the code it shows into the new one.

A code works once, lasts 2 minutes and stops working after 5 wrong tries.

To skip the code for the first device, start the Bridge with `AKICAST_BRIDGE_OPEN_PAIRING=1` (Docker: `-e AKICAST_BRIDGE_OPEN_PAIRING=1`). While nothing is paired, the first app to ask within 5 minutes of the start is then let in, whoever that is, so only use it on a network you trust.

If no paired device is left, remove all pairings and start over:

```bash
docker exec akicast-bridge rm /var/lib/akicast-bridge/devices
docker restart akicast-bridge
```

The API is plain HTTP, so someone who can intercept traffic on your network could read a token. Keep the port inside a network you trust.

On a firewalled host, allow LAN TCP to the API port:

```bash
sudo ufw allow from 10.0.0.0/24 to any port 7411 proto tcp comment 'AkiCast Bridge HTTP'
```

## API (paired)

`Authorization: Bearer <token>` on all routes except `POST /v1/pair` and `GET /v1/health`.

| Method | Path | Purpose |
|--------|------|---------|
| GET | `/v1/health` | Liveness, no auth |
| POST | `/v1/pair` | `{ "code", "name" }` → `{ "token", "bridge_name" }`. With an empty code, the error says where to find one. Requests with an `Origin` header (browsers) are refused |
| POST | `/v1/pair/code` | New code for adding a device |
| GET | `/v1/devices` | Paired devices; `current` marks the caller |
| DELETE | `/v1/devices/:id` | Remove a device, the caller included |
| GET | `/v1/status` | Phase, version, volume, latency, capture delay, stats |
| GET | `/v1/sources` | Available ALSA capture inputs |
| POST | `/v1/inputs/:id` | Add a source to the mix or change it: `{ "gain": 0–100, "enabled": true\|false, "replaces": "<id>" }`, all optional. `replaces` takes that input's place |
| DELETE | `/v1/inputs/:id` | Take a source out of the mix |
| POST | `/v1/receivers/discover` | mDNS AirPlay scan |
| GET | `/v1/receivers` | Last scan results |
| POST | `/v1/connect` | `{ "host", "port" }` |
| POST | `/v1/disconnect` | Stop stream |
| POST | `/v1/volume` | `{ "value": 0–100 }` |
| POST | `/v1/latency` | `{ "auto": true }` or `{ "auto": false, "ms": N }` |
| POST | `/v1/format` | `{ "rate": 44100\|48000, "bits": 16\|24 }`; reconnects if streaming, remembered across restarts |

**Latency fields in `/v1/status`**

- `latency_now_ms`: the receiver-side setting in use (AirPlay timing offset), not a measured buffer.
- `capture_ms`: measured ALSA capture delay (the period just read plus frames still queued in ALSA), smoothed. With several inputs it is that of the one setting the pace; the others are about 15 ms later.
- `queued`: frames waiting in the library's send queue, at `sample_rate`.

The Bridge's own share is `capture_ms + queued × 1000 / sample_rate`. That's the same method the apps use. The HomePod's output delay isn't measured by either side.

## Scripts

```bash
./build/akicast_bridge --data-dir ./data
./scripts/docker-build.sh
```

## Layout

```text
src/bridge.*            session + status
src/input_mixer.*       mixes inputs that run on their own clocks
src/pairing.*           codes, tokens and paired devices
src/alsa_capture.cpp    ALSA capture, one thread per input (or sine fallback), and capture delay
src/http_api.cpp        JSON control plane
src/mdns_advertise.cpp  _akicast-bridge._tcp announcer
src/version.hpp         reported version
src/main.cpp
tests/                  targets akicast_bridge_pairing_test and akicast_bridge_input_mixer_test
third_party/httplib.h
Dockerfile
scripts/docker-build.sh stages lib + sources into a clean build context
```

## Disclaimer

AkiCast is an independent, unofficial project. It is not affiliated with, endorsed by, or sponsored by Apple Inc. AirPlay, HomePod, Apple TV and HomeKit are trademarks of Apple Inc., used here only to describe compatibility with those products. The software is provided as is, without warranty. Use it only with devices and networks you own or are authorised to use.

## License

All rights reserved.
