# Bridg-r Emulator SDK

Drop-in C++ library that adds a lightweight HTTP memory server to any
[EmuLnk](https://github.com/EmuLnk)-compatible emulator fork.  Once integrated,
Theem-r's browser-based scanner can connect directly over Wi-Fi — no Bridg-r
script required.

---

## How it works

The SDK embeds a single-threaded HTTP server that listens on a configurable TCP
port (default **55355**).  It exposes four endpoints that Theem-r's scanner tab
already understands:

| Endpoint | Purpose |
|---|---|
| `GET /data` | Current game ID, hash, and platform |
| `GET /read?addr=0x…&size=N&type=int\|float` | Read one memory address |
| `GET /scan?value=N&size=N&type=int\|float` | Full or incremental RAM scan |
| `GET /reset` | Clear scan session; next scan is a full scan |

The server runs on a background thread.  Your emulator provides a single
`MemoryReader` callback — a lambda that wraps whatever safe-read function your
fork already has.  The SDK handles the rest.

---

## Requirements

| Requirement | Notes |
|---|---|
| **C++17** or later | Uses `std::optional`, structured bindings |
| **POSIX sockets** | Android, Linux, macOS — the three platforms EmuLnk targets |
| **No external dependencies** | Two files, drops straight into any CMake or Android.mk build |

---

## Integration — three steps

### 1. Add the files to your project

Copy `bridgr-server.h` and `bridgr-server.cpp` into your emulator source tree.

### 2. Start the server at emulator initialisation

```cpp
#include "bridgr-server.h"

void EmulatorInit() {
    BridgrServer::Config config{
        .port      = 55355,
        .bind_host = "0.0.0.0",   // accept connections from any interface
        .ram_start = 0x00000000,
        .ram_size  = 0x02000000,  // 32 MB — adjust for your platform
    };

    BridgrServer::GameInfo game{ "UNKNOWN", "", "PS2" };

    BridgrServer::Start(config, game,
        [](uint32_t address, uint32_t size, uint8_t* out) -> bool {
            return Memory::SafeRead(address, size, out);  // your API here
        }
    );
}
```

### 3. Keep the game info current

```cpp
void OnGameLoaded(const std::string& disc_serial, const std::string& hash) {
    BridgrServer::UpdateGameInfo({ disc_serial, hash, "PS2" });
}

void EmulatorShutdown() {
    BridgrServer::Stop();
}
```

---

## Per-emulator integration examples

---

### Dolphin-Lnk (GameCube / Wii)

Dolphin exposes `Memory::CopyFromEmu()`, which performs bounds checking and
returns gracefully on invalid addresses.

**RAM layout**

| Region | Start | Size | Notes |
|---|---|---|---|
| MEM1 (GameCube / Wii main) | `0x80000000` | 24 MB | Mirror of physical 0x00000000 |
| MEM2 (Wii extended) | `0x90000000` | 64 MB | Wii only |

```cpp
#include "bridgr-server.h"
#include "Core/HW/Memmap.h"   // Memory::CopyFromEmu

static void StartBridgrServer(const std::string& game_id,
                               const std::string& game_hash,
                               bool               is_wii) {
    BridgrServer::Config config{
        .port      = 55355,
        .bind_host = "0.0.0.0",
        .ram_start = 0x80000000,
        .ram_size  = is_wii ? 0x04000000u : 0x01800000u,  // 64 MB Wii / 24 MB GCN
    };

    BridgrServer::GameInfo game{
        .game_id   = game_id,
        .game_hash = game_hash,
        .platform  = is_wii ? "Wii" : "GCN",
    };

    BridgrServer::Start(config, game,
        [](uint32_t address, uint32_t size, uint8_t* out) -> bool {
            // CopyFromEmu is thread-safe when called outside the CPU thread;
            // if called from another context, hold the CPU lock first.
            return Memory::CopyFromEmu(out, address, size);
        }
    );
}
```

**Lifecycle hooks** — inside `Core/Boot/Boot.cpp` and `Core/Core.cpp`:

```cpp
// After game boot:
StartBridgrServer(game_id, game_hash, is_wii);

// On game stop / emulator shutdown:
BridgrServer::Stop();

// On game ID change (disc swap, etc.):
BridgrServer::UpdateGameInfo({ new_game_id, new_hash, platform });
```

---

### PPSSPP-Lnk (PlayStation Portable)

PPSSPP exposes `Memory::IsValidAddress()` + `Memory::MemcpyUnchecked()`.
Always validate before reading — PSP address space has large unmapped holes.

**RAM layout**

| Region | Start | Size | Notes |
|---|---|---|---|
| Main RAM | `0x08000000` | 32 MB | User accessible |
| VRAM | `0x04000000` | 2 MB | Rarely useful for scanning |

```cpp
#include "bridgr-server.h"
#include "Core/MemMap.h"   // Memory::IsValidAddress, Memory::MemcpyUnchecked

static void StartBridgrServer(const std::string& disc_id,
                               const std::string& game_hash) {
    BridgrServer::Config config{
        .port      = 55355,
        .bind_host = "0.0.0.0",
        .ram_start = 0x08000000,
        .ram_size  = 0x02000000,  // 32 MB main RAM
    };

    BridgrServer::GameInfo game{
        .game_id   = disc_id,
        .game_hash = game_hash,
        .platform  = "PSP",
    };

    BridgrServer::Start(config, game,
        [](uint32_t address, uint32_t size, uint8_t* out) -> bool {
            // Validate the entire range — MemcpyUnchecked does not bounds-check.
            if (!Memory::IsValidAddress(address) ||
                !Memory::IsValidAddress(address + size - 1)) {
                return false;
            }
            Memory::MemcpyUnchecked(out, address, size);
            return true;
        }
    );
}
```

**Lifecycle hooks** — inside `Core/Core.cpp`:

```cpp
// PSPLoaded callback:
StartBridgrServer(g_paramSFO.GetDiscID(), game_hash);

// PSPStopped callback:
BridgrServer::Stop();
```

---

### melonDS-Lnk (Nintendo DS)

melonDS stores main RAM as a flat byte array on the `NDS` object.  The physical
address wraps at the RAM size mask, which melonDS applies on every access.

**RAM layout**

| Region | Start | Size | Notes |
|---|---|---|---|
| Main RAM | `0x02000000` | 4 MB (NDS) / 16 MB (DSi) | Physical address |

```cpp
#include "bridgr-server.h"
#include "NDS.h"   // NDS class; MainRAM, MainRAMMask

static void StartBridgrServer(NDS* nds, const std::string& rom_id) {
    const uint32_t ram_size = nds->MainRAMMask + 1;  // 0x400000 or 0x1000000

    BridgrServer::Config config{
        .port      = 55355,
        .bind_host = "0.0.0.0",
        .ram_start = 0x02000000,
        .ram_size  = ram_size,
    };

    BridgrServer::GameInfo game{
        .game_id   = rom_id,
        .game_hash = "",
        .platform  = "NDS",
    };

    BridgrServer::Start(config, game,
        // Capture nds by pointer — it outlives the server.
        [nds](uint32_t address, uint32_t size, uint8_t* out) -> bool {
            const uint32_t ram_base = 0x02000000;
            if (address < ram_base) return false;

            const uint32_t offset = address - ram_base;
            for (uint32_t i = 0; i < size; ++i) {
                // Apply the mask exactly as melonDS does internally.
                out[i] = nds->MainRAM[(offset + i) & nds->MainRAMMask];
            }
            return true;
        }
    );
}
```

**Lifecycle hooks** — inside your frontend:

```cpp
// After NDS::Reset() / ROM load:
StartBridgrServer(nds, rom_header.game_code);

// On emulator close:
BridgrServer::Stop();
```

---

### Azahar-Lnk (Nintendo 3DS)

Azahar (Citra fork) exposes memory through the `Core::System` singleton.
`Memory().ReadBlock()` copies a byte range safely.

**RAM layout**

| Region | Start | Size | Notes |
|---|---|---|---|
| FCRAM | `0x20000000` | 128 MB (New 3DS) / 64 MB (Old 3DS) | Main application RAM |

```cpp
#include "bridgr-server.h"
#include "core/core.h"    // Core::System
#include "core/memory.h"  // Memory::Memory

static void StartBridgrServer(Core::System& system,
                               const std::string& title_id,
                               const std::string& game_hash,
                               bool               is_new_3ds) {
    BridgrServer::Config config{
        .port      = 55355,
        .bind_host = "0.0.0.0",
        .ram_start = 0x20000000,
        .ram_size  = is_new_3ds ? 0x08000000u : 0x04000000u,  // 128 MB / 64 MB
    };

    BridgrServer::GameInfo game{
        .game_id   = title_id,
        .game_hash = game_hash,
        .platform  = "3DS",
    };

    BridgrServer::Start(config, game,
        [&system](uint32_t address, uint32_t size, uint8_t* out) -> bool {
            // ReadBlock returns bytes actually read; partial read = failure.
            const std::size_t read = system.Memory().ReadBlock(
                system.Kernel().GetCurrentProcess(),
                address, out, size);
            return read == size;
        }
    );
}
```

**Lifecycle hooks** — inside your boot path:

```cpp
// After System::Load():
StartBridgrServer(system, title_id, game_hash, is_new_3ds);

// On System::Shutdown():
BridgrServer::Stop();
```

---

### RetroArch-Lnk (multi-core)

RetroArch exposes a `retro_memory_map` through its core interface.  The memory
descriptor list maps logical address ranges to host pointers.

```cpp
#include "bridgr-server.h"
#include "libretro.h"   // retro_memory_descriptor, retro_memory_map

static std::vector<retro_memory_descriptor> s_memory_map;

void OnMemoryMapAvailable(const retro_memory_map* map) {
    s_memory_map.assign(map->descriptors,
                        map->descriptors + map->num_descriptors);
}

static void StartBridgrServer(const std::string& content_path,
                               const std::string& platform) {
    // Derive scan range from the largest contiguous descriptor block.
    uint32_t scan_start = UINT32_MAX, scan_end = 0;
    for (const auto& desc : s_memory_map) {
        if (desc.ptr == nullptr) continue;
        scan_start = std::min(scan_start, static_cast<uint32_t>(desc.start));
        scan_end   = std::max(scan_end,   static_cast<uint32_t>(desc.start + desc.len));
    }

    BridgrServer::Config config{
        .port      = 55355,
        .bind_host = "0.0.0.0",
        .ram_start = scan_start,
        .ram_size  = scan_end - scan_start,
    };

    BridgrServer::GameInfo game{
        .game_id   = content_path,
        .game_hash = "",
        .platform  = platform,
    };

    BridgrServer::Start(config, game,
        [](uint32_t address, uint32_t size, uint8_t* out) -> bool {
            for (const auto& desc : s_memory_map) {
                if (desc.ptr == nullptr) continue;
                if (address < desc.start) continue;
                if (address + size > desc.start + desc.len) continue;

                const uint8_t* base = static_cast<const uint8_t*>(desc.ptr);
                std::memcpy(out, base + (address - desc.start), size);
                return true;
            }
            return false;  // address falls outside all known segments
        }
    );
}
```

**Lifecycle hooks:**

```cpp
// retro_load_game():
StartBridgrServer(rom_path, active_core_platform);

// retro_unload_game() / retro_deinit():
BridgrServer::Stop();
s_memory_map.clear();
```

---

## Build system integration

### CMake

```cmake
target_sources(YourEmulator PRIVATE
    bridgr/bridgr-server.cpp
)
target_include_directories(YourEmulator PRIVATE
    bridgr/
)
```

### Android.mk (NDK legacy builds)

```makefile
LOCAL_SRC_FILES  += bridgr/bridgr-server.cpp
LOCAL_C_INCLUDES += $(LOCAL_PATH)/bridgr
```

### Android manifest

No manifest permissions are needed when binding to `127.0.0.1`.  Binding to
`0.0.0.0` to accept Wi-Fi connections requires the `INTERNET` permission, which
most EmuLnk forks already declare:

```xml
<uses-permission android:name="android.permission.INTERNET" />
```

---

## Thread safety

| Call | Thread requirement |
|---|---|
| `Start()` | Any single thread (typically emulator main thread at boot) |
| `Stop()` | Any thread; blocks until server thread exits |
| `UpdateGameInfo()` | Any thread at any time — internally locked |
| `IsRunning()` | Any thread — atomic read |
| `MemoryReader` callback | Called from the **server's background thread** — must be safe for concurrent access |

If your emulator's memory API is not re-entrant, guard the callback with a
shared mutex:

```cpp
BridgrServer::Start(config, game,
    [](uint32_t address, uint32_t size, uint8_t* out) -> bool {
        std::shared_lock lock(g_memory_mutex);  // C++17 shared_mutex
        return Memory::SafeRead(address, size, out);
    }
);
```

---

## Troubleshooting

| Symptom | Likely cause | Fix |
|---|---|---|
| Red dot on Test in Theem-r | Server not started, wrong port, or firewall | Confirm `BridgrServer::IsRunning()` returns `true` |
| Green dot but scan returns 0 results | `ram_start` / `ram_size` mismatch | Verify range against your platform's memory map |
| Crash in `MemoryReader` | Memory API called from wrong thread | Add a mutex or restrict calls to a safe context |
| `bind()` fails on restart | Port in use from previous session | `SO_REUSEADDR` is set automatically; wait 1–2 s or change port |
