/**
 * @file file_transfer_client.cpp
 * @brief File transfer client implementation
 */

#include "kcenon/file_transfer/client/file_transfer_client.h"

#include <kcenon/file_transfer/core/bandwidth_limiter.h>
#include <kcenon/file_transfer/client/detail/reconnect_sequence.h>
#include <kcenon/file_transfer/core/checksum.h>
#include <kcenon/file_transfer/core/chunk_assembler.h>
#include <kcenon/file_transfer/core/protocol_types.h>
#include <kcenon/file_transfer/core/protocol_codec.h>
#include <kcenon/file_transfer/core/chunk_config.h>
#include <kcenon/file_transfer/core/compression_engine.h>
#include <kcenon/file_transfer/core/file_commit.h>
#include <kcenon/file_transfer/core/transfer_checkpoint.h>
#include <kcenon/file_transfer/encryption/transfer_crypto.h>
#include <kcenon/file_transfer/core/logging.h>
#include "../core/random_access_file.h"

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <thread>
#include <deque>
#include <future>
#include <set>
#include <cstring>

#ifdef FILE_TRANS_ENABLE_LZ4
#include <lz4.h>
#endif

#include <kcenon/file_transfer/transport/tcp_transport.h>
#include <kcenon/file_transfer/transport/quic_transport.h>

// Windows compatibility: undefine macros from Windows headers that conflict
// with std::ofstream::write() method
#ifdef _WIN32
#ifdef write
#undef write
#endif
#ifdef read
#undef read
#endif
#endif

namespace kcenon::file_transfer {

/**
 * @brief Internal transfer state enum
 */
enum class internal_transfer_state {
    idle,
    initializing,
    transferring,
    paused,
    verifying,
    completing,
    completed,
    failed,
    cancelled
};

/**
 * @brief Convert internal state to transfer_status
 */
[[nodiscard]] auto to_transfer_status(internal_transfer_state state) noexcept
    -> transfer_status {
    switch (state) {
        case internal_transfer_state::idle:
        case internal_transfer_state::initializing:
            return transfer_status::pending;
        case internal_transfer_state::transferring:
            return transfer_status::in_progress;
        case internal_transfer_state::paused:
            return transfer_status::paused;
        case internal_transfer_state::verifying:
        case internal_transfer_state::completing:
            return transfer_status::completing;
        case internal_transfer_state::completed:
            return transfer_status::completed;
        case internal_transfer_state::failed:
            return transfer_status::failed;
        case internal_transfer_state::cancelled:
            return transfer_status::cancelled;
        default:
            return transfer_status::failed;
    }
}

/**
 * @brief Check if state transition is valid
 */
[[nodiscard]] auto is_valid_transition(
    internal_transfer_state from,
    internal_transfer_state to) noexcept -> bool {
    // Terminal states cannot transition
    if (from == internal_transfer_state::completed ||
        from == internal_transfer_state::failed ||
        from == internal_transfer_state::cancelled) {
        return false;
    }

    // Any non-terminal state can transition to cancelled
    if (to == internal_transfer_state::cancelled) {
        return true;
    }

    // Specific transitions
    switch (from) {
        case internal_transfer_state::idle:
            return to == internal_transfer_state::initializing;
        case internal_transfer_state::initializing:
            return to == internal_transfer_state::transferring ||
                   to == internal_transfer_state::failed;
        case internal_transfer_state::transferring:
            return to == internal_transfer_state::paused ||
                   to == internal_transfer_state::verifying ||
                   to == internal_transfer_state::completing ||
                   to == internal_transfer_state::failed;
        case internal_transfer_state::paused:
            return to == internal_transfer_state::transferring ||
                   to == internal_transfer_state::failed;
        case internal_transfer_state::verifying:
            return to == internal_transfer_state::completing ||
                   to == internal_transfer_state::failed;
        case internal_transfer_state::completing:
            return to == internal_transfer_state::completed ||
                   to == internal_transfer_state::failed;
        default:
            return false;
    }
}

// Legacy alias for download_state (for backward compatibility)
using download_state = internal_transfer_state;

/**
 * @brief Base transfer context for common state
 */
struct transfer_context_base {
    transfer_id tid;
    std::shared_ptr<transfer_crypto> crypto;
    std::optional<transfer_state> checkpoint;
    bool recovering=false;
    internal_transfer_state state{internal_transfer_state::idle};

    // Progress tracking
    uint64_t file_size{0};
    uint64_t total_chunks{0};
    uint64_t transferred_chunks{0};
    uint64_t transferred_bytes{0};
    std::chrono::steady_clock::time_point start_time;

    // Synchronization
    mutable std::mutex mutex;
    std::condition_variable cv;
    std::string error_message;

    [[nodiscard]] auto get_progress_info() const -> transfer_progress_info {
        transfer_progress_info info;
        info.bytes_transferred = transferred_bytes;
        info.total_bytes = file_size;
        info.chunks_transferred = transferred_chunks;
        info.total_chunks = total_chunks;

        auto now = std::chrono::steady_clock::now();
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - start_time);
        info.elapsed = elapsed_ms;

        if (elapsed_ms.count() > 0) {
            info.transfer_rate = static_cast<double>(transferred_bytes) /
                                 (static_cast<double>(elapsed_ms.count()) / 1000.0);
        }

        return info;
    }

    [[nodiscard]] auto get_result_info() const -> transfer_result_info {
        transfer_result_info info;
        info.success = (state == internal_transfer_state::completed);
        info.bytes_transferred = transferred_bytes;

        auto now = std::chrono::steady_clock::now();
        info.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - start_time);

        if (!error_message.empty()) {
            info.error_message = error_message;
        }

        return info;
    }
};

/**
 * @brief Upload context for tracking upload state
 */
struct upload_context : transfer_context_base {
    std::filesystem::path local_path;
    std::string remote_name;
    upload_options options;
    uint32_t chunk_size{0};
    std::string file_hash;
};

/**
 * @brief Download context for tracking download state
 */
struct download_context : transfer_context_base {
    std::string remote_name;
    std::filesystem::path local_path;
    std::filesystem::path temp_path;
    download_options options;

    // Metadata from server
    uint32_t chunk_size{0};
    std::string expected_sha256;

    // Legacy compatibility (keeping for existing code)
    uint64_t& received_chunks{transferred_chunks};
    uint64_t& bytes_received{transferred_bytes};
    bool cancelled{false};
    bool output_committed{false};
    std::set<uint64_t> received_indices;

    // Persistent handle and incremental SHA-256 verification state
    std::shared_ptr<detail::random_access_file> output_file;
    sha256_hasher hasher;
    uint64_t hashed_next_index{0};
    uint64_t hashed_chunk_size{0};
    std::vector<std::byte> decompress_buffer;
};

/**
 * @brief Batch transfer direction
 */
enum class batch_direction {
    upload,
    download
};

/**
 * @brief Batch transfer context
 */
enum class batch_entry_state { pending, starting, running, terminal };

struct batch_entry {
    std::filesystem::path local_path;
    std::string remote_name;
    batch_entry_state state{batch_entry_state::pending};
    std::optional<uint64_t> handle;
    uint64_t known_size{};
    uint64_t transferred{};
    batch_file_result outcome;
};

// The scheduler alone advances entries. Controls change flags under the same
// mutex; queries are snapshots, never consumers of completion events.
struct batch_context {
    batch_direction direction;
    batch_options options;
    std::chrono::steady_clock::time_point start_time{std::chrono::steady_clock::now()};
    std::chrono::steady_clock::time_point finished_at{};
    std::vector<batch_entry> entries;
    mutable std::mutex mutex;
    std::condition_variable cv;
    bool cancelled{}, paused{}, done{};
    std::string stop_reason{"Batch cancelled"};

    auto progress_locked() const -> batch_progress {
        batch_progress progress;
        progress.total_files = entries.size();
        for (const auto& entry : entries) {
            progress.total_bytes += entry.known_size;
            progress.transferred_bytes += entry.transferred;
            if (entry.state == batch_entry_state::terminal) {
                if (entry.outcome.success) ++progress.completed_files;
                else ++progress.failed_files;
            } else if (entry.state != batch_entry_state::pending) ++progress.in_progress_files;
        }
        auto elapsed = std::chrono::duration<double>((done ? finished_at :
            std::chrono::steady_clock::now()) - start_time).count();
        if (elapsed > 0) progress.overall_rate = progress.transferred_bytes / elapsed;
        return progress;
    }
    auto result_locked() const -> batch_result {
        auto progress = progress_locked();
        batch_result result;
        result.total_files = entries.size();
        result.succeeded = progress.completed_files;
        result.failed = progress.failed_files;
        result.total_bytes = progress.transferred_bytes;
        result.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            finished_at - start_time);
        for (const auto& entry : entries) result.file_results.push_back(entry.outcome);
        return result;
    }
};

/**
 * @brief LZ4 decompression helper function
 */
[[nodiscard]] inline auto decompress_lz4(
    std::span<const std::byte> input,
    std::size_t original_size) -> result<std::vector<std::byte>> {
#ifdef FILE_TRANS_ENABLE_LZ4
    if (input.empty()) {
        return std::vector<std::byte>{};
    }

    std::vector<std::byte> output(original_size);

    const int decompressed_size = LZ4_decompress_safe(
        reinterpret_cast<const char*>(input.data()),
        reinterpret_cast<char*>(output.data()),
        static_cast<int>(input.size()),
        static_cast<int>(original_size));

    if (decompressed_size < 0) {
        return unexpected{error{error_code::internal_error,
                               "LZ4 decompression failed: corrupted data"}};
    }

    if (static_cast<std::size_t>(decompressed_size) != original_size) {
        return unexpected{error{error_code::internal_error,
                               "LZ4 decompression size mismatch"}};
    }

    return output;
#else
    (void)input;
    (void)original_size;
    return unexpected{error{error_code::internal_error,
                           "LZ4 compression not enabled"}};
#endif
}

struct file_transfer_client::impl {
    std::atomic<file_transfer_client*> owner{nullptr};
    client_config config;
    std::unique_ptr<resume_handler> checkpoints;
    std::atomic<connection_state> current_state{connection_state::disconnected};
    endpoint server_endpoint;

    std::unique_ptr<transport_interface> transport;

    // Callbacks
    std::function<void(const transfer_progress&)> progress_callback;
    std::function<void(const transfer_result&)> complete_callback;
    std::function<void(connection_state)> state_callback;
    mutable std::mutex callbacks_mutex;

    auto completion_callback() const -> std::function<void(const transfer_result&)> {
        std::lock_guard lock(callbacks_mutex);
        return complete_callback;
    }
    auto progress_observer() const -> std::function<void(const transfer_progress&)> {
        std::lock_guard lock(callbacks_mutex);
        return progress_callback;
    }

    // Statistics
    mutable std::mutex stats_mutex;
    client_statistics statistics;
    compression_statistics compression_stats;

    // Active transfers
    mutable std::mutex transfers_mutex;
    std::atomic<uint64_t> next_transfer_id{1};

    // Upload contexts
    mutable std::mutex upload_mutex;
    std::unordered_map<uint64_t, std::shared_ptr<upload_context>> upload_contexts;

    // Download contexts
    mutable std::mutex download_mutex;
    std::unordered_map<uint64_t, std::shared_ptr<download_context>> download_contexts;

    // Batch contexts
    mutable std::mutex batch_mutex;
    std::atomic<uint64_t> next_batch_id{1};
    std::unordered_map<uint64_t, std::shared_ptr<batch_context>> batch_contexts;
    std::mutex batch_event_mutex;
    std::condition_variable batch_events;
    std::atomic<uint64_t> batch_epoch{0};
    void notify_batches() { ++batch_epoch; batch_events.notify_all(); }
    auto find_batch(uint64_t id) const -> std::shared_ptr<batch_context> {
        std::lock_guard lock(batch_mutex);
        auto found = batch_contexts.find(id);
        return found == batch_contexts.end() ? nullptr : found->second;
    }
    void run_batch(const std::shared_ptr<batch_context>& batch);

    // Bandwidth limiters
    std::unique_ptr<bandwidth_limiter> upload_limiter;
    std::unique_ptr<bandwidth_limiter> download_limiter;

    struct raw_frame {
        message_type type{message_type::error};
        std::vector<uint8_t> raw;

        [[nodiscard]] auto payload() const noexcept -> std::span<const uint8_t> {
            if (raw.size() < frame_header::total_overhead) {
                return {};
            }
            return std::span<const uint8_t>(raw).subspan(
                frame_header::size,
                raw.size() - frame_header::total_overhead);
        }
    };

    struct channel {
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<raw_frame> frames;
        std::optional<error> failure;
    };
    static constexpr std::size_t max_in_flight_wire_bytes = 896 * 1024;
    std::mutex in_flight_mutex;
    std::condition_variable in_flight_cv;
    std::size_t in_flight_wire_bytes{0};
    std::mutex channels_mutex;
    std::unordered_map<transfer_id, std::shared_ptr<channel>> channels;
    std::mutex jobs_mutex;
    std::vector<std::future<void>> jobs;
    std::atomic<bool> closing{false};
    std::mutex connection_operation_mutex;
    std::mutex reconnect_mutex;
    std::condition_variable reconnect_cv;
    uint64_t connection_generation{};
    std::stop_source connection_stop;
    bool manual_disconnect{true}, retry_pending{};
    std::deque<connection_state> state_events;
    std::thread reconnect_worker;
    wire::stream_decoder decoder;

