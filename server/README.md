# CrashRecomp Direct Online Relay Server

Lightweight, zero-dependency C++20 UDP rendezvous (NAT hole-punching) and relay server (`CMR1` protocol) for CrashRecomp online multiplayer.

## Features
- **6-character room codes (`XXX-XXX`)** — hosts never expose their IP address in invite codes.
- **Instant CGNAT-safe connection** — game and lobby traffic flows through the relay immediately, with zero port forwarding or VPN required.
- **Automatic P2P hole-punching upgrade** — exchanges external & LAN endpoints so peers upgrade transparently to direct UDP whenever NAT permits.
- **Network impairment simulator** — `--latency-ms <one-way-ms>` and `--loss-pct <0..50>` for reproducible real-internet testing.
- **Zero external dependencies** — pure C++20 + Winsock2/POSIX sockets; builds with `toolchain/llvm-mingw` on Windows or `g++`/`clang++` on Linux.

## Connect from CrashRecomp (In-Game)
1. Open **MULTIPLAYER > RELAY** in the main menu.
2. Type or paste (`Ctrl+V`) your server address, e.g. `your-vps.example.com:47820`, and press **DONE / Enter** (saved automatically to `userdata/settings.toml`).
3. Host creates a room (`HOST GAME`) and shares the 6-letter code (`XXX-XXX` — click the code or press `Ctrl+C` in the lobby to copy it).
4. Friends join via `FIND GAME > ENTER CODE` (or `Ctrl+V`).

You can also configure it via `userdata/settings.toml`:
```toml
[multiplayer]
relay = "your-vps.example.com:47820"
```
Or override per launch with `CRASH_MP_RELAY=your-vps.example.com:47820` (`CRASH_MP_RELAY=0` disables; `CRASH_MP_RELAY_ONLY=1` forces pure relay without P2P upgrade).

## Build & Run Locally (Windows)
```bat
toolchain\llvm-mingw\bin\clang++.exe -std=c++20 -O2 -static server\crash_relay.cpp -lws2_32 -o build\crash_relay.exe
build\crash_relay.exe --port 47820
```

## Deploy Option 1 — Docker Compose (Any VPS / Oracle Cloud Free Tier / Hetzner)
Open UDP port `47820` in your VPS firewall, then:
```bash
cd server
docker compose up -d --build
```

## Deploy Option 2 — Bare Linux VPS (systemd)
```bash
g++ -std=c++20 -O2 -s server/crash_relay.cpp -o /usr/local/bin/crash_relay
sudo cp server/crash_relay.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now crash_relay
```

## Deploy Option 3 — Fly.io (UDP)
```bash
cd server
fly apps create <your-unique-name>
fly ips allocate-v4 --shared=false
fly deploy --app <your-unique-name>
```
`server/fly.toml` already sets `RELAY_BIND=fly-global-services` (required by Fly.io for UDP return routing) and defaults to region `gru` (Sao Paulo).
