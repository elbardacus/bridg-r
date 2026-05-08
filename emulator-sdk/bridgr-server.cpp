/**
 * @file bridgr-server.cpp
 * @brief Bridg-r HTTP Scanner Server — implementation.
 *
 * See bridgr-server.h for integration instructions and API documentation.
 */

#include "bridgr-server.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

// POSIX socket headers — Android / Linux / macOS
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>


namespace BridgrServer {

// ═══════════════════════════════════════════════════════════════════════════════
// SECTION: Constants
// ═══════════════════════════════════════════════════════════════════════════════

/// HTTP receive buffer.  Enough for a single-line GET request with query params.
static constexpr size_t kReceiveBufferSize = 4096;

/// Chunk size for full RAM scans.  64 KB per MemoryReader call balances
/// throughput with the overhead of per-call safety checks in the emulator.
static constexpr size_t kScanChunkSize = 65536;

/// Cap scan results before they grow large enough to cause allocation problems
/// or slow down JSON serialisation.  The UI paginates anyway.
static constexpr size_t kMaxScanResults = 100'000;

/// Backlog depth for listen(). 8 is far more than a single browser tab needs.
static constexpr int kListenBacklog = 8;

/// accept() timeout in seconds.  The server loop wakes at least this often
/// to check the g_running flag, so Stop() latency is bounded by this value.
static constexpr int kAcceptTimeoutSeconds = 1;


// ═══════════════════════════════════════════════════════════════════════════════
// SECTION: Internal types
// ═══════════════════════════════════════════════════════════════════════════════

/// Which numeric family a scan or read is operating on.
enum class DataType { UnsignedInt, Float };

/// A fully-resolved scan target — type, width, and encoded bytes for comparison.
struct TypedTarget {
    DataType             data_type;
    uint32_t             size;          ///< byte width: 1, 2, 4, or 8
    std::vector<uint8_t> encoded;       ///< little-endian bytes to match against RAM
    double               display_value; ///< original numeric value, for JSON responses
};

/// Parsed HTTP request — only the fields we need.
struct HttpRequest {
    std::string method;
    std::string path;
    std::unordered_map<std::string, std::string> params;
};

/// All mutable server state in one place for clear lifetime management.
struct ServerState {
    Config       config;
    MemoryReader memory_reader;

    GameInfo     game_info;
    std::mutex   game_info_mutex;

    std::vector<uint32_t> scan_candidates; ///< addresses surviving from the last scan
    bool                  has_candidates = false;
    std::mutex            scan_mutex;
};


// ═══════════════════════════════════════════════════════════════════════════════
// SECTION: Global state
// ═══════════════════════════════════════════════════════════════════════════════

// A single server instance per process.  Static globals are appropriate here
// because the emulator process itself is the singleton.
static ServerState       g_state;
static std::thread       g_server_thread;
static std::atomic<bool> g_running{false};
static int               g_server_fd = -1;


// ═══════════════════════════════════════════════════════════════════════════════
// SECTION: Value encoding / decoding
// ═══════════════════════════════════════════════════════════════════════════════

/**
 * @brief Pack a numeric value into raw little-endian bytes.
 *
 * Used to produce the byte pattern we search for in RAM during a scan.
 */
static std::vector<uint8_t> EncodeValue(double value, DataType type, uint32_t size) {
    std::vector<uint8_t> bytes(size, 0);

    if (type == DataType::Float) {
        if (size == 4) {
            auto f = static_cast<float>(value);
            std::memcpy(bytes.data(), &f, 4);
        } else {
            std::memcpy(bytes.data(), &value, 8);
        }
    } else {
        auto integer = static_cast<uint64_t>(value);
        std::memcpy(bytes.data(), &integer, size);
    }

    return bytes;
}

/**
 * @brief Decode raw little-endian bytes into a JSON number string.
 *
 * Floats are formatted with enough precision to round-trip reliably but
 * without spurious trailing digits (e.g. "85.5" not "85.500000").
 */
static std::string DecodeToJsonNumber(const uint8_t* raw, DataType type, uint32_t size) {
    if (type == DataType::Float) {
        double value = 0.0;
        if (size == 4) {
            float f;
            std::memcpy(&f, raw, 4);
            value = static_cast<double>(f);
        } else {
            std::memcpy(&value, raw, 8);
        }

        // Use enough decimal places for a float32 but strip needless trailing zeros.
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.6g", value);
        return buf;
    }

    // Unsigned little-endian integer
    uint64_t integer = 0;
    std::memcpy(&integer, raw, std::min(size, static_cast<uint32_t>(sizeof(integer))));
    return std::to_string(integer);
}

/**
 * @brief Validate and construct a TypedTarget from string parameters.
 *
 * @param value_str  Raw value string from the query string.
 * @param size_str   Raw size string from the query string.
 * @param type_str   "float" or "int" (default int).
 * @return Populated TypedTarget, or nullopt if any parameter is invalid.
 */
static std::optional<TypedTarget> ParseTypedTarget(const std::string& value_str,
                                                    const std::string& size_str,
                                                    const std::string& type_str) {
    if (value_str.empty() || size_str.empty()) return std::nullopt;

    TypedTarget target;
    target.data_type = (type_str == "float") ? DataType::Float : DataType::UnsignedInt;

    try {
        target.size          = static_cast<uint32_t>(std::stoul(size_str));
        target.display_value = std::stod(value_str);
    } catch (...) {
        return std::nullopt;
    }

    if (target.size == 0 || target.size > 8) return std::nullopt;

    target.encoded = EncodeValue(target.display_value, target.data_type, target.size);
    return target;
}


// ═══════════════════════════════════════════════════════════════════════════════
// SECTION: HTTP parsing
// ═══════════════════════════════════════════════════════════════════════════════

/**
 * @brief Decode a single percent-encoded character sequence.
 * Only handles the subset we're likely to see in numeric query params.
 */
static std::string UrlDecode(std::string_view input) {
    std::string result;
    result.reserve(input.size());

    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '%' && i + 2 < input.size()) {
            char hex[3] = { input[i + 1], input[i + 2], '\0' };
            result += static_cast<char>(std::strtol(hex, nullptr, 16));
            i += 2;
        } else if (input[i] == '+') {
            result += ' ';
        } else {
            result += input[i];
        }
    }
    return result;
}