    ~impl() { shutdown(); }
    void notify_active_transfers() {
        in_flight_cv.notify_all();
        std::vector<std::shared_ptr<upload_context>> uploads;
        {
            std::lock_guard lock(upload_mutex);
            uploads.reserve(upload_contexts.size());
            for (const auto& [id, ctx] : upload_contexts) {
                if (ctx) uploads.push_back(ctx);
            }
        }
        for (const auto& ctx : uploads) {
            ctx->cv.notify_all();
        }
        std::vector<std::shared_ptr<download_context>> downloads;
        {
            std::lock_guard lock(download_mutex);
            downloads.reserve(download_contexts.size());
            for (const auto& [id, ctx] : download_contexts) {
                if (ctx) downloads.push_back(ctx);
            }
        }
        for (const auto& ctx : downloads) {
            ctx->cv.notify_all();
        }
    }
    void shutdown() {
        if (closing.exchange(true)) return;
        notify_batches();
        { std::lock_guard lock(reconnect_mutex); manual_disconnect=true; connection_stop.request_stop(); ++connection_generation; retry_pending=false; reconnect_cv.notify_all(); }
        if (transport) transport->cancel_pending();
        if (reconnect_worker.joinable()) reconnect_worker.join();
        fail_channels(error{error_code::connection_lost, "Client shut down"});
        notify_active_transfers();
        if (transport) { std::lock_guard lock(connection_operation_mutex); (void)transport->disconnect(); }
        // A scheduler can enqueue a transfer while shutdown begins. Drain
        // successive snapshots without holding the lock needed by launch().
        for (;;) {
            std::vector<std::future<void>> pending;
            { std::lock_guard lock(jobs_mutex); pending.swap(jobs); }
            if (pending.empty()) break;
            for (auto& job : pending) if (job.valid()) job.wait();
        }
    }
    void state_locked(connection_state value) {
        if (current_state.exchange(value) != value && !closing) state_events.push_back(value);
        reconnect_cv.notify_all();
    }
    void deliver_state(connection_state value) {
        std::function<void(connection_state)> callback;
        { std::lock_guard lock(callbacks_mutex); callback=state_callback; }
        if (callback && !closing) { try { callback(value); } catch (...) {} }
    }
    bool generation_valid(uint64_t generation) {
        std::lock_guard lock(reconnect_mutex);
        return !closing && !manual_disconnect && connection_generation==generation;
    }
    void connection_lost() {
        if (closing.load()) return;
        {
            std::lock_guard lock(reconnect_mutex);
            if(!closing && !manual_disconnect && current_state==connection_state::connected) {
                retry_pending=config.auto_reconnect && config.reconnect.max_attempts>0;
                state_locked(retry_pending ? connection_state::reconnecting : connection_state::disconnected);
            }
        }
        fail_channels(error{error_code::connection_lost,"Connection lost"});
        notify_active_transfers();
    }
    void run_connections() {
        for (;;) {
            uint64_t generation;
            {
                std::unique_lock lock(reconnect_mutex);
                reconnect_cv.wait(lock, [&] { return closing || retry_pending || !state_events.empty(); });
                if (closing) return;
                if (!state_events.empty()) {
                    auto event=state_events.front(); state_events.pop_front(); lock.unlock(); deliver_state(event); continue;
                }
                retry_pending=false; generation=connection_generation;
            }
            auto wait = [&](std::chrono::milliseconds delay) {
                auto deadline=std::chrono::steady_clock::now()+delay;
                std::unique_lock lock(reconnect_mutex);
                while (!closing && !manual_disconnect && generation==connection_generation) {
                    if (!state_events.empty()) {
                        auto event=state_events.front(); state_events.pop_front(); lock.unlock(); deliver_state(event); lock.lock(); continue;
                    }
                    if (std::chrono::steady_clock::now()>=deadline) return true;
                    reconnect_cv.wait_until(lock,deadline);
                }
                return false;
            };
            auto attempt = [&](std::chrono::milliseconds timeout) {
                std::lock_guard operation(connection_operation_mutex);
                if (!generation_valid(generation)) return false;
                (void)transport->disconnect(); decoder=wire::stream_decoder{};
                { std::lock_guard lock(stats_mutex); ++statistics.total_retries; }
                std::stop_token token;
                { std::lock_guard lock(reconnect_mutex); token=connection_stop.get_token(); }
                auto connected=transport->connect_cancellable(server_endpoint,timeout,token);
                std::lock_guard lock(reconnect_mutex);
                if (closing || manual_disconnect || generation!=connection_generation) return false;
                if (connected) { state_locked(connection_state::connected); return true; }
                return false;
            };
            bool recovered=detail::reconnect_sequence(config.reconnect, config.connect_timeout, wait, attempt);
            if (!recovered) {
                std::lock_guard lock(reconnect_mutex);
                if (!closing && !manual_disconnect && generation==connection_generation) state_locked(connection_state::disconnected);
            }
        }
    }
    auto restore_checkpoint(const transfer_id& id,bool upload,const std::filesystem::path& local,const std::string& remote)
        -> result<transfer_state> {
        if(!checkpoints) return unexpected{error{error_code::invalid_configuration,"Configure a checkpoint directory before resuming"}};
        auto state=detail::load_checkpoint(*checkpoints,id); if(!state) return state;
        auto prefix=detail::checkpoint_prefix(state.value());
        std::lock_guard lock(connection_operation_mutex);
        if(!prefix || state.value().upload!=upload || state.value().filename!=remote ||
           state.value().local_path!=std::filesystem::absolute(local).lexically_normal().string() ||
           state.value().endpoint_host!=server_endpoint.host || state.value().endpoint_port!=server_endpoint.port)
            return unexpected{error{error_code::invalid_configuration,"Checkpoint endpoint, file, or direction mismatch"}};
        return state;
    }
    void identify_checkpoint(transfer_state& checkpoint,const std::filesystem::path& local) {
        std::lock_guard lock(connection_operation_mutex);
        checkpoint.local_path=std::filesystem::absolute(local).lexically_normal().string();
        checkpoint.endpoint_host=server_endpoint.host; checkpoint.endpoint_port=server_endpoint.port;
    }
    bool wait_for_reconnection() {
        std::unique_lock lock(reconnect_mutex);
        if(manual_disconnect || closing || !config.auto_reconnect) return false;
        reconnect_cv.wait(lock,[&] { return closing || manual_disconnect || current_state!=connection_state::reconnecting; });
        return !closing && !manual_disconnect && current_state==connection_state::connected;
    }
    auto open_channel(const transfer_id& id) -> std::shared_ptr<channel> {
        auto response = std::make_shared<channel>();
        std::lock_guard lock(channels_mutex); channels[id] = response; return response;
    }
    void close_channel(const transfer_id& id) {
        std::lock_guard lock(channels_mutex); channels.erase(id);
    }
    void fail_channels(error err) {
        std::lock_guard lock(channels_mutex);
        for (auto& [id, response] : channels) {
            std::lock_guard response_lock(response->mutex);
            response->failure = err; response->cv.notify_all();
        }
    }
    void fail_channel(const transfer_id& id, error err) {
        std::shared_ptr<channel> response;
        { std::lock_guard lock(channels_mutex); auto it = channels.find(id); if (it != channels.end()) response = it->second; }
        if (response) {
            std::lock_guard lock(response->mutex); response->failure = std::move(err); response->cv.notify_all();
        }
    }
    auto receive(const std::shared_ptr<channel>& response) -> result<raw_frame> {
        std::unique_lock lock(response->mutex);
        if (!response->cv.wait_for(lock, config.transfer_timeout,
                [&] { return closing || response->failure || !response->frames.empty(); }))
            return unexpected{error{error_code::transfer_timeout, "Protocol response deadline exceeded"}};
        if (response->failure) return unexpected{*response->failure};
        if (closing) return unexpected{error{error_code::connection_lost, "Client shut down"}};
        auto frame = std::move(response->frames.front()); response->frames.pop_front();
        return frame;
    }
    auto try_receive(const std::shared_ptr<channel>& response) -> result<std::optional<raw_frame>> {
        std::lock_guard lock(response->mutex);
        if (response->failure) return unexpected{*response->failure};
        if (closing) return unexpected{error{error_code::connection_lost, "Client shut down"}};
        if (response->frames.empty()) return std::optional<raw_frame>{};
        auto frame = std::move(response->frames.front());
        response->frames.pop_front();
        return std::optional<raw_frame>(std::move(frame));
    }
    template<class T> auto send(message_type type, const T& message) -> result<void> {
        auto bytes = wire::encode(type, message);
        if (!bytes) return unexpected{bytes.error()};
        // Initiating an asynchronous socket write must not overlap teardown of
        // that socket by shutdown, disconnect, or the reconnect worker.
        std::lock_guard operation(connection_operation_mutex);
        if (closing) return unexpected{error{error_code::connection_lost, "Client shut down"}};
        auto sent = transport->send(std::as_bytes(std::span{bytes.value()}));
        if (!sent) return unexpected{error{error_code::connection_lost, sent.error().message}};
        return {};
    }
    void receive_bytes(std::span<const std::byte> bytes) {
        const std::size_t max_window = std::max<std::size_t>(128, config.pipeline_window * 2 + 4);
        auto res = decoder.feed_each(bytes, [&](std::vector<uint8_t>&& raw) {
            wire::reader hdr{raw};
            uint32_t magic{};
            uint32_t length{};
            message_type type{};
            hdr(magic, type, length);
            auto payload = std::span<const uint8_t>(raw).subspan(frame_header::size, length);

            transfer_id id;
            if (type == message_type::error) {
                auto err = wire::decode<msg_error>(payload);
                if (!err) { fail_channels(err.error()); return true; }
                id.bytes = err.value().related_id;
                error failure{static_cast<error_code>(err.value().error_code), err.value().message};
                if (id.is_null()) fail_channels(failure); else fail_channel(id, failure);
                return true;
            }
            if (payload.size() < id.bytes.size()) {
                fail_channels(error{error_code::invalid_configuration, "Uncorrelated response"});
                return true;
            }
            std::copy_n(payload.begin(), id.bytes.size(), id.bytes.begin());
            std::shared_ptr<channel> response;
            { std::lock_guard lock(channels_mutex); auto it = channels.find(id); if (it != channels.end()) response = it->second; }
            if (!response) return true; // A late response to a terminated transfer.
            std::lock_guard lock(response->mutex);
            if (response->frames.size() >= max_window) {
                response->failure = error{error_code::invalid_configuration, "Peer exceeded response window"};
            } else {
                response->frames.push_back(raw_frame{type, std::move(raw)});
            }
            response->cv.notify_all();
            return true;
        });
        if (!res) {
            fail_channels(res.error());
        }
    }
    auto try_reserve_send_budget(std::size_t bytes) -> bool {
        if (bytes == 0) return true;
        std::lock_guard lock(in_flight_mutex);
        if (in_flight_wire_bytes == 0 || in_flight_wire_bytes + bytes <= max_in_flight_wire_bytes) {
            in_flight_wire_bytes += bytes;
            return true;
        }
        return false;
    }
    auto wait_send_budget_step(const std::shared_ptr<transfer_context_base>& ctx, std::size_t bytes) -> bool {
        if (bytes == 0) return wait_active(ctx);
        auto deadline = std::chrono::steady_clock::now() + config.transfer_timeout;
        std::unique_lock lock(in_flight_mutex);
        while (!closing && current_state == connection_state::connected) {
            bool terminal = false;
            {
                std::lock_guard ctx_lock(ctx->mutex);
                terminal = is_terminal_status(to_transfer_status(ctx->state));
            }
            if (terminal) return false;
            if (in_flight_wire_bytes == 0 || in_flight_wire_bytes + bytes <= max_in_flight_wire_bytes) {
                return true;
            }
            if (in_flight_cv.wait_until(lock, deadline) == std::cv_status::timeout) {
                return in_flight_wire_bytes == 0 || in_flight_wire_bytes + bytes <= max_in_flight_wire_bytes;
            }
        }
        return false;
    }
    void release_send_budget(std::size_t bytes) {
        if (bytes == 0) return;
        {
            std::lock_guard lock(in_flight_mutex);
            in_flight_wire_bytes -= std::min(in_flight_wire_bytes, bytes);
        }
        in_flight_cv.notify_all();
    }
    void launch(std::function<void()> task) {
        std::lock_guard lock(jobs_mutex);
        std::erase_if(jobs, [](auto& job) { return job.wait_for(std::chrono::seconds(0)) == std::future_status::ready; });
        jobs.push_back(std::async(std::launch::async, std::move(task)));
    }
    auto wait_active(const std::shared_ptr<transfer_context_base>& ctx) -> bool {
        std::unique_lock lock(ctx->mutex);
        while (ctx->state == internal_transfer_state::paused && !closing && current_state == connection_state::connected)
            ctx->cv.wait_for(lock, std::chrono::milliseconds(20));
        return !closing && current_state == connection_state::connected && !is_terminal_status(to_transfer_status(ctx->state));
    }
    auto throttle(const std::shared_ptr<transfer_context_base>& ctx, bandwidth_limiter* limiter, std::size_t bytes) -> bool {
        if (!limiter || !limiter->is_enabled()) return wait_active(ctx);
        while (bytes) {
            if (!wait_active(ctx)) return false;
            auto step = std::min(bytes, std::max<std::size_t>(1, limiter->bucket_capacity()));
            auto wait_time = limiter->try_acquire_or_wait_time(step);
            if (wait_time <= std::chrono::microseconds::zero()) {
                bytes -= step;
            } else {
                std::unique_lock lock(ctx->mutex);
                ctx->cv.wait_for(lock, wait_time, [&] {
                    return closing.load() || current_state != connection_state::connected ||
                           is_terminal_status(to_transfer_status(ctx->state));
                });
            }
        }
        return true;
    }
    void finish_upload(const std::shared_ptr<upload_context>& ctx, bool success, std::string message = {}) {
        transfer_result outcome;
        {
            std::lock_guard lock(ctx->mutex);
            if (is_terminal_status(to_transfer_status(ctx->state))) return;
            if(success && ctx->checkpoint) (void)checkpoints->delete_state(ctx->tid);
            if (success) {
                std::lock_guard stats_lock(stats_mutex);
                ++statistics.total_files_uploaded; statistics.total_bytes_uploaded += ctx->transferred_bytes;
            }
            ctx->state = success ? internal_transfer_state::completed : internal_transfer_state::failed;
            ctx->error_message = message;
            outcome = {success, ctx->remote_name, ctx->transferred_bytes, message};
            ctx->cv.notify_all();
        }
        notify_batches();
        if (auto callback = completion_callback()) { try { callback(outcome); } catch (...) {} }
    }

