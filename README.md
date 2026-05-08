# Bridg-r

> **Memory bridge for [Theem-r](https://github.com/elbardacus/theem-r) + [EmuLnk](https://github.com/EmuLnk)-compatible emulators.**  
> Connects Theem-r's browser-based scanner to emulator RAM over Wi-Fi — no cables, no installs beyond Python.

---

> 🤖 **AI-assisted project** — Bridg-r was designed and built with the help of Claude (Anthropic).  
> Part of the Theem-r toolchain.

---

## What is Bridg-r?

Theem-r's Scanner tab lets you search live emulator RAM to find memory addresses for your HUD widgets. But browsers speak HTTP — and EmuLnk-compatible emulators (Dolphin-Lnk, PPSSPP-Lnk, melonDS-Lnk, Azahar-Lnk, RetroArch-Lnk) speak a binary UDP protocol called EMLKV2.

Bridg-r is the translator. It runs on your machine (or directly on your Android device in Termux) and sits between Theem-r and the emulator:

```
Theem-r (browser) ──HTTP──▶ Bridg-r ──UDP/EMLKV2──▶ Emulator
```

### Two ways to run Bridg-r

| Option | Best for | What you need |
|---|---|---|
| **`bridgr.py` script** | Desktop browser + Android device over Wi-Fi | Python 3.10+, same Wi-Fi network |
| **Emulator SDK** | Emulator fork devs — embed HTTP API directly in the emulator | C++17, 2 source files |

The SDK (`emulator-sdk/`) eliminates the bridge script entirely — the emulator answers Theem-r's HTTP requests directly. If you're an end user, the script is all you need.

---

## Quick Start — `bridgr.py` script

### Requirements

- Python 3.10+ — no extra packages ([download](https://www.python.org/downloads/))
- Emulator and Theem-r on the same Wi-Fi network

### Setup

**1. Set your device IP**

Open `bridgr.py` and set `DEVICE_IP` to your Android device's Wi-Fi IP address:

```python
DEVICE_IP = "192.168.1.100"   # ← your device's IP here
```

Find it at: **Android Settings → About phone → Status → IP address**

**2. Run the bridge**

```bash
python bridgr.py
```

Keep this terminal open. You'll see:

```
  Bridg-r
  ─────────────────────────────────────────────────────
  HTTP listening on  http://127.0.0.1:55355
  Emulator target    udp://192.168.1.100:55355
```

**3. Connect in Theem-r**

In Theem-r's **Scanner** tab:
- IP: `127.0.0.1`
- Port: `55355`
- Hit **Test** — a green dot means you're live

---

## On-device use (Termux)

You can run Bridg-r directly on the Android device running the emulator — no desktop or Wi-Fi needed. Everything stays local.

1. Install [Termux](https://f-droid.org/packages/com.termux/) from F-Droid
2. In Termux: `pkg install python`
3. Copy `bridgr.py` to your device (ADB, Termux file access, etc.)
4. Set `DEVICE_IP = "127.0.0.1"` in `bridgr.py`
5. Run `python bridgr.py` in Termux
6. Open Theem-r in Chrome on the same device
7. Scanner tab → IP: `127.0.0.1` → Port: `55355` → Test

---

## API endpoints

Bridg-r exposes the same HTTP API whether you use the script or the embedded SDK:

| Endpoint | Description |
|---|---|
| `GET /data` | EMLKV2 handshake → returns `{ isConnected, serial, platform, hash }` |
| `GET /scan?value=N&size=N&type=int\|float` | Full or incremental RAM scan |
| `GET /read?addr=0x…&size=N&type=int\|float` | Read a single address |
| `GET /reset` | Clear scan session — next scan is a full scan |

All responses are JSON. All endpoints include CORS headers so Theem-r can call them from any origin.

### Scan session behaviour

- **First `/scan` call** → full RAM scan for the platform (PS2 ≈ 32 round-trips over UDP)
- **Subsequent `/scan` calls** → filter scan, re-reads only surviving candidates (fast)
- **`/reset`** → clears candidates; next scan is full again

---

## RAM ranges by platform

Bridg-r selects the correct scan range automatically once the platform is known from the EMLKV2 handshake:

| Platform | Range | Size |
|---|---|---|
| PS2 | `0x00000000 – 0x02000000` | 32 MB |
| PS1 | `0x00000000 – 0x00200000` | 2 MB |
| PSP | `0x08000000 – 0x0A000000` | 32 MB |
| GameCube | `0x80000000 – 0x81800000` | 24 MB |
| Wii | MEM1 + MEM2 | 88 MB |
| SNES | `0x7E0000 – 0x800000` | 128 KB |
| NDS | `0x02000000 – 0x02400000` | 4 MB |
| 3DS | `0x14000000 – 0x1C000000` | 128 MB |
| GBA | EWRAM + IWRAM | 288 KB |
| Genesis | `0xFF0000 – 0x1000000` | 64 KB |

---

## Emulator SDK

If you maintain an EmuLnk emulator fork and want to give users a bridgeless
experience, the SDK lets you embed the HTTP API directly in the emulator binary.

See **[emulator-sdk/README.md](emulator-sdk/README.md)** for:
- Integration steps (3 lines of code at boot)
- Per-emulator copy-paste examples for Dolphin-Lnk, PPSSPP-Lnk, melonDS-Lnk, Azahar-Lnk, RetroArch-Lnk
- CMake + Android.mk build snippets
- Thread safety guide

---

## Troubleshooting

| Symptom | Fix |
|---|---|
| Red dot in Theem-r scanner | Check `DEVICE_IP` in `bridgr.py` matches your device's current Wi-Fi IP |
| "No response from emulator" | Confirm a game is loaded; confirm `DEVICE_PORT` matches the emulator's UDP port (default 55355) |
| Scan returns 0 results | Run `/data` first to populate the platform — or set `DEVICE_IP` and run Test in the scanner |
| Port already in use | Another Bridg-r instance is running. Close it, or change `HTTP_PORT` |
| Works on Wi-Fi but not USB | ADB forward is TCP-only and can't tunnel UDP. Use Wi-Fi or Termux on-device instead |

---

## License

MIT — see [LICENSE](LICENSE).  
Free to use, fork, modify, and distribute.

*Part of the [Theem-r](https://github.com/elbardacus/theem-r) toolchain.*