/**
 * @brief Parse "key=value&key2=value2" into a string-to-string map.
 */
static std::unordered_map<std::string, std::string> ParseQueryString(std::string_view query) {
    std::unordered_map<std::string, std::string> params;
    size_t pos = 0;

    while (pos < query.size()) {
        const size_t eq_pos  = query.find('=', pos);
        if (eq_pos == std::string_view::npos) break;

        const size_t amp_pos = query.find('&', eq_pos + 1);
        const size_t val_end = (amp_pos == std::string_view::npos) ? query.size() : amp_pos;

        const std::string key = UrlDecode(query.substr(pos, eq_pos - pos));
        const std::string val = UrlDecode(query.substr(eq_pos + 1, val_end - eq_pos - 1));

        params.emplace(key, val);
        pos = (amp_pos == std::string_view::npos) ? query.size() : amp_pos + 1;
    }

    return params;
}

/**
 * @brief Parse a raw HTTP receive buffer into an HttpRequest.
 *
 * Only the request line is needed — we discard the headers.
 *
 * @return Parsed request, or nullopt if the buffer is malformed.
 */
static std::optional<HttpRequest> ParseRequest(std::string_view raw) {
    const size_t line_end = raw.find("\r\n");
    if (line_end == std::string_view::npos) return std::nullopt;

    std::string_view request_line = raw.substr(0, line_end);

    // Split: METHOD SP PATH[?QUERY] SP HTTP-version
    const size_t method_end = request_line.find(' ');
    if (method_end == std::string_view::npos) return std::nullopt;

    const size_t path_start = method_end + 1;
    const size_t path_end   = request_line.find(' ', path_start);
    if (path_end == std::string_view::npos) return std::nullopt;

    const std::string_view full_path = request_line.substr(path_start, path_end - path_start);
    const size_t           query_pos = full_path.find('?');

    HttpRequest req;
    req.method = std::string(request_line.substr(0, method_end));
    req.path   = std::string(query_pos == std::string_view::npos
                                 ? full_path
                                 : full_path.substr(0, query_pos));

    if (query_pos != std::string_view::npos) {
        req.params = ParseQueryString(full_path.substr(query_pos + 1));
    }

    return req;
}

/**
 * @brief Retrieve a query param value, returning an empty string if absent.
 */
static const std::string& GetParam(const std::unordered_map<std::string, std::string>& params,
                                   const std::string& key) {
    static const std::string kEmpty;
    const auto it = params.find(key);
    return (it != params.end()) ? it->second : kEmpty;
}


// ═══════════════════════════════════════════════════════════════════════════════
// SECTION: HTTP response helpers
// ═══════════════════════════════════════════════════════════════════════════════

static constexpr std::string_view kCorsHeaders =
    "Access-Control-Allow-Origin: *\r\n"
    "Access-Control-Allow-Methods: GET, OPTIONS\r\n"
    "Access-Control-Allow-Headers: Content-Type\r\n";