    void fail_download(const std::shared_ptr<download_context>& ctx, std::string message) {
        transfer_result outcome;
        {
            std::lock_guard lock(ctx->mutex);
            if (is_terminal_status(to_transfer_status(ctx->state))) return;
            if (ctx->output_file) {
                ctx->output_file->close();
                ctx->output_file.reset();
            }
            ctx->state = internal_transfer_state::failed; ctx->error_message = message;
            if(!ctx->checkpoint) { std::error_code ec; std::filesystem::remove(ctx->temp_path,ec); }
            outcome = {false, ctx->remote_name, ctx->transferred_bytes, message}; ctx->cv.notify_all();
        }
        notify_batches();
        if (auto callback = completion_callback()) { try { callback(outcome); } catch (...) {} }
    }

    explicit impl(client_config cfg) : config(std::move(cfg)) {
        if(!config.checkpoint_directory.empty()) {
            resume_handler_config settings(config.checkpoint_directory); settings.checkpoint_interval=1; settings.auto_cleanup=false;
            checkpoints=std::make_unique<resume_handler>(settings);
        }
        // Initialize bandwidth limiters if limits are configured
        if (config.upload_bandwidth_limit.has_value()) {
            upload_limiter = std::make_unique<bandwidth_limiter>(
                config.upload_bandwidth_limit.value());
        }
        if (config.download_bandwidth_limit.has_value()) {
            download_limiter = std::make_unique<bandwidth_limiter>(
                config.download_bandwidth_limit.value());
        }
    }

    void set_state(connection_state new_state) {
        std::lock_guard lock(reconnect_mutex); state_locked(new_state);
    }

};

// Builder implementation
file_transfer_client::builder::builder() = default;

auto file_transfer_client::builder::with_transfer_timeout(std::chrono::milliseconds timeout) -> builder& {
    config_.transfer_timeout = timeout;
    return *this;
}

auto file_transfer_client::builder::with_compression(compression_mode mode) -> builder& {
    config_.compression = mode;
    return *this;
}

auto file_transfer_client::builder::with_compression_level(compression_level level) -> builder& {
    config_.comp_level = level;
    return *this;
}

auto file_transfer_client::builder::with_chunk_size(std::size_t size) -> builder& {
    config_.chunk_size = size;
    return *this;
}

auto file_transfer_client::builder::with_auto_reconnect(
    bool enable, reconnect_policy policy) -> builder& {
    config_.auto_reconnect = enable;
    config_.reconnect = policy;
    return *this;
}

auto file_transfer_client::builder::with_upload_bandwidth_limit(
    std::size_t bytes_per_second) -> builder& {
    config_.upload_bandwidth_limit = bytes_per_second;
    return *this;
}

auto file_transfer_client::builder::with_download_bandwidth_limit(
    std::size_t bytes_per_second) -> builder& {
    config_.download_bandwidth_limit = bytes_per_second;
    return *this;
}

auto file_transfer_client::builder::with_connect_timeout(
    std::chrono::milliseconds timeout) -> builder& {
    config_.connect_timeout = timeout;
    return *this;
}

auto file_transfer_client::builder::with_progress_interval(
    std::chrono::milliseconds interval) -> builder& {
    config_.progress.callback_interval = interval;
    return *this;
}

auto file_transfer_client::builder::with_progress_config(
    const progress_config& config) -> builder& {
    config_.progress = config;
    return *this;
}

auto file_transfer_client::builder::with_encryption(bool enable) -> builder& {
    config_.enable_encryption = enable;
    return *this;
}

auto file_transfer_client::builder::with_encryption_password(
    const std::string& password) -> builder& {
    config_.encryption_password = password;
    config_.encryption_key.clear();
    config_.enable_encryption = true;
    return *this;
}

auto file_transfer_client::builder::with_encryption_key(
    std::span<const std::byte> key) -> builder& {
    config_.encryption_key.assign(key.begin(), key.end());
    config_.encryption_password.clear();
    config_.enable_encryption = true;
    return *this;
}

auto file_transfer_client::builder::with_checkpoint_directory(std::filesystem::path directory) -> builder& {
    config_.checkpoint_directory=std::move(directory); return *this;
}

auto file_transfer_client::builder::with_transport(transfer_transport_config config) -> builder& {
    config_.transport = std::move(config); return *this;
}

auto file_transfer_client::builder::with_pipeline_window(std::size_t window) -> builder& {
    config_.pipeline_window = window;
    return *this;
}

auto file_transfer_client::builder::build() -> result<file_transfer_client> {
#ifndef FILE_TRANS_ENABLE_QUIC
    if (std::holds_alternative<quic_transport_config>(config_.transport))
        return unexpected{error{error_code::invalid_configuration, "QUIC transport is disabled in this build"}};
#endif

    if(!config_.checkpoint_directory.empty()) {
        std::error_code ec; std::filesystem::create_directories(config_.checkpoint_directory,ec);
        if(ec) return unexpected{error{error_code::file_write_error,ec.message()}};
    }
    if (!detail::valid_reconnect_policy(config_.reconnect))
        return unexpected{error{error_code::invalid_configuration, "Invalid reconnect delay or multiplier"}};
    if (config_.enable_encryption) {
        auto valid = transfer_crypto::validate_secret(config_.encryption_key, config_.encryption_password);
        if (!valid) return unexpected{valid.error()};
    }
    if (config_.connect_timeout <= std::chrono::milliseconds::zero() ||
        config_.transfer_timeout <= std::chrono::milliseconds::zero())
        return unexpected{error{error_code::invalid_configuration, "Connection and transfer deadlines must be positive"}};
    if (config_.chunk_size < 64 * 1024 || config_.chunk_size > 1024 * 1024) {
        return unexpected{error{error_code::invalid_chunk_size,
                               "Chunk size must be between 64KB and 1MB"}};
    }
    if (config_.pipeline_window == 0 || config_.pipeline_window > 64) {
        return unexpected{error{error_code::invalid_configuration,
                               "pipeline_window must be between 1 and 64"}};
    }

    return file_transfer_client{std::move(config_)};
}

// file_transfer_client implementation
file_transfer_client::file_transfer_client(client_config config)
    : impl_(std::make_unique<impl>(std::move(config))) {
    impl_->owner = this;
    // Initialize logger (safe to call multiple times)
    get_logger().initialize();

    impl_->transport = std::visit([](auto config) -> std::unique_ptr<transport_interface> {
        config.event_delivery_only = true;
        if constexpr (std::is_same_v<decltype(config), tcp_transport_config>) return tcp_transport::create(config);
        else return quic_transport::create(config);
    }, impl_->config.transport);
    auto* state = impl_.get();
    impl_->transport->on_event([state](const transport_event_data& event) {
        if (event.event == transport_event::data_received) {
            state->receive_bytes(event.data);
        } else if (event.event == transport_event::disconnected) {
            state->connection_lost();
        } else if (event.event == transport_event::error) {
            state->connection_lost();
        }
    });
    impl_->reconnect_worker=std::thread([state] { state->run_connections(); });
}

file_transfer_client::file_transfer_client(file_transfer_client&& other) noexcept : impl_(std::move(other.impl_)) {
    if (impl_) impl_->owner = this;
}
auto file_transfer_client::operator=(file_transfer_client&& other) noexcept
    -> file_transfer_client& {
    if (this != &other) {
        if (impl_) impl_->shutdown();
        impl_ = std::move(other.impl_);
        if (impl_) impl_->owner = this;
    }
    return *this;
}
file_transfer_client::~file_transfer_client() {
    // Workers call public control helpers through owner. Join them while
    // impl_ still points to the implementation (before unique_ptr resets it).
    if (impl_) impl_->shutdown();
}

auto file_transfer_client::connect(const endpoint& server_addr) -> result<void> {
    uint64_t generation;
    {
        std::lock_guard lock(impl_->reconnect_mutex);
        if (impl_->current_state==connection_state::connected || impl_->current_state==connection_state::connecting)
            return unexpected{error{error_code::already_initialized, "Client is already connected or connecting"}};
        impl_->manual_disconnect=true; impl_->retry_pending=false; impl_->connection_stop.request_stop();
        generation=++impl_->connection_generation; impl_->reconnect_cv.notify_all();
    }
    impl_->transport->cancel_pending();
    std::lock_guard operation(impl_->connection_operation_mutex);
    (void)impl_->transport->disconnect();
    {
        std::lock_guard lock(impl_->reconnect_mutex);
        if (generation!=impl_->connection_generation || impl_->closing)
            return unexpected{error{error_code::connection_failed, "Connection attempt cancelled"}};
        impl_->connection_stop=std::stop_source{};
        impl_->manual_disconnect=false; impl_->server_endpoint=server_addr;
        impl_->state_locked(connection_state::connecting);
    }
    impl_->decoder=wire::stream_decoder{};
    std::stop_token token;
    { std::lock_guard lock(impl_->reconnect_mutex); token=impl_->connection_stop.get_token(); }
    auto connected=impl_->transport->connect_cancellable(server_addr,impl_->config.connect_timeout,token);
    std::lock_guard lock(impl_->reconnect_mutex);
    if (generation!=impl_->connection_generation || impl_->manual_disconnect || impl_->closing)
        return unexpected{error{error_code::connection_failed, "Connection attempt cancelled"}};
    impl_->state_locked(connected ? connection_state::connected : connection_state::disconnected);
    if (!connected) return unexpected{connected.error()};
    return {};
}

auto file_transfer_client::disconnect() -> result<void> {
    {
        std::lock_guard lock(impl_->reconnect_mutex);
        impl_->manual_disconnect=true; impl_->retry_pending=false; impl_->connection_stop.request_stop(); ++impl_->connection_generation;
        impl_->state_locked(connection_state::disconnected);
    }
    impl_->transport->cancel_pending();
    impl_->fail_channels(error{error_code::connection_lost, "Client disconnected"});
    std::lock_guard operation(impl_->connection_operation_mutex);
    return impl_->transport->disconnect();
}

auto file_transfer_client::is_connected() const -> bool {
    return impl_->current_state == connection_state::connected;
}

auto file_transfer_client::transport_name() const -> std::string { return std::string(impl_->transport->type()); }
auto file_transfer_client::network_bytes() const -> std::pair<uint64_t, uint64_t> {
    auto stats = impl_->transport->get_statistics(); return {stats.bytes_sent, stats.bytes_received};
}

auto file_transfer_client::resumable_transfers() const -> std::vector<transfer_state> {
    return impl_->checkpoints ? impl_->checkpoints->list_resumable_transfers() : std::vector<transfer_state>{};
}

auto file_transfer_client::state() const -> connection_state {
    return impl_->current_state;
}

