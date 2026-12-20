/**
 * @file server_types.h
 * @brief Server-related type definitions for file_trans_system
 */

#ifndef KCENON_FILE_TRANSFER_SERVER_SERVER_TYPES_H
#define KCENON_FILE_TRANSFER_SERVER_SERVER_TYPES_H

#include "kcenon/file_transfer/transport/transport_config.h"
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace kcenon::file_transfer {

// Forward declarations
class storage_backend;
class cloud_storage_interface;
class credential_provider;

/**
 * @brief Server state enumeration
 */
enum class server_state {
    stopped,
    starting,
    running,
    stopping
};

/**
 * @brief Convert server_state to string
 */
[[nodiscard]] constexpr auto to_string(server_state state) -> const char* {
    switch (state) {
        case server_state::stopped: return "stopped";
        case server_state::starting: return "starting";
        case server_state::running: return "running";
        case server_state::stopping: return "stopping";
        default: return "unknown";
    }
}

/**
 * @brief Endpoint for server address
 */
struct endpoint {
    std::string host;
    uint16_t port;

    endpoint() : port(0) {}
    endpoint(std::string h, uint16_t p) : host(std::move(h)), port(p) {}
    explicit endpoint(uint16_t p) : host("0.0.0.0"), port(p) {}
};

/**
 * @brief Unique identifier for a client connection
 */
struct client_id {
    uint64_t value;

    client_id() : value(0) {}
    explicit client_id(uint64_t v) : value(v) {}

    [[nodiscard]] auto operator==(const client_id& other) const -> bool = default;
    [[nodiscard]] auto operator<(const client_id& other) const -> bool {
        return value < other.value;
    }
};

/**
 * @brief Client information
 */
struct client_info {
    client_id id;
    std::string address;
    uint16_t port;
};

/**
 * @brief Storage mode for server
 */
enum class storage_mode {
    local_only,      ///< Use only local filesystem storage
    cloud_only,      ///< Use only cloud storage (no local caching)
    hybrid           ///< Use both local and cloud storage
};

/**
 * @brief Convert storage_mode to string
 */
[[nodiscard]] constexpr auto to_string(storage_mode mode) -> const char* {
    switch (mode) {
        case storage_mode::local_only: return "local_only";
        case storage_mode::cloud_only: return "cloud_only";
        case storage_mode::hybrid: return "hybrid";
        default: return "unknown";
    }
}

/**
 * @brief Cloud storage configuration for server
 */
struct cloud_storage_server_config {
    /// Cloud storage instance (S3, Azure, GCS)
    std::shared_ptr<cloud_storage_interface> cloud_storage;

    /// Credential provider for cloud storage
    std::shared_ptr<credential_provider> credentials;

    /// Key prefix for all objects (e.g., "uploads/")
    std::string key_prefix;

    /// Enable write replication to cloud
    bool replicate_writes = true;

    /// Enable read fallback from cloud
    bool fallback_reads = true;

    /// Enable local caching for cloud objects
    bool enable_cache = true;

    /// Maximum cache size in bytes (default: 1GB)
    uint64_t max_cache_size = 1ULL * 1024 * 1024 * 1024;

    /// Cache directory (if empty, uses temp directory)
    std::filesystem::path cache_directory;
};

/**
 * @brief Server configuration
 */
struct server_config {
    std::filesystem::path checkpoint_directory;
    transfer_transport_config transport = tcp_transport_config{};
    std::filesystem::path storage_directory;
    std::size_t max_connections = 100;
    uint64_t max_file_size = 10ULL * 1024 * 1024 * 1024;      // 10GB
    uint64_t storage_quota = 100ULL * 1024 * 1024 * 1024;     // 100GB
    std::size_t chunk_size = 256 * 1024;                       // 256KB

    // Encryption settings
    bool enable_encryption = false;        ///< Allow encrypted transfers
    bool require_encryption = false;       ///< Require encryption for all transfers
    std::string encryption_password;       ///< Password for key derivation
    std::vector<std::byte> encryption_key; ///< Raw encryption key

    // Cloud storage settings
    storage_mode storage = storage_mode::local_only;  ///< Storage mode
    std::optional<cloud_storage_server_config> cloud_config;  ///< Cloud configuration

    // Pipelining settings
    std::size_t pipeline_window = 16;      ///< Maximum in-flight chunks per non-resumable download [1, 64]

    [[nodiscard]] auto is_valid() const -> bool {
        if (max_connections == 0) return false;
        if (pipeline_window == 0 || pipeline_window > 64) return false;

        switch (storage) {
            case storage_mode::local_only:
                return !storage_directory.empty();
            case storage_mode::cloud_only:
                return cloud_config.has_value() && cloud_config->cloud_storage != nullptr;
            case storage_mode::hybrid:
                return !storage_directory.empty() &&
                       cloud_config.has_value() &&
                       cloud_config->cloud_storage != nullptr;
        }
        return false;
    }
};

/**
 * @brief Server statistics
 */
struct server_statistics {
    uint64_t total_bytes_received = 0;         ///< Total bytes received from clients
    uint64_t total_bytes_sent = 0;             ///< Total bytes sent to clients
    uint64_t total_files_uploaded = 0;         ///< Total files uploaded by clients
    uint64_t total_files_downloaded = 0;       ///< Total files downloaded by clients
    std::size_t active_connections = 0;        ///< Current active connections
    std::size_t active_transfers = 0;          ///< Current active transfers (total)
    std::size_t active_uploads = 0;            ///< Current active uploads
    std::size_t active_downloads = 0;          ///< Current active downloads
    std::chrono::milliseconds uptime{0};       ///< Server uptime
};

/**
 * @brief Storage statistics
 */
struct storage_stats {
    uint64_t total_capacity;
    uint64_t used_size;
    uint64_t available_size;
    std::size_t file_count;

    [[nodiscard]] auto usage_percent() const -> double {
        if (total_capacity == 0) return 0.0;
        return static_cast<double>(used_size) / static_cast<double>(total_capacity) * 100.0;
    }
};

/**
 * @brief Upload request from client
 */
struct upload_request {
    std::string filename;
    uint64_t file_size;
    uint64_t total_chunks;
    std::string sha256_hash;
    client_id client;
};

/**
 * @brief Download request from client
 */
struct download_request {
    std::string filename;
    client_id client;
};

/**
 * @brief Transfer result information
 */
struct transfer_result {
    bool success;
    std::string filename;
    uint64_t bytes_transferred;
    std::string error_message;
};

/**
 * @brief Transfer progress information
 */
struct transfer_progress {
    std::string filename;
    uint64_t bytes_transferred;
    uint64_t total_bytes;
    double percentage;
};

}  // namespace kcenon::file_transfer

// Hash support for client_id
template <>
struct std::hash<kcenon::file_transfer::client_id> {
    auto operator()(const kcenon::file_transfer::client_id& id) const noexcept -> std::size_t {
        return std::hash<uint64_t>{}(id.value);
    }
};

#endif  // KCENON_FILE_TRANSFER_SERVER_SERVER_TYPES_H