static void SendRaw(int client_fd, const std::string& response) {
    // Send in a loop — send() may write fewer bytes than requested on a busy socket.
    size_t sent = 0;
    while (sent < response.size()) {
        const ssize_t n = send(client_fd,
                               response.data() + sent,
                               response.size() - sent, 0);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
}

static void SendJson(int client_fd, std::string_view json) {
    std::ostringstream response;
    response << "HTTP/1.1 200 OK\r\n"
             << kCorsHeaders
             << "Content-Type: application/json\r\n"
             << "Content-Length: " << json.size() << "\r\n"
             << "Connection: close\r\n"
             << "\r\n"
             << json;
    SendRaw(client_fd, response.str());
}

static void SendError(int client_fd, int status_code, std::string_view message) {
    const std::string body = std::string("{\"error\":\"") + std::string(message) + "\"}";
    std::ostringstream response;
    response << "HTTP/1.1 " << status_code << " Error\r\n"
             << kCorsHeaders
             << "Content-Type: application/json\r\n"
             << "Content-Length: " << body.size() << "\r\n"
             << "Connection: close\r\n"
             << "\r\n"
             << body;
    SendRaw(client_fd, response.str());
}

static void SendCorsOk(int client_fd) {
    std::ostringstream response;
    response << "HTTP/1.1 204 No Content\r\n"
             << kCorsHeaders
             << "Content-Length: 0\r\n"
             << "Connection: close\r\n"
             << "\r\n";
    SendRaw(client_fd, response.str());
}


// ═══════════════════════════════════════════════════════════════════════════════
// SECTION: JSON building
// ═══════════════════════════════════════════════════════════════════════════════

/**
 * @brief Format a list of matched addresses + their live values as a JSON array.
 *
 * Re-reads each address at serialisation time so the returned values reflect
 * the emulator's current state, not the state at scan time.
 */
static std::string BuildScanResultsJson(const std::vector<uint32_t>& addresses,
                                         const TypedTarget&           target) {
    std::ostringstream json;
    json << "{\"count\":" << addresses.size() << ",\"results\":[";

    std::vector<uint8_t> value_buffer(target.size);
    bool first = true;

    for (const uint32_t address : addresses) {
        if (!first) json << ',';
        first = false;

        json << "{\"addr\":\"0x" << std::hex << address << std::dec << "\",\"value\":";

        if (g_state.memory_reader(address, target.size, value_buffer.data())) {
            json << DecodeToJsonNumber(value_buffer.data(), target.data_type, target.size);
        } else {
            json << "null";
        }
        json << '}';
    }

    json << "]}";
    return json.str();
}


// ═══════════════════════════════════════════════════════════════════════════════
// SECTION: Memory scanning — forward declarations
//
// FullRamScan and FilterScan are defined after the endpoint handlers (they are
// implementation details that read better at the bottom of the scan section),
// but HandleScan must call them.  Forward-declare here to satisfy the compiler.
// ═══════════════════════════════════════════════════════════════════════════════

static std::vector<uint32_t> FullRamScan(const TypedTarget& target);
static std::vector<uint32_t> FilterScan(const std::vector<uint32_t>& candidates,
                                         const TypedTarget&            target);


// ═══════════════════════════════════════════════════════════════════════════════
// SECTION: Endpoint handlers
// ═══════════════════════════════════════════════════════════════════════════════

static void HandleData(int client_fd) {
    GameInfo game;
    {
        std::lock_guard<std::mutex> lock(g_state.game_info_mutex);
        game = g_state.game_info;
    }

    std::ostringstream json;
    json << "{"
         << "\"is_connected\":true,"
         << "\"game_id\":\""   << game.game_id   << "\","
         << "\"game_hash\":\"" << game.game_hash  << "\","
         << "\"platform\":\""  << game.platform   << "\""
         << "}";

    SendJson(client_fd, json.str());
}

static void HandleRead(int client_fd,
                       const std::unordered_map<std::string, std::string>& params) {
    const std::string& addr_str = GetParam(params, "addr");
    const std::string& size_str = GetParam(params, "size");
    const std::string& type_str = GetParam(params, "type");

    if (addr_str.empty() || size_str.empty()) {
        SendError(client_fd, 400, "Missing required params: addr, size");
        return;
    }

    uint32_t address = 0;
    uint32_t size    = 0;
    try {
        address = static_cast<uint32_t>(std::stoul(addr_str, nullptr, 16));
        size    = static_cast<uint32_t>(std::stoul(size_str));
    } catch (...) {
        SendError(client_fd, 400, "addr must be hex (e.g. 0xA2DA04); size must be 1, 2, 4, or 8");
        return;
    }

    if (size == 0 || size > 8) {
        SendError(client_fd, 400, "size must be 1, 2, 4, or 8");
        return;
    }

    const DataType data_type = (type_str == "float") ? DataType::Float : DataType::UnsignedInt;
    std::vector<uint8_t> buffer(size);

    if (!g_state.memory_reader(address, size, buffer.data())) {
        SendError(client_fd, 503, "Memory read failed — address may be unmapped");
        return;
    }

    std::ostringstream json;
    json << "{"
         << "\"addr\":\"0x" << std::hex << address << std::dec << "\","
         << "\"value\":"    << DecodeToJsonNumber(buffer.data(), data_type, size)
         << "}";

    SendJson(client_fd, json.str());
}

static void HandleScan(int client_fd,
                       const std::unordered_map<std::string, std::string>& params) {
    const auto target = ParseTypedTarget(GetParam(params, "value"),
                                          GetParam(params, "size"),
                                          GetParam(params, "type"));
    if (!target.has_value()) {
        SendError(client_fd, 400, "Invalid params — value and size are required; "
                                  "size must be 1, 2, 4, or 8");
        return;
    }

    const bool do_reset = (GetParam(params, "reset") == "1");

    std::vector<uint32_t> results;
    {
        std::lock_guard<std::mutex> lock(g_state.scan_mutex);

        if (do_reset) {
            g_state.scan_candidates.clear();
            g_state.has_candidates = false;
        }

        if (!g_state.has_candidates) {
            results = FullRamScan(*target);
        } else {
            results = FilterScan(g_state.scan_candidates, *target);
        }

        g_state.scan_candidates = results;
        g_state.has_candidates  = true;
    }

    SendJson(client_fd, BuildScanResultsJson(results, *target));
}

static void HandleReset(int client_fd) {
    {
        std::lock_guard<std::mutex> lock(g_state.scan_mutex);
        g_state.scan_candidates.clear();
        g_state.has_candidates = false;
    }
    SendJson(client_fd, "{\"ok\":true,\"message\":\"Scan session cleared\"}");
}


// ═══════════════════════════════════════════════════════════════════════════════
// SECTION: Memory scanning
// ═══════════════════════════════════════════════════════════════════════════════

/**
 * @brief Scan the full configured RAM range for addresses containing target.
 *
 * Reads RAM in kScanChunkSize chunks, searching each chunk with a sliding
 * window aligned to target.size bytes.  Alignment is intentional — games
 * almost universally store structured data at aligned offsets.
 *
 * Complexity: O(ram_size / size) comparisons + O(ram_size / chunk_size) callbacks.
 *
 * @note Must be called with g_state.scan_mutex held.
 */
static std::vector<uint32_t> FullRamScan(const TypedTarget& target) {
    std::vector<uint32_t> matches;
    matches.reserve(1024);

    const uint32_t scan_end = g_state.config.ram_start + g_state.config.ram_size;
    std::vector<uint8_t> chunk(kScanChunkSize);

    for (uint32_t chunk_addr = g_state.config.ram_start;
         chunk_addr < scan_end && matches.size() < kMaxScanResults;
         chunk_addr += kScanChunkSize)
    {
        const uint32_t read_size = static_cast<uint32_t>(
            std::min(static_cast<uint64_t>(kScanChunkSize),
                     static_cast<uint64_t>(scan_end - chunk_addr)));

        if (!g_state.memory_reader(chunk_addr, read_size, chunk.data())) continue;

        for (uint32_t offset = 0;
             offset + target.size <= read_size && matches.size() < kMaxScanResults;
             offset += target.size)
        {
            if (std::memcmp(chunk.data() + offset,
                            target.encoded.data(),
                            target.size) == 0)
            {
                matches.push_back(chunk_addr + offset);
            }
        }
    }

    return matches;
}

/**
 * @brief Re-read a list of candidate addresses and keep only those still matching.
 *
 * Used for every scan after the first.  Reads each candidate individually —
 * a future optimisation could batch nearby addresses into single reads.
 *
 * @note Must be called with g_state.scan_mutex held.
 */
static std::vector<uint32_t> FilterScan(const std::vector<uint32_t>& candidates,
                                         const TypedTarget&            target) {
    std::vector<uint32_t> survivors;
    survivors.reserve(candidates.size());

    std::vector<uint8_t> buffer(target.size);

    for (const uint32_t address : candidates) {
        if (!g_state.memory_reader(address, target.size, buffer.data())) continue;

        if (std::memcmp(buffer.data(), target.encoded.data(), target.size) == 0) {
            survivors.push_back(address);
        }
    }

    return survivors;
}


// ═══════════════════════════════════════════════════════════════════════════════
// SECTION: Request dispatch
// ═══════════════════════════════════════════════════════════════════════════════

static void DispatchRequest(int client_fd, const HttpRequest& request) {
    if (request.method == "OPTIONS") {
        SendCorsOk(client_fd);
        return;
    }

    if (request.method != "GET") {
        SendError(client_fd, 405, "Method not allowed");
        return;
    }

    if (request.path == "/data")  { HandleData(client_fd);                      return; }
    if (request.path == "/read")  { HandleRead(client_fd, request.params);      return; }
    if (request.path == "/scan")  { HandleScan(client_fd, request.params);      return; }
    if (request.path == "/reset") { HandleReset(client_fd);                     return; }

    SendError(client_fd, 404,
              "Unknown endpoint. Available: /data /read /scan /reset");
}


// ═══════════════════════════════════════════════════════════════════════════════
// SECTION: Connection handling
// ═══════════════════════════════════════════════════════════════════════════════

static void HandleConnection(int client_fd) {
    char receive_buffer[kReceiveBufferSize];
    const ssize_t received = recv(client_fd, receive_buffer, sizeof(receive_buffer) - 1, 0);

    if (received <= 0) {
        close(client_fd);
        return;
    }
    receive_buffer[received] = '\0';

    const auto request = ParseRequest(std::string_view(receive_buffer,
                                                        static_cast<size_t>(received)));
    if (!request.has_value()) {
        SendError(client_fd, 400, "Malformed HTTP request");
    } else {
        DispatchRequest(client_fd, *request);
    }

    close(client_fd);
}


// ═══════════════════════════════════════════════════════════════════════════════
// SECTION: Server loop
// ═══════════════════════════════════════════════════════════════════════════════

static void ServerLoop(const Config& config) {
    g_server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (g_server_fd < 0) return;

    // SO_REUSEADDR lets us restart the server quickly without waiting for
    // TIME_WAIT to expire on the previous socket.
    const int reuse = 1;
    setsockopt(g_server_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in address{};
    address.sin_family      = AF_INET;
    address.sin_addr.s_addr = inet_addr(config.bind_host.c_str());
    address.sin_port        = htons(config.port);

    if (bind(g_server_fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0) {
        close(g_server_fd);
        g_server_fd = -1;
        return;
    }

    if (listen(g_server_fd, kListenBacklog) < 0) {
        close(g_server_fd);
        g_server_fd = -1;
        return;
    }

    // Set a timeout on accept() so the loop periodically wakes to check g_running,
    // giving Stop() a bounded latency of ~kAcceptTimeoutSeconds.
    timeval accept_timeout{ .tv_sec = kAcceptTimeoutSeconds, .tv_usec = 0 };
    setsockopt(g_server_fd, SOL_SOCKET, SO_RCVTIMEO, &accept_timeout, sizeof(accept_timeout));

    while (g_running.load(std::memory_order_relaxed)) {
        sockaddr_in client_address{};
        socklen_t   client_address_len = sizeof(client_address);

        const int client_fd = accept(g_server_fd,
                                     reinterpret_cast<sockaddr*>(&client_address),
                                     &client_address_len);

        if (client_fd < 0) continue;  // timeout — loop and re-check g_running

        HandleConnection(client_fd);
    }

    close(g_server_fd);
    g_server_fd = -1;
}


// ═══════════════════════════════════════════════════════════════════════════════
// SECTION: Public API implementation
// ═══════════════════════════════════════════════════════════════════════════════

void Start(const Config& config, const GameInfo& game, MemoryReader reader) {
    Stop();  // shut down any existing instance before applying new configuration

    g_state.config        = config;
    g_state.memory_reader = std::move(reader);

    {
        std::lock_guard<std::mutex> lock(g_state.game_info_mutex);
        g_state.game_info = game;
    }
    {
        std::lock_guard<std::mutex> lock(g_state.scan_mutex);
        g_state.scan_candidates.clear();
        g_state.has_candidates = false;
    }

    g_running.store(true, std::memory_order_relaxed);
    g_server_thread = std::thread(ServerLoop, config);
}

void Stop() {
    if (!g_running.load(std::memory_order_relaxed)) return;

    g_running.store(false, std::memory_order_relaxed);

    if (g_server_thread.joinable()) {
        g_server_thread.join();
    }
}

void UpdateGameInfo(const GameInfo& game) {
    std::lock_guard<std::mutex> lock(g_state.game_info_mutex);
    g_state.game_info = game;
}

bool IsRunning() {
    return g_running.load(std::memory_order_relaxed);
}

} // namespace BridgrServer