auto file_transfer_client::upload_file(
    const std::filesystem::path& local_path, const std::string& remote_name,
    const upload_options& options) -> result<transfer_handle> {
    if (!is_connected()) return unexpected{error{error_code::not_initialized, "Client is not connected"}};
    if (options.encrypt.value_or(impl_->config.enable_encryption)) {
        auto valid = transfer_crypto::validate_secret(impl_->config.encryption_key, impl_->config.encryption_password);
        if (!valid) return unexpected{valid.error()};
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(local_path, ec))
        return unexpected{error{error_code::file_not_found, "Local file not found: " + local_path.string()}};
    auto size = std::filesystem::file_size(local_path, ec);
    if (ec) return unexpected{error{error_code::file_read_error, ec.message()}};
    const auto name=remote_name.empty() ? local_path.filename().string() : remote_name;
    std::optional<transfer_state> restored;
    if((options.resumable || options.resume_id) && !impl_->checkpoints)
        return unexpected{error{error_code::invalid_configuration,"Resumable transfers require a checkpoint directory"}};
    if(options.resume_id) {
        auto loaded=impl_->restore_checkpoint(*options.resume_id,true,local_path,name);
        if(!loaded) return unexpected{loaded.error()};
        if(size!=loaded.value().total_size || !checksum::verify_sha256(local_path,loaded.value().sha256))
            return unexpected{error{error_code::file_hash_mismatch,"Upload source changed since checkpoint"}};
        restored=std::move(loaded.value());
        if(options.encrypt && *options.encrypt!=restored->encrypted)
            return unexpected{error{error_code::invalid_configuration,"Cannot change encryption while resuming"}};
        if(restored->encrypted) {
            auto valid=transfer_crypto::validate_secret(impl_->config.encryption_key,impl_->config.encryption_password);
            if(!valid) return unexpected{valid.error()};
        }
    }
    auto handle_id = impl_->next_transfer_id++;
    auto ctx = std::make_shared<upload_context>();
    ctx->tid = transfer_id::generate(); ctx->local_path = local_path;
    ctx->remote_name = remote_name.empty() ? local_path.filename().string() : remote_name;
    ctx->options = options; ctx->checkpoint=std::move(restored);
    if(ctx->checkpoint) {
        ctx->tid=ctx->checkpoint->id; ctx->recovering=true; ctx->options.resumable=true;
        ctx->options.compression=static_cast<compression_mode>(ctx->checkpoint->compression);
        ctx->options.encrypt=ctx->checkpoint->encrypted; ctx->options.overwrite=ctx->checkpoint->overwrite;
        ctx->file_hash=ctx->checkpoint->sha256;
    }
    ctx->state = internal_transfer_state::initializing;
    ctx->file_size = size; ctx->start_time = std::chrono::steady_clock::now();
    { std::lock_guard lock(impl_->upload_mutex); impl_->upload_contexts[handle_id] = ctx; }
    auto response = impl_->open_channel(ctx->tid);
    auto* state = impl_.get();
    state->launch([state, ctx, response]() mutable {
        auto send = [&](message_type type, auto value) {
            if constexpr (requires { value.auth_tag; }) {
                if (ctx->crypto) {
                    auto signed_value = ctx->crypto->sign(type, value);
                    if (!signed_value) throw std::runtime_error(signed_value.error().message);
                }
            }
            auto sent = state->send(type, value);
            if (!sent) throw std::runtime_error(sent.error().message);
        };
        auto receive = [&]<class T>(message_type expected) -> T {
            auto frame = state->receive(response);
            if (!frame) throw std::runtime_error(frame.error().message);
            if (frame.value().type == message_type::upload_reject) {
                auto reject = wire::decode<msg_upload_reject>(frame.value().payload());
                throw std::runtime_error(reject ? reject.value().message : reject.error().message);
            }
            if (frame.value().type != expected) throw std::runtime_error("Unexpected upload response");
            auto value = wire::decode<T>(frame.value().payload());
            if (!value) throw std::runtime_error(value.error().message);
            if (ctx->crypto && expected != message_type::upload_accept) {
                auto verified = ctx->crypto->verify(expected, value.value());
                if (!verified) throw std::runtime_error(verified.error().message);
            }
            return std::move(value.value());
        };
        for(;;) {
        try {
            std::string file_hash;
            {
                std::lock_guard lock(ctx->mutex);
                file_hash = ctx->file_hash;
            }
            if (file_hash.empty()) {
                auto hash = checksum::sha256_file(ctx->local_path);
                if (!hash) throw std::runtime_error(hash.error().message);
                file_hash = std::move(hash.value());
            }
            if(ctx->checkpoint && file_hash!=ctx->checkpoint->sha256) throw std::runtime_error("Upload source changed since checkpoint");
            msg_upload_request request{};
            request.resumable=ctx->options.resumable; request.resuming=ctx->recovering;
            if(ctx->recovering) {
                request.resume_from=detail::checkpoint_prefix(*ctx->checkpoint).value();
                request.resume_chunk_size=ctx->checkpoint->chunk_size;
            }
            request.transfer_id = ctx->tid.bytes; request.filename = ctx->remote_name; request.file_size = ctx->file_size;
            for (std::size_t i = 0; i < 32; ++i)
                request.sha256_hash[i] = static_cast<uint8_t>(std::stoul(file_hash.substr(i * 2, 2), nullptr, 16));
            const auto compression = ctx->options.compression.value_or(state->config.compression);
            request.compression = compression == compression_mode::none ? wire_compression_mode::none :
                (compression == compression_mode::always ? wire_compression_mode::lz4 : wire_compression_mode::adaptive);
            request.options = transfer_options::verify_checksum;
            if (ctx->options.overwrite) request.options = request.options | transfer_options::overwrite_existing;
            if (ctx->options.encrypt.value_or(state->config.enable_encryption)) {
                request.encryption = wire_encryption_algorithm::aes_256_gcm;
                auto salt = transfer_crypto::random_salt();
                if (!salt) throw std::runtime_error(salt.error().message);
                request.encryption_salt = salt.value();
                auto crypto = transfer_crypto::create(state->config.encryption_key, state->config.encryption_password,
                    ctx->tid, request.encryption_salt, true);
                if (!crypto) throw std::runtime_error(crypto.error().message);
                ctx->crypto = std::move(crypto.value());
            }
            if (!state->wait_active(ctx)) throw std::runtime_error("Upload interrupted");
            send(message_type::upload_request, request);
            auto accepted = receive.template operator()<msg_upload_accept>(message_type::upload_accept);
            if (!chunk_config{accepted.chunk_size}.validate() || accepted.resume_offset>ctx->file_size ||
                (!request.resuming && accepted.resume_offset) || accepted.resumable!=request.resumable ||
                (accepted.resume_offset!=ctx->file_size && accepted.resume_offset%accepted.chunk_size) ||
                accepted.encryption != request.encryption || accepted.compression != request.compression)
                throw std::runtime_error("Invalid upload negotiation response");
            if (ctx->crypto) {
                auto crypto = transfer_crypto::create(state->config.encryption_key, state->config.encryption_password,
                    ctx->tid, request.encryption_salt, true, &accepted.encryption_salt);
                if (!crypto) throw std::runtime_error(crypto.error().message);
                ctx->crypto = std::move(crypto.value());
                auto verified = ctx->crypto->verify(message_type::upload_accept, accepted);
                if (!verified) throw std::runtime_error(verified.error().message);
            }
            const auto start_index=accepted.resume_offset/accepted.chunk_size+(accepted.resume_offset%accepted.chunk_size!=0);
            if(ctx->options.resumable) {
                std::lock_guard lock(ctx->mutex);
                if(is_terminal_status(to_transfer_status(ctx->state))) throw std::runtime_error("Upload interrupted");
                if(!ctx->checkpoint) {
                    ctx->checkpoint=detail::new_checkpoint(ctx->tid,ctx->remote_name,ctx->file_size,accepted.chunk_size,file_hash,
                        true,static_cast<uint8_t>(request.compression),static_cast<bool>(ctx->crypto),ctx->options.overwrite);
                    state->identify_checkpoint(*ctx->checkpoint,ctx->local_path);
                } else if(accepted.chunk_size!=ctx->checkpoint->chunk_size || accepted.resume_offset<ctx->checkpoint->transferred_bytes)
                    throw std::runtime_error("Server lost acknowledged upload chunks");
                detail::mark_prefix(*ctx->checkpoint,start_index);
                auto saved=state->checkpoints->save_state(*ctx->checkpoint); if(!saved) throw std::runtime_error(saved.error().message);
            }
            {
                std::lock_guard lock(ctx->mutex);
                if (is_terminal_status(to_transfer_status(ctx->state))) throw std::runtime_error("Upload interrupted");
                ctx->chunk_size = accepted.chunk_size;
                ctx->total_chunks = ctx->file_size / accepted.chunk_size + (ctx->file_size % accepted.chunk_size != 0);
                ctx->transferred_chunks=start_index; ctx->transferred_bytes=accepted.resume_offset;
                ctx->file_hash = file_hash; ctx->state = internal_transfer_state::transferring;
            }
            std::ifstream file(ctx->local_path, std::ios::binary);
            if (!file) throw std::runtime_error("Unable to open upload source");
            file.seekg(static_cast<std::streamoff>(accepted.resume_offset));
            compression_engine compressor(state->config.comp_level);
            uint64_t wire_bytes = 0;
            const uint64_t window = ctx->options.resumable ? 1 : std::max<std::size_t>(1, state->config.pipeline_window);
            struct pending_upload_slot {
                uint64_t chunk_index{0};
                uint32_t original_size{0};
                uint32_t wire_size{0};
                bool active{false};
            };
            std::vector<pending_upload_slot> in_flight(window);
            uint64_t oldest_unacked = start_index;
            uint64_t next_to_send = start_index;
            struct budget_guard {
                impl* state;
                std::size_t held{0};
                ~budget_guard() { state->release_send_budget(held); }
            } send_budget{state, 0};

            auto handle_ack_frame = [&](impl::raw_frame&& frame) {
                if (frame.type == message_type::upload_reject) {
                    auto reject = wire::decode<msg_upload_reject>(frame.payload());
                    throw std::runtime_error(reject ? reject.value().message : reject.error().message);
                }
                if (frame.type != message_type::chunk_ack) {
                    throw std::runtime_error("Unexpected upload response");
                }
                auto ack = wire::decode<msg_chunk_ack>(frame.payload());
                if (!ack) throw std::runtime_error(ack.error().message);
                if (ctx->crypto) {
                    auto verified = ctx->crypto->verify(message_type::chunk_ack, ack.value());
                    if (!verified) throw std::runtime_error(verified.error().message);
                }
                const auto idx = ack.value().chunk_index;
                auto& slot = in_flight[idx % window];
                if (idx < oldest_unacked || idx >= next_to_send || !slot.active || slot.chunk_index != idx) {
                    throw std::runtime_error("Invalid upload chunk acknowledgement");
                }
                slot.active = false;
                wire_bytes += slot.wire_size;
                const auto wire_release = std::min<std::size_t>(send_budget.held, slot.wire_size);
                send_budget.held -= wire_release;
                state->release_send_budget(wire_release);
                const auto orig_size = slot.original_size;
                while (oldest_unacked < next_to_send && !in_flight[oldest_unacked % window].active) {
                    ++oldest_unacked;
                }
                transfer_progress progress;
                {
                    std::lock_guard lock(ctx->mutex);
                    if (is_terminal_status(to_transfer_status(ctx->state))) throw std::runtime_error("Upload interrupted");
                    if (ctx->checkpoint) {
                        detail::mark_prefix(*ctx->checkpoint, idx + 1);
                        auto saved = state->checkpoints->save_state(*ctx->checkpoint);
                        if (!saved) throw std::runtime_error(saved.error().message);
                    }
                    ++ctx->transferred_chunks;
                    ctx->transferred_bytes += orig_size;
                    progress = {ctx->remote_name, ctx->transferred_bytes, ctx->file_size,
                        ctx->file_size ? 100.0 * ctx->transferred_bytes / ctx->file_size : 100.0};
                }
                if (auto callback = state->progress_observer()) { try { callback(progress); } catch (...) {} }
            };

            chunk data;
            data.data.reserve(accepted.chunk_size);
            while (oldest_unacked < ctx->total_chunks) {
                for (;;) {
                    auto arrived = state->try_receive(response);
                    if (!arrived) throw std::runtime_error(arrived.error().message);
                    if (!arrived.value()) break;
                    handle_ack_frame(std::move(*arrived.value()));
                }
                if (oldest_unacked >= ctx->total_chunks) break;
                if (next_to_send >= ctx->total_chunks || (next_to_send - oldest_unacked) >= window) {
                    if (!state->wait_active(ctx)) throw std::runtime_error("Upload interrupted");
                    auto frame = state->receive(response);
                    if (!frame) throw std::runtime_error(frame.error().message);
                    handle_ack_frame(std::move(frame.value()));
                    continue;
                }
                if (!state->wait_active(ctx)) throw std::runtime_error("Upload interrupted");
                auto& h = data.header;
                h = chunk_header{};
                h.id = ctx->tid;
                h.chunk_index = next_to_send;
                h.chunk_offset = next_to_send * accepted.chunk_size;
                h.original_size = static_cast<uint32_t>(std::min<uint64_t>(accepted.chunk_size, ctx->file_size - h.chunk_offset));
                data.data.resize(h.original_size);
                file.read(reinterpret_cast<char*>(data.data.data()), h.original_size);
                if (!file || file.gcount() != h.original_size) throw std::runtime_error("Upload source changed or could not be read");
                h.checksum = checksum::crc32(data.data);
                if (next_to_send == 0) h.flags |= chunk_flags::first_chunk;
                if (next_to_send + 1 == ctx->total_chunks) h.flags |= chunk_flags::last_chunk;
                if (compression != compression_mode::none) {
                    if (compression == compression_mode::adaptive && !compressor.is_compressible(data.data)) {
                        compressor.record_skipped(data.data.size());
                    } else {
                        auto encoded = compressor.compress(data.data);
                        if (!encoded) throw std::runtime_error(encoded.error().message);
                        if (encoded.value().size() < data.data.size()) {
                            data.data = std::move(encoded.value());
                            h.flags |= chunk_flags::compressed;
                        }
                    }
                }
                h.compressed_size = static_cast<uint32_t>(data.data.size());
                if (ctx->crypto) {
                    auto sealed = ctx->crypto->seal(data);
                    if (!sealed) throw std::runtime_error(sealed.error().message);
                }
                if (!state->throttle(ctx, state->upload_limiter.get(), data.data.size())) throw std::runtime_error("Upload interrupted");
                const std::size_t wire_chunk_size = data.data.size();
                while (!state->try_reserve_send_budget(wire_chunk_size)) {
                    if (!state->wait_active(ctx)) throw std::runtime_error("Upload interrupted");
                    if (send_budget.held > 0) {
                        auto frame = state->receive(response);
                        if (!frame) throw std::runtime_error(frame.error().message);
                        handle_ack_frame(std::move(frame.value()));
                    } else if (!state->wait_send_budget_step(ctx, wire_chunk_size)) {
                        throw std::runtime_error("Upload send queue budget timeout");
                    }
                }
                send_budget.held += wire_chunk_size;
                in_flight[next_to_send % window] = pending_upload_slot{next_to_send, h.original_size, static_cast<uint32_t>(wire_chunk_size), true};
                send(message_type::chunk_data, data);
                ++next_to_send;
            }
            if (!state->wait_active(ctx)) throw std::runtime_error("Upload interrupted");
            { std::lock_guard lock(ctx->mutex); ctx->state = internal_transfer_state::completing; }
            send(message_type::upload_complete, msg_upload_complete{ctx->tid.bytes, ctx->total_chunks, ctx->file_size, wire_bytes});
            auto ack = receive.template operator()<msg_upload_ack>(message_type::upload_ack);
            if (ack.verified != 1) throw std::runtime_error("Server did not verify uploaded file");
            state->finish_upload(ctx, true); break;
        } catch (const std::exception& err) {
            if(ctx->checkpoint && state->current_state==connection_state::reconnecting && state->wait_for_reconnection()) {
                bool cancelled;
                { std::lock_guard lock(ctx->mutex); cancelled=is_terminal_status(to_transfer_status(ctx->state)); }
                if(!cancelled) {
                    auto loaded=detail::load_checkpoint(*state->checkpoints,ctx->tid);
                    if(loaded) {
                        {
                            std::lock_guard lock(ctx->mutex);
                            if(is_terminal_status(to_transfer_status(ctx->state))) break;
                            ctx->checkpoint=std::move(loaded.value()); ctx->recovering=true; ctx->crypto.reset();
                        }
                        state->close_channel(ctx->tid); response=state->open_channel(ctx->tid); continue;
                    }
                }
            }
            if(!ctx->checkpoint) (void)state->send(message_type::transfer_cancel,msg_transfer_cancel{ctx->tid.bytes,0,err.what()});
            state->finish_upload(ctx,false,err.what()); break;
        }
        }
        state->close_channel(ctx->tid);
    });
    return transfer_handle{handle_id, this};
}

