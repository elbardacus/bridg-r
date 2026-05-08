/**
 * @file bridgr-server.h
 * @brief Bridg-r HTTP Scanner Server — drop-in integration for EmuLnk emulator forks.
 *
 * Embeds a lightweight HTTP server that exposes emulator memory to the Theem-r
 * browser-based theme builder, enabling live memory scanning and game auto-detection
 * without requiring the separate Bridg-r bridge script.
 *
 * ## Integration (three steps)
 *
 * 1. Copy bridgr-server.h and bridgr-server.cpp into your emulator project.
 * 2. Call BridgrServer::Start() once the emulator initialises, providing a
 *    MemoryReader callback that wraps your existing memory API.
 * 3. Call BridgrServer::UpdateGameInfo() whenever the loaded game changes.
 *
 * ### Minimal example
 * @code
 *   #include "bridgr-server.h"
 *
 *   void EmulatorInit() {
 *       BridgrServer::Config config{
 *           .port      = 55355,
 *           .ram_start = 0x00000000,
 *           .ram_size  = 0x02000000,   // 32 MB
 *       };
 *       BridgrServer::GameInfo game{ "SLUS-20946", "", "PS2" };
 *
 *       BridgrServer::Start(config, game,
 *           [](uint32_t address, uint32_t size, uint8_t* out) -> bool {
 *               return Memory::SafeRead(address, size, out);   // your API here
 *           }
 *       );
 *   }
 *
 *   void OnGameLoaded(const std::string& serial, const std::string& hash) {
 *       BridgrServer::UpdateGameInfo({ serial, hash, "PS2" });
 *   }
 *
 *   void EmulatorShutdown() {
 *       BridgrServer::Stop();
 *   }
 * @endcode
 *
 * ## Exposed endpoints
 * | Endpoint                                    | Purpose                                    |
 * |---------------------------------------------|--------------------------------------------|
 * | `GET /data`                                 | Current game ID + platform (auto-detect)   |
 * | `GET /read?addr=0x...&size=N&type=int|float`| Read a single memory address               |
 * | `GET /scan?value=N&size=N&type=int|float`   | Full or incremental RAM scan               |
 * | `GET /reset`                                | Clear scan session; next scan is full      |
 * | `OPTIONS *`                                 | CORS preflight (handled automatically)     |
 *
 * ## Requirements
 * - C++17 or later
 * - POSIX sockets (Android, Linux, macOS)
 * - No external dependencies
 */

#pragma once

#include <cstdint>
#include <functional>
#include <string>


namespace BridgrServer {

// ── Public types ───────────────────────────────────────────────────────────────

/**
 * @brief Callback the emulator provides to read bytes from emulator RAM.
 *
 * The server calls this function from its own thread.  Implementations must
 * be thread-safe or use an appropriate lock if the emulator's memory API
 * is not re-entrant.
 *
 * @param address  Starting byte address within emulator RAM.
 * @param size     Number of bytes to read (1–65536).
 * @param out      Caller-allocated buffer of at least `size` bytes.
 * @return true    Read succeeded; `out` contains valid data.
 * @return false   Address is unmapped, out of range, or emulator not ready.
 */
using MemoryReader = std::function<bool(uint32_t address, uint32_t size, uint8_t* out)>;

/**
 * @brief Metadata about the currently running game.
 *
 * Supply this at Start() and refresh via UpdateGameInfo() each time the
 * loaded game changes (or when the emulator returns to the menu).
 */
struct GameInfo {
    std::string game_id;    ///< Disc serial or ROM ID — e.g. "SLUS-20946", "RMCE01"
    std::string game_hash;  ///< Content hash for profile matching (may be empty)
    std::string platform;   ///< Platform string — e.g. "PS2", "Wii", "PSP"
};

/**
 * @brief Server configuration.  All fields have sensible defaults.
 */
struct Config {
    uint16_t    port       = 55355;       ///< TCP port the HTTP server listens on
    std::string bind_host  = "0.0.0.0";  ///< Bind address.  Use "127.0.0.1" to
                                          ///< restrict to on-device access only.
    uint32_t    ram_start  = 0x00000000; ///< First scannable address (inclusive)
    uint32_t    ram_size   = 0x02000000; ///< Scannable region size in bytes (default 32 MB)
};


// ── Public API ─────────────────────────────────────────────────────────────────

/**
 * @brief Start the HTTP scanner server on a background thread.
 *
 * If the server is already running it is stopped and restarted with the new
 * configuration.  The scan session state is cleared on every start.
 *
 * @param config  Port, bind address, and RAM range to scan.
 * @param game    Initial game metadata broadcast via `/data`.
 * @param reader  Memory read callback implemented by the emulator.
 */
void Start(const Config& config, const GameInfo& game, MemoryReader reader);

/**
 * @brief Stop the HTTP server and join the background thread.
 *
 * Blocks until the server thread exits.  Safe to call when the server is
 * not running.
 */
void Stop();

/**
 * @brief Replace the current game metadata.
 *
 * Thread-safe — call from any thread, including the emulator main thread.
 * The new values are returned by the next `/data` request.
 *
 * @param game  Updated game info.
 */
void UpdateGameInfo(const GameInfo& game);

/**
 * @brief Query whether the background server thread is currently active.
 */
[[nodiscard]] bool IsRunning();


} // namespace BridgrServer