auto file_transfer_client::download_file(
    const std::string& remote_name,
    const std::filesystem::path& local_path,
    const download_options& options) -> result<transfer_handle> {

    // Validate connection state
    if (!is_connected()) {
        FT_LOG_ERROR(log_category::client, "Download failed: client is not connected");
        return unexpected{error{error_code::not_initialized,
                               "Client is not connected"}};
    }

    if (options.encrypt.value_or(impl_->config.enable_encryption)) {
        auto valid = transfer_crypto::validate_secret(impl_->config.encryption_key, impl_->config.encryption_password);
        if (!valid) return unexpected{valid.error()};
    }

    // Validate remote filename
    if (remote_name.empty()) {
        FT_LOG_ERROR(log_category::client, "Download failed: remote filename is empty");
        return unexpected{error{error_code::invalid_file_path,
                               "Remote filename is empty"}};
    }

    // Validate local path
    if (local_path.empty()) {
        FT_LOG_ERROR(log_category::client, "Download failed: local path is empty");
        return unexpected{error{error_code::invalid_file_path,
                               "Local path is empty"}};
    }

    std::optional<transfer_state> restored;
    bool already_committed=false;
    if((options.resumable || options.resume_id) && (!impl_->checkpoints || !options.verify_hash))
        return unexpected{error{error_code::invalid_configuration,"Resumable downloads require checkpoints and final hash verification"}};
    if(options.resume_id) {
        auto loaded=impl_->restore_checkpoint(*options.resume_id,false,local_path,remote_name);
        if(!loaded) return unexpected{loaded.error()};
        auto temporary=local_path; temporary+="."+loaded.value().id.to_string()+".part";
        auto valid=detail::validate_partial(temporary,loaded.value());
        already_committed=loaded.value().is_complete() && checksum::verify_sha256(local_path,loaded.value().sha256);
        if(!valid && !already_committed) return unexpected{valid.error()};
        restored=std::move(loaded.value());
        if(options.encrypt && *options.encrypt!=restored->encrypted)
            return unexpected{error{error_code::invalid_configuration,"Cannot change encryption while resuming"}};
        if(restored->encrypted) {
            auto secret=transfer_crypto::validate_secret(impl_->config.encryption_key,impl_->config.encryption_password);
            if(!secret) return unexpected{secret.error()};
        }
    }

    // Check if file already exists (unless overwrite is enabled)
    if (!options.overwrite && !already_committed && std::filesystem::exists(local_path)) {
        FT_LOG_ERROR(log_category::client,
            "Download failed: file already exists: " + local_path.string());
        return unexpected{error{error_code::file_already_exists,
                               "File already exists: " + local_path.string()}};
    }

    // Ensure parent directory exists
    auto parent_path = local_path.parent_path();
    if (!parent_path.empty() && !std::filesystem::exists(parent_path)) {
        std::error_code ec;
        std::filesystem::create_directories(parent_path, ec);
        if (ec) {
            FT_LOG_ERROR(log_category::client,
                "Download failed: cannot create directory: " + parent_path.string());
            return unexpected{error{error_code::file_access_denied,
                                   "Cannot create directory: " + parent_path.string()}};
        }
    }

    // Generate transfer ID and handle
    auto handle_id = impl_->next_transfer_id++;
    transfer_handle handle{handle_id, this};

    // Create download context
    auto ctx = std::make_shared<download_context>();
    ctx->tid = transfer_id::generate();
    ctx->remote_name = remote_name;
    ctx->local_path = local_path;
    ctx->options = options; ctx->checkpoint=std::move(restored);
    if(ctx->checkpoint) {
        ctx->tid=ctx->checkpoint->id; ctx->recovering=true; ctx->options.resumable=true;
        ctx->options.encrypt=ctx->checkpoint->encrypted; ctx->options.overwrite=ctx->checkpoint->overwrite;
    }
    ctx->state = internal_transfer_state::initializing;
    ctx->start_time = std::chrono::steady_clock::now();

    // Create temp file path
    ctx->temp_path = local_path;
    ctx->temp_path += "." + ctx->tid.to_string() + ".part";

    // Log download start with context
    transfer_log_context log_ctx;
    log_ctx.transfer_id = ctx->tid.to_string();
    log_ctx.filename = remote_name;
    FT_LOG_INFO_CTX(log_category::client, "Starting file download", log_ctx);

    // Store download context
    {
        std::lock_guard lock(impl_->download_mutex);
        impl_->download_contexts[handle_id] = ctx;
    }

    if(already_committed) {
        {
            std::lock_guard lock(ctx->mutex);
            ctx->file_size=ctx->checkpoint->total_size; ctx->total_chunks=ctx->checkpoint->total_chunks;
            ctx->received_chunks=ctx->total_chunks; ctx->bytes_received=ctx->file_size;
            ctx->chunk_size=ctx->checkpoint->chunk_size; ctx->expected_sha256=ctx->checkpoint->sha256;
            ctx->state=internal_transfer_state::completed;
            (void)impl_->checkpoints->delete_state(ctx->tid);
        }
        { std::lock_guard lock(impl_->stats_mutex); ++impl_->statistics.total_files_downloaded; impl_->statistics.total_bytes_downloaded+=ctx->file_size; }
        if(auto callback=impl_->completion_callback()) { try { callback({true,ctx->remote_name,ctx->file_size,{}}); } catch(...) {} }
        return handle;
    }

    auto response = impl_->open_channel(ctx->tid);
    auto* state = impl_.get();
    state->launch([state, ctx, response, handle_id]() mutable {
        auto checked = [](auto result) {
            if (!result) throw std::runtime_error(result.error().message);
        };
        auto send = [&](message_type type, auto value) {
            if (ctx->crypto) checked(ctx->crypto->sign(type, value));
            checked(state->send(type, value));
        };
        for(;;) {
        try {
            msg_download_request request{};
            request.transfer_id = ctx->tid.bytes; request.filename = ctx->remote_name;
            request.compression = static_cast<wire_compression_mode>(ctx->checkpoint ? ctx->checkpoint->compression : static_cast<uint8_t>(ctx->options.compression.value_or(state->config.compression)));
            request.resumable=ctx->options.resumable; request.resuming=ctx->recovering;
            if(ctx->recovering) {
                request.resume_from=detail::checkpoint_prefix(*ctx->checkpoint).value();
                request.resume_chunk_size=ctx->checkpoint->chunk_size;
                for(size_t i=0;i<32;++i) request.resume_hash[i]=static_cast<uint8_t>(std::stoul(ctx->checkpoint->sha256.substr(i*2,2),nullptr,16));
            }
            if (ctx->options.encrypt.value_or(state->config.enable_encryption)) {
                request.encryption = wire_encryption_algorithm::aes_256_gcm;
                auto salt = transfer_crypto::random_salt();
                if (!salt) throw std::runtime_error(salt.error().message);
                request.encryption_salt = salt.value();
                auto crypto = transfer_crypto::create(state->config.encryption_key, state->config.encryption_password,
                    ctx->tid, request.encryption_salt, false);
                if (!crypto) throw std::runtime_error(crypto.error().message);
                ctx->crypto = std::move(crypto.value());
            }
            send(message_type::download_request, request);
            auto first = state->receive(response);
            if (!first) throw std::runtime_error(first.error().message);
            if (first.value().type == message_type::download_reject) {
                auto reject = wire::decode<msg_download_reject>(first.value().payload());
                throw std::runtime_error(reject ? reject.value().message : reject.error().message);
            }
            if (first.value().type != message_type::download_accept)
                throw std::runtime_error("Download data arrived before metadata");
            auto accepted = wire::decode<msg_download_accept>(first.value().payload());
            if (!accepted) throw std::runtime_error(accepted.error().message);
            const auto& metadata = accepted.value();
            if (metadata.compression != request.compression || metadata.resumable!=request.resumable ||
                metadata.resume_offset!=(ctx->recovering ? ctx->checkpoint->transferred_bytes : 0) ||
                metadata.encryption != request.encryption)
                throw std::runtime_error("Invalid download negotiation response");
            if (ctx->crypto) {
                auto crypto = transfer_crypto::create(state->config.encryption_key, state->config.encryption_password,
                    ctx->tid, request.encryption_salt, false, &metadata.encryption_salt);
                if (!crypto) throw std::runtime_error(crypto.error().message);
                ctx->crypto = std::move(crypto.value());
                checked(ctx->crypto->verify(message_type::download_accept, metadata));
            }
            std::string hash;
            for (auto byte : metadata.sha256_hash) {
                hash += "0123456789abcdef"[byte >> 4]; hash += "0123456789abcdef"[byte & 15];
            }
            {
                std::lock_guard lock(ctx->mutex);
                if(is_terminal_status(to_transfer_status(ctx->state))) throw std::runtime_error("Download interrupted");
                if(ctx->recovering && (metadata.file_size!=ctx->checkpoint->total_size ||
                   hash!=ctx->checkpoint->sha256 || metadata.chunk_size!=ctx->checkpoint->chunk_size ||
                   metadata.total_chunks!=ctx->checkpoint->total_chunks))
                    throw std::runtime_error("Download source metadata changed since checkpoint");
                if(ctx->options.resumable && !ctx->checkpoint) {
                    ctx->checkpoint=detail::new_checkpoint(ctx->tid,ctx->remote_name,metadata.file_size,metadata.chunk_size,hash,
                        false,static_cast<uint8_t>(request.compression),static_cast<bool>(ctx->crypto),ctx->options.overwrite);
                    state->identify_checkpoint(*ctx->checkpoint,ctx->local_path);
                }
                ctx->state=internal_transfer_state::initializing;
            }
            checked(state->owner.load()->set_download_metadata(handle_id, metadata.file_size,
                metadata.total_chunks, metadata.chunk_size, hash));
            uint64_t wire_bytes = 0;
            chunk data;
            data.data.reserve(metadata.chunk_size);
            while (state->wait_active(ctx)) {
                auto frame = state->receive(response);
                if (!frame) throw std::runtime_error(frame.error().message);
                if (frame.value().type == message_type::chunk_data) {
                    auto decoded = wire::decode_into(frame.value().payload(), data);
                    if (!decoded) throw std::runtime_error(decoded.error().message);
                    if (data.is_compressed() && metadata.compression == wire_compression_mode::none)
                        throw std::runtime_error("Unnegotiated compression");
                    wire_bytes += data.data.size();
                    if (is_encrypted(data.header.flags) != static_cast<bool>(ctx->crypto))
                        throw std::runtime_error("Unnegotiated chunk encryption");
                    if (ctx->crypto) checked(ctx->crypto->open(data));
                    checked(state->owner.load()->process_download_chunk_impl(handle_id, data, false));
                    send(message_type::chunk_ack, msg_chunk_ack{ctx->tid.bytes, data.header.chunk_index});
                } else if (frame.value().type == message_type::download_complete) {
                    auto completed = wire::decode<msg_download_complete>(frame.value().payload());
                    if (!completed) throw std::runtime_error(completed.error().message);
                    if (ctx->crypto) checked(ctx->crypto->verify(message_type::download_complete, completed.value()));
                    if (completed.value().total_chunks != metadata.total_chunks ||
                        completed.value().bytes_sent != metadata.file_size || completed.value().bytes_on_wire != wire_bytes)
                        throw std::runtime_error("Download completion totals mismatch");
                    checked(state->owner.load()->finalize_download_impl(handle_id, true));
                    send(message_type::download_ack, msg_download_ack{ctx->tid.bytes, 1, metadata.file_size});
                    checked(state->owner.load()->finalize_download(handle_id));
                    state->close_channel(ctx->tid); return;
                } else throw std::runtime_error("Unexpected download response");
            }
            throw std::runtime_error("Download interrupted");
        } catch (const std::exception& err) {
            if(ctx->checkpoint && state->current_state==connection_state::reconnecting && state->wait_for_reconnection()) {
                bool cancelled;
                { std::lock_guard lock(ctx->mutex); cancelled=is_terminal_status(to_transfer_status(ctx->state)); }
                if(!cancelled) {
                    auto loaded=detail::load_checkpoint(*state->checkpoints,ctx->tid);
                    if(loaded) {
                        {
                            std::lock_guard lock(ctx->mutex);
                            if(is_terminal_status(to_transfer_status(ctx->state))) break;
                            ctx->checkpoint=std::move(loaded.value()); ctx->recovering=true; ctx->crypto.reset();
                        }
                        state->close_channel(ctx->tid); response=state->open_channel(ctx->tid); continue;
                    }
                }
            }
            if(!ctx->checkpoint) (void)state->send(message_type::transfer_cancel,msg_transfer_cancel{ctx->tid.bytes,0,err.what()});
            state->fail_download(ctx,err.what()); break;
        }
        }
        state->close_channel(ctx->tid);
    });

    return handle;
}

auto file_transfer_client::process_download_chunk(
    uint64_t handle_id, const chunk& received_chunk) -> result<void> {
    return process_download_chunk_impl(handle_id, received_chunk, true);
}

auto file_transfer_client::process_download_chunk_impl(
    uint64_t handle_id, const chunk& received_chunk, bool finalize_on_last_chunk) -> result<void> {
    std::shared_ptr<download_context> ctx;
    {
        std::lock_guard lock(impl_->download_mutex);
        auto it = impl_->download_contexts.find(handle_id);
        if (it == impl_->download_contexts.end())
            return unexpected{error{error_code::transfer_not_found, "Download context not found"}};
        ctx = it->second;
    }
    if (!impl_->throttle(ctx, impl_->download_limiter.get(), received_chunk.data.size()))
        return unexpected{error{error_code::invalid_state_transition, "Download interrupted"}};
    std::unique_lock lock(ctx->mutex);
    if (is_terminal_status(to_transfer_status(ctx->state)))
        return unexpected{error{error_code::transfer_already_completed, "Download is already terminal"}};
    const auto& h = received_chunk.header;
    if ((ctx->state != download_state::transferring && ctx->state != download_state::paused) || h.chunk_index >= ctx->total_chunks ||
        ctx->received_indices.contains(h.chunk_index) || h.chunk_offset != h.chunk_index * ctx->chunk_size ||
        h.original_size != std::min<uint64_t>(ctx->chunk_size, ctx->file_size - h.chunk_offset) ||
        h.compressed_size != received_chunk.data.size() || is_encrypted(h.flags) ||
        (static_cast<uint8_t>(h.flags) & 0xf0) ||
        is_first_chunk(h.flags) != (h.chunk_index == 0) ||
        is_last_chunk(h.flags) != (h.chunk_index + 1 == ctx->total_chunks) ||
        (!received_chunk.is_compressed() && h.original_size != h.compressed_size))
        return unexpected{error{error_code::invalid_configuration, "Invalid, duplicate, or premature download chunk"}};
    std::span<const std::byte> data_span;
    if (received_chunk.is_compressed()) {
#ifdef FILE_TRANS_ENABLE_LZ4
        if (received_chunk.data.empty()) {
            ctx->decompress_buffer.clear();
            data_span = ctx->decompress_buffer;
        } else {
            if (ctx->decompress_buffer.capacity() < received_chunk.header.original_size) {
                ctx->decompress_buffer.reserve(received_chunk.header.original_size);
            }
            ctx->decompress_buffer.resize(received_chunk.header.original_size);
            const int decompressed_size = LZ4_decompress_safe(
                reinterpret_cast<const char*>(received_chunk.data.data()),
                reinterpret_cast<char*>(ctx->decompress_buffer.data()),
                static_cast<int>(received_chunk.data.size()),
                static_cast<int>(received_chunk.header.original_size));
            if (decompressed_size < 0) {
                return unexpected{error{error_code::internal_error,
                                       "LZ4 decompression failed: corrupted data"}};
            }
            if (static_cast<std::size_t>(decompressed_size) != received_chunk.header.original_size) {
                return unexpected{error{error_code::internal_error,
                                       "LZ4 decompression size mismatch"}};
            }
            data_span = ctx->decompress_buffer;
        }
#else
        return unexpected{error{error_code::internal_error,
                               "LZ4 compression not enabled"}};
#endif
    } else {
        data_span = received_chunk.data;
    }
    // CRC32 describes the original data, not its compressed wire encoding.
    if (!checksum::verify_crc32(data_span, received_chunk.header.checksum))
        return unexpected{error{error_code::chunk_checksum_error, "Chunk CRC32 verification failed"}};
    if (!ctx->output_file) {
        auto opened = detail::random_access_file::open_read_write(ctx->temp_path, false);
        if (!opened) return unexpected{opened.error()};
        ctx->output_file = std::move(opened.value());
    }
    auto wrote = ctx->output_file->pwrite_exact(received_chunk.header.chunk_offset, data_span);
    if (!wrote) return unexpected{wrote.error()};
    if(ctx->checkpoint) {
        if(h.chunk_index!=ctx->received_chunks)
            return unexpected{error{error_code::invalid_configuration,"Resumable download chunks must be ordered"}};
        auto flushed=ctx->output_file->sync(); if(!flushed) return flushed;
        auto checkpoint=*ctx->checkpoint; detail::mark_prefix(checkpoint,h.chunk_index+1);
        checkpoint.prefix_hash=detail::chain_hash(checkpoint.prefix_hash,data_span);
        auto saved=impl_->checkpoints->save_state(checkpoint); if(!saved) return saved;
        ctx->checkpoint=std::move(checkpoint);
    }
    if (ctx->options.verify_hash && !ctx->expected_sha256.empty() && !ctx->recovering &&
        h.chunk_index == ctx->hashed_next_index) {
        ctx->hasher.update(data_span);
        ++ctx->hashed_next_index;
    }
    ctx->received_indices.insert(h.chunk_index);
    ++ctx->received_chunks;
    ctx->bytes_received += data_span.size();
    if (ctx->state != download_state::paused) ctx->state = download_state::transferring;
    const bool complete = ctx->received_chunks >= ctx->total_chunks;
    transfer_progress progress{ctx->remote_name, ctx->bytes_received, ctx->file_size,
        ctx->file_size ? 100.0 * ctx->bytes_received / ctx->file_size : 100.0};
    lock.unlock();
    if (auto callback = impl_->progress_observer()) { try { callback(progress); } catch (...) {} }
    // finalize_download owns the context lock. Never call it while holding it.
    return complete && finalize_on_last_chunk ? finalize_download(handle_id) : result<void>{};
}

auto file_transfer_client::finalize_download(uint64_t handle_id) -> result<void> {
    return finalize_download_impl(handle_id, false);
}

auto file_transfer_client::finalize_download_impl(uint64_t handle_id, bool defer_terminal) -> result<void> {
    std::shared_ptr<download_context> ctx;
    {
        std::lock_guard lock(impl_->download_mutex);
        auto it = impl_->download_contexts.find(handle_id);
        if (it == impl_->download_contexts.end())
            return unexpected{error{error_code::transfer_not_found, "Download context not found"}};
        ctx = it->second;
    }
    std::unique_lock lock(ctx->mutex);
    if (ctx->state == download_state::completed) return {};
    if (is_terminal_status(to_transfer_status(ctx->state)))
        return unexpected{error{error_code::transfer_already_completed, "Download is already terminal"}};
    error failure;
    if (!ctx->output_committed) {
    if (ctx->output_file) {
        ctx->output_file->close();
        ctx->output_file.reset();
    }
    ctx->state = download_state::verifying;
    bool hash_ok = true;
    if (ctx->received_chunks != ctx->total_chunks || ctx->bytes_received != ctx->file_size) {
        failure = error{error_code::missing_chunks, "Download is incomplete"};
    } else if (ctx->options.verify_hash && !ctx->expected_sha256.empty()) {
        if (!ctx->recovering && ctx->hashed_next_index == ctx->total_chunks) {
            hash_ok = (ctx->hasher.finalize() == ctx->expected_sha256);
        } else if (!ctx->recovering && ctx->hashed_next_index > 0 && ctx->hashed_chunk_size > 0) {
            const uint64_t prefix_bytes = ctx->hashed_next_index * ctx->hashed_chunk_size;
            auto hashed = checksum::sha256_file_from(ctx->temp_path, prefix_bytes, ctx->hasher);
            hash_ok = hashed.has_value() && hashed.value() == ctx->expected_sha256;
        } else {
            hash_ok = checksum::verify_sha256(ctx->temp_path, ctx->expected_sha256);
        }
        if (!hash_ok) {
            failure = error{error_code::file_hash_mismatch, "SHA-256 verification failed"};
        }
    }
    if (!failure) {
        ctx->state = download_state::completing;
        auto committed = commit_file(ctx->temp_path, ctx->local_path, ctx->options.overwrite);
        if (!committed) failure = committed.error();
    }
    if (!failure) ctx->output_committed = true;
    }
    if (!failure && defer_terminal) return {};
    if(!failure && ctx->checkpoint) {
        auto synced=sync_directory(ctx->local_path.parent_path());
        if(!synced) failure=synced.error();
        else (void)impl_->checkpoints->delete_state(ctx->tid);
    }
    if (!failure) {
        std::lock_guard stats_lock(impl_->stats_mutex);
        ++impl_->statistics.total_files_downloaded;
        impl_->statistics.total_bytes_downloaded += ctx->bytes_received;
    }
    ctx->state = failure ? download_state::failed : download_state::completed;
    ctx->error_message = failure.message;
    if(failure && !ctx->checkpoint) { std::error_code ec; std::filesystem::remove(ctx->temp_path,ec); }
    transfer_result outcome{!failure, ctx->remote_name, ctx->bytes_received, failure.message};
    ctx->cv.notify_all();
    lock.unlock();
    impl_->notify_batches();
    if (auto callback = impl_->completion_callback()) { try { callback(outcome); } catch (...) {} }
    return failure ? result<void>{unexpected{failure}} : result<void>{};
}

auto file_transfer_client::cancel_download(uint64_t handle_id) -> result<void> {
    std::shared_ptr<download_context> ctx;
    {
        std::lock_guard lock(impl_->download_mutex);
        auto it = impl_->download_contexts.find(handle_id);
        if (it == impl_->download_contexts.end())
            return unexpected{error{error_code::transfer_not_found, "Download context not found"}};
        ctx = it->second;
    }
    std::unique_lock lock(ctx->mutex);
    if (ctx->state == download_state::cancelled) return {};
    if (is_terminal_status(to_transfer_status(ctx->state)))
        return unexpected{error{error_code::transfer_already_completed, "Download is already terminal"}};
    ctx->cancelled = true;
    ctx->state = download_state::cancelled;
    ctx->error_message = "Download cancelled";
    // Cleanup is serialized with chunk writes/finalization, then waiters and
    // observers see one fully established terminal outcome.
    if (ctx->output_file) {
        ctx->output_file->close();
        ctx->output_file.reset();
    }
    std::error_code ec;
    std::filesystem::remove(ctx->temp_path, ec);
    if(ctx->checkpoint) (void)impl_->checkpoints->delete_state(ctx->tid);
    transfer_result outcome{false, ctx->remote_name, ctx->bytes_received, ctx->error_message};
    const transfer_id tid = ctx->tid;
    ctx->cv.notify_all();
    lock.unlock();
    (void)impl_->send(message_type::transfer_cancel,msg_transfer_cancel{tid.bytes,0,"Download abandoned"});
    impl_->fail_channel(tid, error{error_code::invalid_state_transition, "Download cancelled"});
    impl_->notify_batches();
    if (auto callback = impl_->completion_callback()) { try { callback(outcome); } catch (...) {} }
    return {};
}

auto file_transfer_client::set_download_metadata(
    uint64_t handle_id,
    uint64_t file_size,
    uint64_t total_chunks,
    uint32_t chunk_size,
    const std::string& sha256_hash) -> result<void> {

    std::shared_ptr<download_context> ctx;
    {
        std::lock_guard lock(impl_->download_mutex);
        auto it = impl_->download_contexts.find(handle_id);
        if (it == impl_->download_contexts.end()) {
            return unexpected{error{error_code::not_initialized,
                                   "Download context not found"}};
        }
        ctx = it->second;
    }

    std::lock_guard ctx_lock(ctx->mutex);
    if (ctx->state != download_state::initializing || !chunk_config{chunk_size}.validate() ||
        total_chunks != file_size / chunk_size + (file_size % chunk_size != 0) ||
        file_size > static_cast<uint64_t>(std::numeric_limits<std::streamoff>::max()) ||
        (ctx->options.verify_hash && sha256_hash.size() != 64))
        return unexpected{error{error_code::invalid_configuration, "Invalid or repeated download metadata"}};
    ctx->file_size = file_size;
    ctx->total_chunks = total_chunks;
    ctx->chunk_size = chunk_size;
    ctx->expected_sha256 = sha256_hash;
    ctx->hasher.reset();
    ctx->hashed_next_index = 0;
    ctx->hashed_chunk_size = chunk_size;
    ctx->state = download_state::transferring;

    if(ctx->checkpoint) {
        if(ctx->recovering) {
            auto valid=detail::validate_partial(ctx->temp_path,*ctx->checkpoint); if(!valid) return valid;
        } else {
            auto allocated=detail::allocate_partial(ctx->temp_path,file_size); if(!allocated) return allocated;
        }
        auto opened = detail::random_access_file::open_read_write(ctx->temp_path, false);
        if (!opened) return unexpected{opened.error()};
        ctx->output_file = std::move(opened.value());
        auto prefix=detail::checkpoint_prefix(*ctx->checkpoint); if(!prefix) return unexpected{prefix.error()};
        ctx->received_indices.clear();
        for(uint64_t i=0;i<prefix.value();++i) ctx->received_indices.insert(i);
        ctx->received_chunks=prefix.value(); ctx->bytes_received=ctx->checkpoint->transferred_bytes;
        auto saved=impl_->checkpoints->save_state(*ctx->checkpoint); if(!saved) return saved;
        return {};
    }

    // Open persistent handle and pre-size temp file
    auto opened = detail::random_access_file::open_read_write(ctx->temp_path, true);
    if (!opened) return unexpected{error{error_code::file_write_error, "Cannot allocate download temporary file"}};
    if (file_size > 0) {
        const std::byte zero_byte{0};
        auto sized = opened.value()->pwrite_exact(file_size - 1, std::span<const std::byte>{&zero_byte, 1});
        if (!sized) {
            opened.value()->close();
            return unexpected{error{error_code::file_write_error, "Cannot allocate download temporary file"}};
        }
    }
    ctx->output_file = std::move(opened.value());

    return {};
}

auto file_transfer_client::list_files(
    const list_options& options) -> result<std::vector<file_info>> {

    if (!is_connected()) {
        return unexpected{error{error_code::not_initialized,
                               "Client is not connected"}};
    }

    if (options.offset > UINT32_MAX || options.limit > 10000 || options.pattern.size() > UINT16_MAX ||
        static_cast<uint8_t>(options.sort_by) > 2 || static_cast<uint8_t>(options.sort_order) > 1)
        return unexpected{error{error_code::invalid_configuration, "Invalid list options"}};
    const auto id = transfer_id::generate();
    auto response = impl_->open_channel(id);
    struct channel_guard {
        impl* state; transfer_id id;
        ~channel_guard() { state->close_channel(id); }
    } guard{impl_.get(), id};
    const auto limit = static_cast<uint32_t>(options.limit ? options.limit : 1000);
    auto sent = impl_->send(message_type::list_request, msg_list_request{id.bytes, options.pattern,
        static_cast<uint32_t>(options.offset), limit, options.sort_by, options.sort_order});
    if (!sent) return unexpected{sent.error()};
    auto frame = impl_->receive(response);
    if (!frame) return unexpected{frame.error()};
    if (frame.value().type != message_type::list_response)
        return unexpected{error{error_code::invalid_configuration, "Unexpected listing response"}};
    auto decoded = wire::decode<msg_list_response>(frame.value().payload());
    if (!decoded) return unexpected{decoded.error()};
    const auto& page = decoded.value();
    auto remaining = options.offset < page.total_count ? page.total_count - options.offset : 0;
    if (page.entries.size() != std::min<std::size_t>(remaining, limit) ||
        static_cast<bool>(page.has_more) != (remaining > limit))
        return unexpected{error{error_code::invalid_configuration, "Inconsistent listing pagination"}};
    std::vector<file_info> files;
    std::set<std::string> names;
    for (const auto& entry : page.entries) {
        if (entry.filename.empty() || !names.insert(entry.filename).second ||
            entry.modified_time > static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::duration::max()).count()))
            return unexpected{error{error_code::invalid_configuration, "Invalid listing metadata"}};
        std::string hash;
        if (std::any_of(entry.sha256_hash.begin(), entry.sha256_hash.end(), [](auto b) { return b != 0; }))
            for (auto b : entry.sha256_hash) { hash += "0123456789abcdef"[b >> 4]; hash += "0123456789abcdef"[b & 15]; }
        files.push_back({entry.filename, entry.file_size, std::move(hash),
            std::chrono::system_clock::time_point{std::chrono::seconds{entry.modified_time}}});
    }
    return files;
}

void file_transfer_client::on_progress(
    std::function<void(const transfer_progress&)> callback) {
    std::lock_guard lock(impl_->callbacks_mutex);
    impl_->progress_callback = std::move(callback);
}

void file_transfer_client::on_complete(
    std::function<void(const transfer_result&)> callback) {
    std::lock_guard lock(impl_->callbacks_mutex);
    impl_->complete_callback = std::move(callback);
}

void file_transfer_client::on_connection_state_changed(
    std::function<void(connection_state)> callback) {
    std::lock_guard lock(impl_->callbacks_mutex);
    impl_->state_callback = std::move(callback);
}

auto file_transfer_client::get_statistics() const -> client_statistics {
    client_statistics stats;
    {
        std::lock_guard lock(impl_->stats_mutex);
        stats = impl_->statistics;
    }

    // Count active transfers from upload and download contexts without holding map locks over ctx->mutex
    std::size_t active_count = 0;
    std::vector<std::shared_ptr<upload_context>> uploads;
    {
        std::lock_guard upload_lock(impl_->upload_mutex);
        uploads.reserve(impl_->upload_contexts.size());
        for (const auto& [id, ctx] : impl_->upload_contexts) {
            if (ctx) uploads.push_back(ctx);
        }
    }
    for (const auto& ctx : uploads) {
        std::lock_guard context_lock(ctx->mutex);
        if (!is_terminal_status(to_transfer_status(ctx->state))) {
            ++active_count;
        }
    }
    std::vector<std::shared_ptr<download_context>> downloads;
    {
        std::lock_guard download_lock(impl_->download_mutex);
        downloads.reserve(impl_->download_contexts.size());
        for (const auto& [id, ctx] : impl_->download_contexts) {
            if (ctx) downloads.push_back(ctx);
        }
    }
    for (const auto& ctx : downloads) {
        std::lock_guard context_lock(ctx->mutex);
        if (!is_terminal_status(to_transfer_status(ctx->state))) {
            ++active_count;
        }
    }
    stats.active_transfers = active_count;

    return stats;
}

auto file_transfer_client::get_compression_stats() const -> compression_statistics {
    std::lock_guard lock(impl_->stats_mutex);
    return impl_->compression_stats;
}

auto file_transfer_client::config() const -> const client_config& {
    return impl_->config;
}

// ============================================================================
// Transfer control methods
// ============================================================================

auto file_transfer_client::get_transfer_status(uint64_t handle_id) const
    -> transfer_status {
    // Check upload contexts
    std::shared_ptr<upload_context> upload_ctx;
    {
        std::lock_guard lock(impl_->upload_mutex);
        auto it = impl_->upload_contexts.find(handle_id);
        if (it != impl_->upload_contexts.end()) upload_ctx = it->second;
    }
    if (upload_ctx) {
        std::lock_guard ctx_lock(upload_ctx->mutex);
        return to_transfer_status(upload_ctx->state);
    }

    // Check download contexts
    std::shared_ptr<download_context> download_ctx;
    {
        std::lock_guard lock(impl_->download_mutex);
        auto it = impl_->download_contexts.find(handle_id);
        if (it != impl_->download_contexts.end()) download_ctx = it->second;
    }
    if (download_ctx) {
        std::lock_guard ctx_lock(download_ctx->mutex);
        return to_transfer_status(download_ctx->state);
    }

    return transfer_status::failed;
}

auto file_transfer_client::get_transfer_progress(uint64_t handle_id) const
    -> transfer_progress_info {
    // Check upload contexts
    std::shared_ptr<upload_context> upload_ctx;
    {
        std::lock_guard lock(impl_->upload_mutex);
        auto it = impl_->upload_contexts.find(handle_id);
        if (it != impl_->upload_contexts.end()) upload_ctx = it->second;
    }
    if (upload_ctx) {
        std::lock_guard ctx_lock(upload_ctx->mutex);
        return upload_ctx->get_progress_info();
    }

    // Check download contexts
    std::shared_ptr<download_context> download_ctx;
    {
        std::lock_guard lock(impl_->download_mutex);
        auto it = impl_->download_contexts.find(handle_id);
        if (it != impl_->download_contexts.end()) download_ctx = it->second;
    }
    if (download_ctx) {
        std::lock_guard ctx_lock(download_ctx->mutex);
        return download_ctx->get_progress_info();
    }

    return transfer_progress_info{};
}

auto file_transfer_client::pause_transfer(uint64_t handle_id) -> result<void> {
    // Try upload context first
    std::shared_ptr<upload_context> upload_ctx;
    {
        std::lock_guard lock(impl_->upload_mutex);
        auto it = impl_->upload_contexts.find(handle_id);
        if (it != impl_->upload_contexts.end()) upload_ctx = it->second;
    }
    if (upload_ctx) {
        std::lock_guard ctx_lock(upload_ctx->mutex);
        if (!is_valid_transition(upload_ctx->state,
                                 internal_transfer_state::paused)) {
            return unexpected{error{error_code::invalid_state_transition,
                "Cannot pause transfer in current state: " +
                std::string(to_string(to_transfer_status(upload_ctx->state)))}};
        }
        upload_ctx->state = internal_transfer_state::paused;
        return {};
    }

    // Try download context
    std::shared_ptr<download_context> download_ctx;
    {
        std::lock_guard lock(impl_->download_mutex);
        auto it = impl_->download_contexts.find(handle_id);
        if (it != impl_->download_contexts.end()) download_ctx = it->second;
    }
    if (download_ctx) {
        std::lock_guard ctx_lock(download_ctx->mutex);
        if (!is_valid_transition(download_ctx->state,
                                 internal_transfer_state::paused)) {
            return unexpected{error{error_code::invalid_state_transition,
                "Cannot pause transfer in current state: " +
                std::string(to_string(to_transfer_status(download_ctx->state)))}};
        }
        download_ctx->state = internal_transfer_state::paused;
        return {};
    }

    return unexpected{error{error_code::transfer_not_found,
                           "Transfer not found: " + std::to_string(handle_id)}};
}

auto file_transfer_client::resume_transfer(uint64_t handle_id) -> result<void> {
    // Try upload context first
    std::shared_ptr<upload_context> upload_ctx;
    {
        std::lock_guard lock(impl_->upload_mutex);
        auto it = impl_->upload_contexts.find(handle_id);
        if (it != impl_->upload_contexts.end()) upload_ctx = it->second;
    }
    if (upload_ctx) {
        std::lock_guard ctx_lock(upload_ctx->mutex);
        if (!is_valid_transition(upload_ctx->state,
                                 internal_transfer_state::transferring)) {
            return unexpected{error{error_code::invalid_state_transition,
                "Cannot resume transfer in current state: " +
                std::string(to_string(to_transfer_status(upload_ctx->state)))}};
        }
        upload_ctx->state = internal_transfer_state::transferring;
        upload_ctx->cv.notify_all();  // Wake up any paused workers
        return {};
    }

    // Try download context
    std::shared_ptr<download_context> download_ctx;
    {
        std::lock_guard lock(impl_->download_mutex);
        auto it = impl_->download_contexts.find(handle_id);
        if (it != impl_->download_contexts.end()) download_ctx = it->second;
    }
    if (download_ctx) {
        std::lock_guard ctx_lock(download_ctx->mutex);
        if (!is_valid_transition(download_ctx->state,
                                 internal_transfer_state::transferring)) {
            return unexpected{error{error_code::invalid_state_transition,
                "Cannot resume transfer in current state: " +
                std::string(to_string(to_transfer_status(download_ctx->state)))}};
        }
        download_ctx->state = internal_transfer_state::transferring;
        download_ctx->cv.notify_all();  // Wake up any paused workers
        return {};
    }

    return unexpected{error{error_code::transfer_not_found,
                           "Transfer not found: " + std::to_string(handle_id)}};
}

auto file_transfer_client::cancel_transfer(uint64_t handle_id) -> result<void> {
    std::shared_ptr<upload_context> upload;
    {
        std::lock_guard lock(impl_->upload_mutex);
        auto it = impl_->upload_contexts.find(handle_id);
        if (it != impl_->upload_contexts.end()) upload = it->second;
    }
    if (upload) {
        transfer_result outcome;
        {
            std::lock_guard lock(upload->mutex);
            if (upload->state == internal_transfer_state::cancelled) return {};
            if (is_terminal_status(to_transfer_status(upload->state)))
                return unexpected{error{error_code::transfer_already_completed, "Upload already terminal"}};
            upload->state = internal_transfer_state::cancelled;
            upload->error_message = "Upload cancelled";
            if(upload->checkpoint) (void)impl_->checkpoints->delete_state(upload->tid);
            upload->cv.notify_all();
            outcome = {false, upload->remote_name, upload->transferred_bytes, upload->error_message};
        }
        (void)impl_->send(message_type::transfer_cancel,msg_transfer_cancel{upload->tid.bytes,0,"Upload abandoned"});
        impl_->fail_channel(upload->tid, error{error_code::invalid_state_transition, "Upload cancelled"});
        impl_->notify_batches();
    if (auto callback = impl_->completion_callback()) { try { callback(outcome); } catch (...) {} }
        return {};
    }

    // cancel_download performs its own map lookup and retains shared ownership.
    bool download_exists;
    {
        std::lock_guard lock(impl_->download_mutex);
        download_exists = impl_->download_contexts.contains(handle_id);
    }
    if (download_exists) return cancel_download(handle_id);

    return unexpected{error{error_code::transfer_not_found,
                           "Transfer not found: " + std::to_string(handle_id)}};
}

auto file_transfer_client::wait_for_transfer(uint64_t handle_id)
    -> result<transfer_result_info> {
    // Use maximum timeout
    return wait_for_transfer(handle_id,
                             std::chrono::milliseconds::max());
}

auto file_transfer_client::wait_for_transfer(
    uint64_t handle_id,
    std::chrono::milliseconds timeout) -> result<transfer_result_info> {

    auto deadline = timeout == std::chrono::milliseconds::max()
        ? std::chrono::steady_clock::time_point::max()
        : std::chrono::steady_clock::now() + timeout;

    // Try upload context first
    {
        std::unique_lock lock(impl_->upload_mutex);
        auto it = impl_->upload_contexts.find(handle_id);
        if (it != impl_->upload_contexts.end() && it->second) {
            auto ctx = it->second;
            lock.unlock();  // Don't hold upload_mutex while waiting

            std::unique_lock ctx_lock(ctx->mutex);
            auto status = to_transfer_status(ctx->state);

            // Wait until terminal state or timeout
            while (!is_terminal_status(status)) {
                if (timeout == std::chrono::milliseconds::max()) {
                    ctx->cv.wait(ctx_lock);
                } else {
                    auto remaining = deadline - std::chrono::steady_clock::now();
                    if (remaining <= std::chrono::milliseconds::zero()) {
                        return unexpected{error{error_code::transfer_timeout,
                                               "Wait timed out"}};
                    }
                    ctx->cv.wait_for(ctx_lock, remaining);
                }
                status = to_transfer_status(ctx->state);
            }

            return ctx->get_result_info();
        }
    }

    // Try download context
    {
        std::unique_lock lock(impl_->download_mutex);
        auto it = impl_->download_contexts.find(handle_id);
        if (it != impl_->download_contexts.end() && it->second) {
            auto ctx = it->second;
            lock.unlock();  // Don't hold download_mutex while waiting

            std::unique_lock ctx_lock(ctx->mutex);
            auto status = to_transfer_status(ctx->state);

            // Wait until terminal state or timeout
            while (!is_terminal_status(status)) {
                if (timeout == std::chrono::milliseconds::max()) {
                    ctx->cv.wait(ctx_lock);
                } else {
                    auto remaining = deadline - std::chrono::steady_clock::now();
                    if (remaining <= std::chrono::milliseconds::zero()) {
                        return unexpected{error{error_code::transfer_timeout,
                                               "Wait timed out"}};
                    }
                    ctx->cv.wait_for(ctx_lock, remaining);
                }
                status = to_transfer_status(ctx->state);
            }

            return ctx->get_result_info();
        }
    }

    return unexpected{error{error_code::transfer_not_found,
                           "Transfer not found: " + std::to_string(handle_id)}};
}

// ============================================================================
// transfer_handle implementation
// ============================================================================

transfer_handle::transfer_handle() : id_(0), client_(nullptr) {}

transfer_handle::transfer_handle(uint64_t handle_id, file_transfer_client* client)
    : id_(handle_id), client_(client) {}

auto transfer_handle::get_id() const noexcept -> uint64_t {
    return id_;
}

auto transfer_handle::is_valid() const noexcept -> bool {
    return id_ != 0 && client_ != nullptr;
}

auto transfer_handle::get_status() const -> transfer_status {
    if (!is_valid()) {
        return transfer_status::failed;
    }
    return client_->get_transfer_status(id_);
}

auto transfer_handle::get_progress() const -> transfer_progress_info {
    if (!is_valid()) {
        return transfer_progress_info{};
    }
    return client_->get_transfer_progress(id_);
}

auto transfer_handle::pause() -> result<void> {
    if (!is_valid()) {
        return unexpected{error{error_code::not_initialized,
                               "Invalid transfer handle"}};
    }
    return client_->pause_transfer(id_);
}

auto transfer_handle::resume() -> result<void> {
    if (!is_valid()) {
        return unexpected{error{error_code::not_initialized,
                               "Invalid transfer handle"}};
    }
    return client_->resume_transfer(id_);
}

auto transfer_handle::cancel() -> result<void> {
    if (!is_valid()) {
        return unexpected{error{error_code::not_initialized,
                               "Invalid transfer handle"}};
    }
    return client_->cancel_transfer(id_);
}

auto transfer_handle::wait() -> result<transfer_result_info> {
    if (!is_valid()) {
        return unexpected{error{error_code::not_initialized,
                               "Invalid transfer handle"}};
    }
    return client_->wait_for_transfer(id_);
}

auto transfer_handle::wait_for(std::chrono::milliseconds timeout)
    -> result<transfer_result_info> {
    if (!is_valid()) {
        return unexpected{error{error_code::not_initialized,
                               "Invalid transfer handle"}};
    }
    return client_->wait_for_transfer(id_, timeout);
}

// ============================================================================
// Batch transfer methods
// ============================================================================

void file_transfer_client::impl::run_batch(const std::shared_ptr<batch_context>& batch) {
    for (;;) {
        auto observed = batch_epoch.load();
        std::vector<uint64_t> cancel;
        std::optional<std::size_t> next;
        {
            std::lock_guard lock(batch->mutex);
            if (closing) { batch->cancelled = true; batch->stop_reason = "Client shut down"; }
            for (auto& entry : batch->entries) {
                if (entry.state != batch_entry_state::running) continue;
                auto info = owner.load()->get_transfer_progress(*entry.handle);
                entry.known_size = info.total_bytes;
                entry.transferred = info.bytes_transferred;
                if (!is_terminal_status(owner.load()->get_transfer_status(*entry.handle))) continue;
                auto finished = owner.load()->wait_for_transfer(*entry.handle, std::chrono::milliseconds(0));
                entry.state = batch_entry_state::terminal;
                if (finished) {
                    entry.outcome.success = finished.value().success;
                    entry.outcome.bytes_transferred = finished.value().bytes_transferred;
                    entry.outcome.elapsed = finished.value().elapsed;
                    entry.outcome.error_message = finished.value().error_message;
                    entry.transferred = finished.value().bytes_transferred;
                } else entry.outcome.error_message = finished.error().message;
                if (!entry.outcome.success && !batch->options.continue_on_error) {
                    batch->cancelled = true;
                    batch->stop_reason = "Skipped after batch error";
                }
            }
            std::size_t active = 0, terminal = 0;
            for (auto& entry : batch->entries) {
                if (batch->cancelled && entry.state == batch_entry_state::pending) {
                    entry.state = batch_entry_state::terminal;
                    entry.outcome.error_message = batch->stop_reason;
                }
                if (entry.state == batch_entry_state::terminal) ++terminal;
                else if (entry.state != batch_entry_state::pending) {
                    ++active;
                    if (batch->cancelled && entry.handle) cancel.push_back(*entry.handle);
                }
            }
            if (terminal == batch->entries.size()) {
                batch->done = true; batch->finished_at = std::chrono::steady_clock::now();
                batch->cv.notify_all(); return;
            }
            if (!batch->paused && !batch->cancelled && active < batch->options.max_concurrent) {
                for (std::size_t i = 0; i < batch->entries.size(); ++i) {
                    if (batch->entries[i].state == batch_entry_state::pending) {
                        batch->entries[i].state = batch_entry_state::starting; next = i; break;
                    }
                }
            }
        }
        for (auto id : cancel) (void)owner.load()->cancel_transfer(id);
        if (next) {
            // Entry paths/options are immutable. No batch lock is held while
            // starting work, cancelling it, or invoking application callbacks.
            const auto& input = batch->entries[*next];
            auto started = [&]() -> result<transfer_handle> {
                try {
                if (batch->direction == batch_direction::upload) {
                    upload_options options;
                    options.overwrite = batch->options.overwrite;
                    options.compression = batch->options.compression;
                    return owner.load()->upload_file(input.local_path, input.remote_name, options);
                }
                download_options options;
                options.overwrite = batch->options.overwrite;
                options.compression = batch->options.compression;
                return owner.load()->download_file(input.remote_name, input.local_path, options);
                } catch (const std::exception& failure) {
                    return unexpected{error{error_code::internal_error, failure.what()}};
                }
            }();
            bool cancel_started = false;
            {
                std::lock_guard lock(batch->mutex);
                auto& entry = batch->entries[*next];
                if (started) {
                    entry.handle = started.value().get_id();
                    entry.state = batch_entry_state::running;
                    cancel_started = batch->cancelled || closing;
                    if (batch->paused && !cancel_started) (void)owner.load()->pause_transfer(*entry.handle);
                } else {
                    entry.state = batch_entry_state::terminal;
                    entry.outcome.error_message = started.error().message;
                    if (!batch->options.continue_on_error) {
                        batch->cancelled = true; batch->stop_reason = "Skipped after batch error";
                    }
                }
            }
            if (started && cancel_started) (void)owner.load()->cancel_transfer(started.value().get_id());
            continue;
        }
        // Completion events refill slots immediately. The bounded timer only
        // refreshes progress snapshots while active transfers are nonterminal.
        std::unique_lock lock(batch_event_mutex);
        batch_events.wait_for(lock, std::chrono::milliseconds(25),
                              [&] { return batch_epoch.load() != observed || closing; });
    }
}

auto file_transfer_client::upload_files(
    std::span<const upload_entry> files, const batch_options& options) -> result<batch_transfer_handle> {
    if (!is_connected())
        return unexpected{error{error_code::not_initialized, "Client is not connected"}};
    if (files.empty() || options.max_concurrent == 0 || options.max_concurrent > 256)
        return unexpected{error{error_code::invalid_configuration, "Batch requires files and concurrency in [1, 256]"}};
    auto ctx = std::make_shared<batch_context>();
    ctx->direction = batch_direction::upload; ctx->options = options;
    for (const auto& input : files) {
        batch_entry entry;
        entry.local_path = input.local_path;
        entry.remote_name = input.remote_name.empty() ? input.local_path.filename().string() : input.remote_name;
        entry.outcome.filename = entry.remote_name;
        std::error_code ec;
        auto size = std::filesystem::file_size(input.local_path, ec);
        if (!ec) entry.known_size = size;
        ctx->entries.push_back(std::move(entry));
    }
    auto id = impl_->next_batch_id++;
    { std::lock_guard lock(impl_->batch_mutex); impl_->batch_contexts[id] = ctx; }
    impl_->launch([state = impl_.get(), ctx] { state->run_batch(ctx); });
    return batch_transfer_handle{id, this};
}

auto file_transfer_client::download_files(
    std::span<const download_entry> files, const batch_options& options) -> result<batch_transfer_handle> {
    if (!is_connected())
        return unexpected{error{error_code::not_initialized, "Client is not connected"}};
    if (files.empty() || options.max_concurrent == 0 || options.max_concurrent > 256)
        return unexpected{error{error_code::invalid_configuration, "Batch requires files and concurrency in [1, 256]"}};
    auto ctx = std::make_shared<batch_context>();
    ctx->direction = batch_direction::download; ctx->options = options;
    for (const auto& input : files) {
        batch_entry entry; entry.local_path = input.local_path; entry.remote_name = input.remote_name;
        entry.outcome.filename = entry.remote_name; ctx->entries.push_back(std::move(entry));
    }
    auto id = impl_->next_batch_id++;
    { std::lock_guard lock(impl_->batch_mutex); impl_->batch_contexts[id] = ctx; }
    impl_->launch([state = impl_.get(), ctx] { state->run_batch(ctx); });
    return batch_transfer_handle{id, this};
}

auto file_transfer_client::get_batch_progress(uint64_t batch_id) const -> batch_progress {
    auto ctx = impl_->find_batch(batch_id);
    if (!ctx) return {};
    std::lock_guard lock(ctx->mutex); return ctx->progress_locked();
}
auto file_transfer_client::get_batch_total_files(uint64_t id) const -> std::size_t {
    return get_batch_progress(id).total_files;
}
auto file_transfer_client::get_batch_completed_files(uint64_t id) const -> std::size_t {
    return get_batch_progress(id).completed_files;
}
auto file_transfer_client::get_batch_failed_files(uint64_t id) const -> std::size_t {
    return get_batch_progress(id).failed_files;
}
auto file_transfer_client::get_batch_individual_handles(uint64_t id) const -> std::vector<transfer_handle> {
    std::vector<transfer_handle> handles;
    auto ctx = impl_->find_batch(id); if (!ctx) return handles;
    std::lock_guard lock(ctx->mutex);
    for (const auto& entry : ctx->entries)
        if (entry.handle) handles.emplace_back(*entry.handle, const_cast<file_transfer_client*>(this));
    return handles;
}

auto file_transfer_client::pause_batch(uint64_t id) -> result<void> {
    auto ctx = impl_->find_batch(id);
    if (!ctx) return unexpected{error{error_code::transfer_not_found, "Batch not found"}};
    std::vector<uint64_t> handles;
    {
        std::lock_guard lock(ctx->mutex); ctx->paused = true;
        for (const auto& entry : ctx->entries)
            if (entry.state == batch_entry_state::running && entry.handle) handles.push_back(*entry.handle);
    }
    for (auto handle : handles) (void)pause_transfer(handle);
    impl_->notify_batches(); return {};
}

auto file_transfer_client::resume_batch(uint64_t id) -> result<void> {
    auto ctx = impl_->find_batch(id);
    if (!ctx) return unexpected{error{error_code::transfer_not_found, "Batch not found"}};
    std::vector<uint64_t> handles;
    {
        std::lock_guard lock(ctx->mutex); ctx->paused = false;
        for (const auto& entry : ctx->entries)
            if (entry.state == batch_entry_state::running && entry.handle) handles.push_back(*entry.handle);
    }
    for (auto handle : handles) (void)resume_transfer(handle);
    impl_->notify_batches(); return {};
}

auto file_transfer_client::cancel_batch(uint64_t id) -> result<void> {
    auto ctx = impl_->find_batch(id);
    if (!ctx) return unexpected{error{error_code::transfer_not_found, "Batch not found"}};
    std::vector<uint64_t> handles;
    {
        std::lock_guard lock(ctx->mutex); ctx->cancelled = true;
        for (const auto& entry : ctx->entries)
            if (entry.state == batch_entry_state::running) handles.push_back(*entry.handle);
    }
    for (auto handle : handles) (void)cancel_transfer(handle);
    impl_->notify_batches(); return {};
}
auto file_transfer_client::wait_for_batch(uint64_t id) -> result<batch_result> {
    return wait_for_batch(id, std::chrono::milliseconds::max());
}
auto file_transfer_client::wait_for_batch(uint64_t id, std::chrono::milliseconds timeout) -> result<batch_result> {
    auto ctx = impl_->find_batch(id);
    if (!ctx) return unexpected{error{error_code::transfer_not_found, "Batch not found"}};
    std::unique_lock lock(ctx->mutex);
    if (timeout == std::chrono::milliseconds::max()) ctx->cv.wait(lock, [&] { return ctx->done; });
    else if (!ctx->cv.wait_for(lock, timeout, [&] { return ctx->done; }))
        return unexpected{error{error_code::transfer_timeout, "Batch wait timed out"}};
    return ctx->result_locked();
}

// ============================================================================
// batch_transfer_handle implementation
// ============================================================================

batch_transfer_handle::batch_transfer_handle() : id_(0), client_(nullptr) {}

batch_transfer_handle::batch_transfer_handle(
    uint64_t batch_id, file_transfer_client* client)
    : id_(batch_id), client_(client) {}

auto batch_transfer_handle::get_id() const noexcept -> uint64_t {
    return id_;
}

auto batch_transfer_handle::is_valid() const noexcept -> bool {
    return id_ != 0 && client_ != nullptr;
}

auto batch_transfer_handle::get_total_files() const -> std::size_t {
    if (!is_valid()) {
        return 0;
    }
    return client_->get_batch_total_files(id_);
}

auto batch_transfer_handle::get_completed_files() const -> std::size_t {
    if (!is_valid()) {
        return 0;
    }
    return client_->get_batch_completed_files(id_);
}

auto batch_transfer_handle::get_failed_files() const -> std::size_t {
    if (!is_valid()) {
        return 0;
    }
    return client_->get_batch_failed_files(id_);
}

auto batch_transfer_handle::get_individual_handles() const
    -> std::vector<transfer_handle> {
    if (!is_valid()) {
        return {};
    }
    return client_->get_batch_individual_handles(id_);
}

auto batch_transfer_handle::get_batch_progress() const -> batch_progress {
    if (!is_valid()) {
        return batch_progress{};
    }
    return client_->get_batch_progress(id_);
}

auto batch_transfer_handle::pause_all() -> result<void> {
    if (!is_valid()) {
        return unexpected{error{error_code::not_initialized,
                               "Invalid batch handle"}};
    }
    return client_->pause_batch(id_);
}

auto batch_transfer_handle::resume_all() -> result<void> {
    if (!is_valid()) {
        return unexpected{error{error_code::not_initialized,
                               "Invalid batch handle"}};
    }
    return client_->resume_batch(id_);
}

auto batch_transfer_handle::cancel_all() -> result<void> {
    if (!is_valid()) {
        return unexpected{error{error_code::not_initialized,
                               "Invalid batch handle"}};
    }
    return client_->cancel_batch(id_);
}

auto batch_transfer_handle::wait() -> result<batch_result> {
    if (!is_valid()) {
        return unexpected{error{error_code::not_initialized,
                               "Invalid batch handle"}};
    }
    return client_->wait_for_batch(id_);
}

auto batch_transfer_handle::wait_for(std::chrono::milliseconds timeout)
    -> result<batch_result> {
    if (!is_valid()) {
        return unexpected{error{error_code::not_initialized,
                               "Invalid batch handle"}};
    }
    return client_->wait_for_batch(id_, timeout);
}

}  // namespace kcenon::file_transfer
