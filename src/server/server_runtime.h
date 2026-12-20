#pragma once

#include "kcenon/file_transfer/core/checksum.h"
#include "kcenon/file_transfer/core/chunk_assembler.h"
#include "kcenon/file_transfer/core/chunk_config.h"
#include "kcenon/file_transfer/core/compression_engine.h"
#include "kcenon/file_transfer/core/file_commit.h"
#include "kcenon/file_transfer/core/protocol_codec.h"
#include "kcenon/file_transfer/core/transfer_checkpoint.h"
#include "kcenon/file_transfer/encryption/transfer_crypto.h"
#include "kcenon/file_transfer/server/detail/pipeline_admission.h"
#include "kcenon/file_transfer/server/server_pipeline.h"
#include "kcenon/file_transfer/server/server_types.h"
#include "kcenon/file_transfer/server/storage_manager.h"
#include "../core/random_access_file.h"
#include <kcenon/file_transfer/transport/transfer_listener.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <future>
#include <map>
#include <optional>
#include <set>
#include <stop_token>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace kcenon::file_transfer::detail {

inline auto hash_bytes(const std::string& hex) -> std::array<uint8_t, 32> {
    std::array<uint8_t, 32> out{};
    if (hex.size() != 64) throw std::invalid_argument("Invalid SHA-256 hash");
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] = static_cast<uint8_t>(std::stoul(hex.substr(i * 2, 2), nullptr, 16));
    return out;
}
inline auto hash_hex(const std::array<uint8_t, 32>& bytes) -> std::string {
    constexpr char digits[] = "0123456789abcdef";
    std::string out;
    for (auto byte : bytes) { out += digits[byte >> 4]; out += digits[byte & 15]; }
    return out;
}

struct server_callbacks {
    std::function<bool(const upload_request&)> upload;
    std::function<bool(const download_request&)> download;
    std::function<void(const client_info&)> connected;
    std::function<void(const client_info&)> disconnected;
    std::function<void(const transfer_result&)> completed;
    std::function<void(const transfer_progress&)> progress;
};

class runtime_worker_pool {
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> queue_;
    std::vector<std::thread> workers_;
    bool stopped_{true};

public:
    ~runtime_worker_pool() { stop(); }

    void start(std::size_t thread_count) {
        stop();
        {
            std::lock_guard lock(mutex_);
            stopped_ = false;
        }
        workers_.reserve(thread_count);
        for (std::size_t i = 0; i < thread_count; ++i) {
            workers_.emplace_back([this] {
                for (;;) {
                    std::function<void()> fn;
                    {
                        std::unique_lock lock(mutex_);
                        cv_.wait(lock, [&] { return stopped_ || !queue_.empty(); });
                        if (stopped_) break;
                        fn = std::move(queue_.front());
                        queue_.pop_front();
                    }
                    if (fn) fn();
                }
            });
        }
    }

    auto enqueue(std::function<void()> fn) -> bool {
        {
            std::lock_guard lock(mutex_);
            if (stopped_) return false;
            queue_.push_back(std::move(fn));
        }
        cv_.notify_one();
        return true;
    }

    void stop() {
        std::deque<std::function<void()>> discarded;
        std::vector<std::thread> joined;
        {
            std::lock_guard lock(mutex_);
            if (stopped_ && workers_.empty()) return;
            stopped_ = true;
            discarded.swap(queue_);
            joined.swap(workers_);
        }
        cv_.notify_all();
        for (auto& worker : joined) {
            if (worker.joinable()) worker.join();
        }
        discarded.clear();
    }
};

// One ordered control executor owns transfer maps and quota reservations. Disk
// and pipeline work run in parallel workers while receive admission bounds
// inbound buffering and sliding windows bound per-transfer in-flight chunks.
class server_runtime : public std::enable_shared_from_this<server_runtime> {
    using session = accepted_transport;
    struct ready_download_chunk {
        std::vector<uint8_t> frame_bytes;
        uint32_t wire_size{0};
        std::shared_ptr<pipeline_reservation> token;
    };
    struct deferred_upload {
        transfer_id id;
        uint64_t generation{0};
        chunk data;
        uint32_t wire_size{0};
    };
    struct hash_cache_entry {
        uint64_t size{0};
        int64_t mtime_ns{0};
        int64_t ctime_ns{0};
        uint64_t ino{0};
        std::string sha256;
    };
    struct operation {
        transfer_id id;
        uint64_t generation{0};
        session* owner{};
        std::string filename;
        std::filesystem::path path;
        uint64_t size{}, chunks{}, index{}, bytes{}, wire_bytes{}, previous_size{};
        std::string hash;
        wire_compression_mode compression{};
        std::shared_ptr<transfer_crypto> crypto;
        std::optional<transfer_state> checkpoint;
        bool upload{}, overwrite{}, existed{}, paused{}, already_committed{}, owns_path{}, completion_sent{};
        std::set<uint64_t> received;
        std::set<uint64_t> dispatched;
        std::set<uint64_t> acked_chunks;
        std::size_t in_flight_chunks{0};
        std::optional<msg_upload_complete> pending_complete;
        std::shared_ptr<random_access_file> durable_file;
        std::shared_ptr<random_access_file> read_file;
        std::size_t window_size{1};
        uint64_t next_to_read{0};
        uint64_t next_to_send{0};
        uint64_t next_to_ack{0};
        std::size_t unacked_download_bytes{0};
        std::vector<std::size_t> window_wire_bytes;
        std::map<uint64_t, ready_download_chunk> encoded_ready;
    };
    static constexpr std::size_t max_peer_send_bytes = 896 * 1024;
    struct peer { std::weak_ptr<session> connection; client_info info; std::size_t in_flight_download_bytes{0}; };
    struct task { std::function<void()> run; std::size_t bytes; };
    server_config config_;
    std::function<server_callbacks()> callbacks_;
    std::filesystem::path staging_;
    std::unique_ptr<storage_manager> storage_;
    std::unique_ptr<chunk_assembler> assembler_;
    std::unique_ptr<resume_handler> checkpoints_;
    std::map<transfer_id,uint64_t> retained_;
    pipeline_stats pipeline_stats_{};
    std::shared_ptr<pipeline_admission> admission_;
    std::unique_ptr<runtime_worker_pool> pool_;
    std::stop_source pipeline_stop_;
    std::map<session*, peer> peers_;
    std::map<transfer_id, operation> operations_;
    std::unordered_map<std::string, hash_cache_entry> local_hash_cache_;
    std::deque<deferred_upload> stalled_uploads_;
    std::deque<transfer_id> stalled_downloads_;
    std::unordered_set<transfer_id> stalled_download_set_;
    uint64_t next_client_{1}, next_op_generation_{1}, reserved_{};
    mutable std::mutex stats_mutex_;
    server_statistics stats_{};
    storage_stats storage_stats_{};
    mutable std::mutex queue_mutex_;
    std::condition_variable queue_cv_, capacity_cv_;
    std::deque<task> tasks_;
    std::size_t queued_bytes_{}, admitted_frames_{}, peak_bytes_{}, waiting_producers_{}, backpressure_events_{};
    std::size_t connection_reservations_{};
    std::atomic<bool> accepting_work_{false};
    bool stopping_{true};
    std::thread worker_;
    static inline thread_local const server_runtime* current_worker_{};

    template<class T> static auto read(const wire::frame_view& frame) -> T {
        auto value = wire::decode<T>(frame.payload);
        if (!value) throw std::invalid_argument(value.error().message);
        return std::move(value.value());
    }
    template<class T> auto send(session& client, message_type type, const T& value) -> bool {
        auto encoded = wire::encode(type, value);
        return encoded && client.send(std::move(encoded.value())).has_value();
    }
    template<class T> auto signed_send(session& client, message_type type, T value,
        const std::shared_ptr<transfer_crypto>& crypto) -> bool {
        if (crypto) { auto signed_value = crypto->sign(type, value); if (!signed_value) return false; }
        return send(client, type, value);
    }
    struct crypto_negotiation { std::shared_ptr<transfer_crypto> cipher; transfer_crypto::salt server_salt{}; };
    template<class T> auto negotiate_crypto(const T& request, bool upload) -> result<crypto_negotiation> {
        if (request.encryption == wire_encryption_algorithm::none) {
            if (config_.require_encryption) return unexpected{error{error_code::invalid_configuration, "Server requires encrypted transfers"}};
            return crypto_negotiation{};
        }
        if (!config_.enable_encryption || request.encryption != wire_encryption_algorithm::aes_256_gcm)
            return unexpected{error{error_code::invalid_configuration, "Requested encryption is unavailable"}};
        auto id = transfer_id{request.transfer_id};
        auto initial = transfer_crypto::create(config_.encryption_key, config_.encryption_password, id, request.encryption_salt, upload);
        if (!initial) return unexpected{initial.error()};
        auto verified = initial.value()->verify(upload ? message_type::upload_request : message_type::download_request, request);
        if (!verified) return unexpected{verified.error()};
        auto salt = transfer_crypto::random_salt(); if (!salt) return unexpected{salt.error()};
        auto accepted = transfer_crypto::create(config_.encryption_key, config_.encryption_password, id,
            request.encryption_salt, upload, &salt.value());
        if (!accepted) return unexpected{accepted.error()};
        return crypto_negotiation{std::move(accepted.value()), salt.value()};
    }
    void reject(session& client, message_type request, const transfer_id& id, const error& err) {
        if (request == message_type::upload_request)
            send(client, message_type::upload_reject, msg_upload_reject{id.bytes, static_cast<int32_t>(err.code), err.message});
        else if (request == message_type::download_request)
            send(client, message_type::download_reject, msg_download_reject{id.bytes, static_cast<int32_t>(err.code), err.message});
        else
            send(client, message_type::error, msg_error{static_cast<int32_t>(err.code), err.message, id.bytes});
    }
    auto valid_filename(const std::string& name) const -> bool {
        // The public file service is flat: no directory or platform-specific
        // path syntax, hidden staging names, or symlink targets are accepted.
        if (name.empty() || name == "." || name == ".." || name.size() > 255 ||
            name.find_first_of("/\\:") != std::string::npos ||
            std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c == 127; })) return false;
        if (config_.storage != storage_mode::cloud_only) {
            std::error_code ec;
            auto status = std::filesystem::symlink_status(config_.storage_directory / name, ec);
            if (!ec && (std::filesystem::is_symlink(status) || std::filesystem::is_directory(status))) return false;
        }
        return true;
    }
    auto snapshot_callbacks() const -> server_callbacks { return callbacks_(); }
    void report_progress(const operation& op) {
        auto cb = snapshot_callbacks().progress;
        if (cb) {
            try { cb({op.filename, op.bytes, op.size, op.size ? 100.0 * op.bytes / op.size : 100.0}); }
            catch (...) { /* observer exceptions do not change transfer state */ }
        }
    }
    static auto probe_file_identity(const std::filesystem::path& path) -> std::optional<hash_cache_entry> {
        hash_cache_entry entry;
#ifndef _WIN32
        struct stat st{};
        if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
            return std::nullopt;
        }
        entry.size = static_cast<uint64_t>(st.st_size);
        entry.ino = static_cast<uint64_t>(st.st_ino);
#if defined(__APPLE__)
        entry.mtime_ns = static_cast<int64_t>(st.st_mtimespec.tv_sec) * 1000000000LL +
                         static_cast<int64_t>(st.st_mtimespec.tv_nsec);
        entry.ctime_ns = static_cast<int64_t>(st.st_ctimespec.tv_sec) * 1000000000LL +
                         static_cast<int64_t>(st.st_ctimespec.tv_nsec);
#else
        entry.mtime_ns = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL +
                         static_cast<int64_t>(st.st_mtim.tv_nsec);
        entry.ctime_ns = static_cast<int64_t>(st.st_ctim.tv_sec) * 1000000000LL +
                         static_cast<int64_t>(st.st_ctim.tv_nsec);
#endif
#else
        std::error_code ec;
        if (!std::filesystem::is_regular_file(path, ec) || ec) {
            return std::nullopt;
        }
        entry.size = std::filesystem::file_size(path, ec);
        if (ec) return std::nullopt;
        auto lw = std::filesystem::last_write_time(path, ec);
        if (ec) return std::nullopt;
        entry.mtime_ns = static_cast<int64_t>(lw.time_since_epoch().count());
#endif
        return entry;
    }

    auto get_or_compute_local_sha256(const std::string& key, const std::filesystem::path& path)
        -> result<std::string> {
        auto id = probe_file_identity(path);
        if (id) {
            auto it = local_hash_cache_.find(key);
            if (it != local_hash_cache_.end() &&
                it->second.size == id->size &&
                it->second.mtime_ns == id->mtime_ns &&
                it->second.ctime_ns == id->ctime_ns &&
                it->second.ino == id->ino &&
                !it->second.sha256.empty()) {
                return it->second.sha256;
            }
        }
        auto hashed = checksum::sha256_file(path);
        if (!hashed) return unexpected{hashed.error()};
        if (id) {
            id->sha256 = hashed.value();
            local_hash_cache_.insert_or_assign(key, *id);
        }
        return hashed.value();
    }

    void cache_local_sha256(const std::string& key, const std::filesystem::path& path, const std::string& sha256) {
        auto id = probe_file_identity(path);
        if (id) {
            id->sha256 = sha256;
            local_hash_cache_.insert_or_assign(key, std::move(*id));
        } else {
            local_hash_cache_.erase(key);
        }
    }

    void finish(transfer_id id, bool success, std::string message = {}, bool preserve = false) {
        auto it = operations_.find(id);
        if (it == operations_.end()) return;
        auto op = std::move(it->second);
        operations_.erase(it);
        stalled_download_set_.erase(id);
        if (!op.upload && op.unacked_download_bytes > 0) {
            if (auto peer_it = peers_.find(op.owner); peer_it != peers_.end()) {
                peer_it->second.in_flight_download_bytes -= std::min(
                    peer_it->second.in_flight_download_bytes, op.unacked_download_bytes);
            }
            op.unacked_download_bytes = 0;
        }
        preserve = preserve && op.checkpoint.has_value() && !success;
        if (op.read_file) {
            op.read_file.reset();
        }
        if (op.durable_file) {
            op.durable_file->close();
            op.durable_file.reset();
        }
        if (op.upload) {
            if(!preserve) { if(!op.already_committed) reserved_ -= op.size; retained_.erase(id); }
            assembler_->cancel_session(id);
        }
        std::error_code ec;
        if (op.upload) {
            if (!preserve) std::filesystem::remove(op.path, ec);
        } else if (op.owns_path && !op.in_flight_chunks) {
            std::filesystem::remove(op.path, ec);
        }
        if(op.checkpoint && !preserve) (void)checkpoints_->delete_state(id);
        {
            std::lock_guard lock(stats_mutex_);
            --stats_.active_transfers;
            if (op.upload) --stats_.active_uploads; else --stats_.active_downloads;
            if (success && !op.already_committed) {
                if (op.upload) {
                    ++stats_.total_files_uploaded;
                    stats_.total_bytes_received += op.size;
                    storage_stats_.used_size = storage_stats_.used_size - op.previous_size + op.size;
                    if (!op.existed) ++storage_stats_.file_count;
                    storage_stats_.available_size = config_.storage_quota ?
                        config_.storage_quota - std::min(config_.storage_quota, storage_stats_.used_size) : UINT64_MAX;
                } else {
                    ++stats_.total_files_downloaded;
                    stats_.total_bytes_sent += op.size;
                }
            }
        }
        auto cb = snapshot_callbacks().completed;
        if (cb) {
            try { cb({success, op.filename, op.bytes, std::move(message)}); }
            catch (...) { /* the terminal outcome is already committed */ }
        }
    }
    void remove_peer(session* client) {
        auto it = peers_.find(client);
        if (it == peers_.end()) return;
        auto info = it->second.info;
        peers_.erase(it);
        { std::lock_guard lock(queue_mutex_); --connection_reservations_; }
        std::vector<transfer_id> ids;
        for (const auto& [id, op] : operations_) if (op.owner == client) ids.push_back(id);
        for (auto id : ids) finish(id, false, "Client disconnected", true);
        { std::lock_guard lock(stats_mutex_); stats_.active_connections = peers_.size(); }
        auto cb = snapshot_callbacks().disconnected;
        if (cb) cb(info);
    }

    auto resolve_peer_session(session* owner) const -> std::shared_ptr<session> {
        auto it = peers_.find(owner);
        if (it == peers_.end()) return nullptr;
        return it->second.connection.lock();
    }

    void enqueue_stalled_download(const transfer_id& id) {
        if (stalled_download_set_.insert(id).second) {
            stalled_downloads_.push_back(id);
        }
    }

    void dispatch_upload_chunk(operation& op, chunk data, uint32_t wire_size,
                               std::shared_ptr<pipeline_reservation> token) {
        if (!accepting_work_.load(std::memory_order_acquire) || !pool_) {
            return;
        }
        auto weak = weak_from_this();
        const transfer_id id = op.id;
        const uint64_t generation = op.generation;
        const auto compression = op.compression;
        auto crypto = op.crypto;
        auto* assembler_ptr = assembler_.get();
        auto durable_file = op.durable_file;
        const bool is_resumable = op.checkpoint.has_value();

        const bool scheduled = pool_->enqueue(
            [weak, id, generation, compression, crypto = std::move(crypto),
             assembler_ptr, durable_file = std::move(durable_file),
             is_resumable, data = std::move(data), wire_size,
             token = std::move(token)]() mutable {
                auto self = weak.lock();
                if (!self || !self->accepting_work_.load(std::memory_order_acquire)) {
                    token.reset();
                    return;
                }

                const uint64_t chunk_index = data.header.chunk_index;
                const uint32_t original_size = data.header.original_size;
                error failure;
                std::string resumable_chunk_hash;

                if (crypto) {
                    auto decrypted = crypto->open(data);
                    if (!decrypted) failure = decrypted.error();
                }
                if (!failure && data.is_compressed()) {
                    if (compression == wire_compression_mode::none) {
                        failure = error{error_code::invalid_configuration, "Unnegotiated chunk compression"};
                    } else {
                        thread_local compression_engine tl_decompressor(compression_level::fast);
                        auto decoded = tl_decompressor.decompress(
                            std::span<const std::byte>(data.data), data.header.original_size);
                        if (!decoded) {
                            failure = decoded.error();
                        } else {
                            data.data = std::move(decoded.value());
                            data.header.flags &= ~chunk_flags::compressed;
                            data.header.compressed_size = static_cast<uint32_t>(data.data.size());
                        }
                    }
                }
                if (!failure && !checksum::verify_crc32(std::span<const std::byte>(data.data), data.header.checksum)) {
                    failure = error{error_code::chunk_checksum_error, "CRC32 verification failed"};
                }
                if (!failure) {
                    if (is_resumable) {
                        if (!durable_file || !durable_file->is_open()) {
                            failure = error{error_code::file_write_error, "Cannot write durable upload chunk"};
                        } else {
                            auto wrote = durable_file->pwrite_exact(
                                data.header.chunk_offset, std::span<const std::byte>(data.data));
                            if (!wrote) {
                                failure = error{error_code::file_write_error, "Cannot write durable upload chunk"};
                            } else {
                                auto flushed = durable_file->sync();
                                if (!flushed) {
                                    failure = flushed.error();
                                } else {
                                    resumable_chunk_hash = checksum::sha256(std::span<const std::byte>(data.data));
                                }
                            }
                        }
                    } else {
                        auto assembled = assembler_ptr->process_verified_chunk(data);
                        if (!assembled) failure = assembled.error();
                    }
                }

                data.data = {};
                token.reset();

                (void)self->post([self, id, generation, chunk_index, original_size, wire_size,
                                  failure = std::move(failure),
                                  resumable_chunk_hash = std::move(resumable_chunk_hash)]() mutable {
                    self->complete_upload_chunk(id, generation, chunk_index, original_size, wire_size,
                                                failure, resumable_chunk_hash);
                });
            });

        if (!scheduled) {
            throw std::invalid_argument("Failed to schedule upload chunk worker");
        }
    }

    void complete_upload_chunk(const transfer_id& id, uint64_t generation, uint64_t chunk_index,
                               uint32_t original_size, uint32_t wire_size,
                               const error& failure, const std::string& resumable_chunk_hash) {
        auto it = operations_.find(id);
        if (it == operations_.end() || it->second.generation != generation) {
            pump_stalled();
            return;
        }
        auto& op = it->second;
        if (op.in_flight_chunks > 0) {
            --op.in_flight_chunks;
        }
        auto client = resolve_peer_session(op.owner);
        if (failure) {
            if (client) {
                reject(*client, message_type::chunk_data, id, failure);
            }
            finish(id, false, failure.message);
            pump_stalled();
            return;
        }

        try {
            if (!op.received.contains(chunk_index)) {
                if (op.checkpoint) {
                    auto checkpoint = *op.checkpoint;
                    mark_prefix(checkpoint, chunk_index + 1);
                    auto text = std::string(checkpoint.prefix_hash) + resumable_chunk_hash;
                    checkpoint.prefix_hash = checksum::sha256(
                        std::as_bytes(std::span{text.data(), text.size()}));
                    auto saved = checkpoints_->save_state(checkpoint);
                    if (!saved) {
                        throw std::invalid_argument(saved.error().message);
                    }
                    op.checkpoint = std::move(checkpoint);
                }
                op.received.insert(chunk_index);
                op.bytes += original_size;
                op.wire_bytes += wire_size;
                report_progress(op);
            }
            if (!client || !signed_send(*client, message_type::chunk_ack, msg_chunk_ack{id.bytes, chunk_index}, op.crypto)) {
                finish(id, false, "Failed to acknowledge uploaded chunk");
                pump_stalled();
                return;
            }
            if (op.in_flight_chunks == 0 && op.pending_complete.has_value()) {
                auto complete = std::move(*op.pending_complete);
                op.pending_complete.reset();
                finalize_upload(*client, op, complete);
            }
        } catch (const std::exception& e) {
            if (client) {
                reject(*client, message_type::chunk_data, id, error{error_code::invalid_configuration, e.what()});
            }
            finish(id, false, e.what());
        }
        pump_stalled();
    }

    void dispatch_download_chunk(operation& op, uint64_t chunk_index, uint64_t offset, uint32_t original_size,
                                 std::shared_ptr<pipeline_reservation> token) {
        if (!accepting_work_.load(std::memory_order_acquire) || !pool_) {
            return;
        }
        auto weak = weak_from_this();
        const transfer_id id = op.id;
        const uint64_t generation = op.generation;
        const uint64_t total_chunks = op.chunks;
        const auto compression = op.compression;
        auto crypto = op.crypto;
        auto read_file = op.read_file;

        const bool scheduled = pool_->enqueue(
            [weak, id, generation, chunk_index, offset, original_size, total_chunks,
             compression, crypto = std::move(crypto), read_file = std::move(read_file),
             token = std::move(token)]() mutable {
                auto self = weak.lock();
                if (!self || !self->accepting_work_.load(std::memory_order_acquire)) {
                    token.reset();
                    return;
                }

                error failure;
                std::vector<uint8_t> frame_bytes;
                uint32_t wire_size = 0;

                if (!read_file || !read_file->is_open()) {
                    failure = error{error_code::file_read_error, "Failed to read requested chunk"};
                } else {
                    thread_local chunk tl_chunk;
                    tl_chunk.header = chunk_header{};
                    auto& h = tl_chunk.header;
                    h.id = id;
                    h.chunk_index = chunk_index;
                    h.chunk_offset = offset;
                    h.original_size = original_size;
                    if (tl_chunk.data.capacity() < original_size) {
                        tl_chunk.data.reserve(original_size);
                    }
                    tl_chunk.data.resize(original_size);
                    auto read_res = read_file->pread_exact(offset, tl_chunk.data);
                    if (!read_res) {
                        failure = error{error_code::file_read_error, "Failed to read requested chunk"};
                    } else {
                        h.checksum = checksum::crc32(tl_chunk.data);
                        if (chunk_index == 0) h.flags |= chunk_flags::first_chunk;
                        if (chunk_index + 1 == total_chunks) h.flags |= chunk_flags::last_chunk;
                        if (compression != wire_compression_mode::none) {
                            thread_local compression_engine tl_compressor(compression_level::fast);
                            if (compression == wire_compression_mode::adaptive &&
                                !tl_compressor.is_compressible(tl_chunk.data)) {
                                tl_compressor.record_skipped(tl_chunk.data.size());
                            } else {
                                auto compressed = tl_compressor.compress(tl_chunk.data);
                                if (compressed && compressed.value().size() < tl_chunk.data.size()) {
                                    tl_chunk.data.assign(compressed.value().begin(), compressed.value().end());
                                    h.flags |= chunk_flags::compressed;
                                }
                            }
                        }
                        h.compressed_size = static_cast<uint32_t>(tl_chunk.data.size());
                        if (crypto) {
                            auto encrypted = crypto->seal(tl_chunk);
                            if (!encrypted) failure = encrypted.error();
                        }
                        if (!failure) {
                            wire_size = static_cast<uint32_t>(tl_chunk.data.size());
                            auto encoded = wire::encode(message_type::chunk_data, tl_chunk);
                            if (!encoded) failure = encoded.error();
                            else frame_bytes = std::move(encoded.value());
                        }
                    }
                }

                if (failure) {
                    token.reset();
                }

                (void)self->post([self, id, generation, chunk_index, wire_size,
                                  failure = std::move(failure),
                                  frame_bytes = std::move(frame_bytes),
                                  token = std::move(token)]() mutable {
                    self->complete_download_chunk(id, generation, chunk_index, wire_size,
                                                  failure, std::move(frame_bytes), std::move(token));
                });
            });

        if (!scheduled) {
            throw std::invalid_argument("Failed to schedule download chunk worker");
        }
    }

    void flush_ready_download_chunks(session& client, operation& op) {
        while (!op.paused) {
            auto ready_it = op.encoded_ready.find(op.next_to_send);
            if (ready_it == op.encoded_ready.end()) break;
            auto ready = std::move(ready_it->second);
            op.encoded_ready.erase(ready_it);
            if (!client.send(std::move(ready.frame_bytes)).has_value()) {
                throw std::invalid_argument("Failed to send download chunk");
            }
            op.wire_bytes += ready.wire_size;
            ++op.next_to_send;
        }
        if (!op.paused && op.next_to_send == op.chunks &&
            !op.completion_sent && op.in_flight_chunks == 0) {
            op.completion_sent = true;
            if (!signed_send(client, message_type::download_complete,
                             msg_download_complete{op.id.bytes, op.chunks, op.size, op.wire_bytes},
                             op.crypto)) {
                throw std::invalid_argument("Failed to send download completion");
            }
        }
    }

    void pump_download(session& client, operation& op) {
        if (op.paused || !accepting_work_.load(std::memory_order_acquire)) return;
        flush_ready_download_chunks(client, op);
        auto peer_it = peers_.find(op.owner);
        while (!op.paused && op.next_to_read < op.chunks &&
               (op.next_to_read - op.next_to_ack) < op.window_size) {
            const uint64_t idx = op.next_to_read;
            const uint64_t offset = idx * config_.chunk_size;
            const uint32_t orig_size = static_cast<uint32_t>(
                std::min<uint64_t>(config_.chunk_size, op.size - offset));
            const std::size_t est_wire = static_cast<std::size_t>(orig_size) + 128;
            if (peer_it != peers_.end() &&
                peer_it->second.in_flight_download_bytes > 0 &&
                peer_it->second.in_flight_download_bytes + est_wire > max_peer_send_bytes) {
                enqueue_stalled_download(op.id);
                break;
            }
            const std::size_t budget = 2 * static_cast<std::size_t>(orig_size) + 4096;
            auto admitted = admission_->reserve(
                op.id, budget, std::chrono::milliseconds::zero(), pipeline_stop_.get_token());
            if (!admitted) {
                if (admitted.error().code == error_code::transfer_timeout) {
                    enqueue_stalled_download(op.id);
                    break;
                }
                return;
            }
            if (peer_it != peers_.end()) {
                peer_it->second.in_flight_download_bytes += est_wire;
            }
            op.unacked_download_bytes += est_wire;
            op.window_wire_bytes[idx % op.window_size] = est_wire;
            ++op.next_to_read;
            ++op.in_flight_chunks;
            dispatch_download_chunk(op, idx, offset, orig_size, std::move(admitted.value()));
        }
    }

    void complete_download_chunk(const transfer_id& id, uint64_t generation, uint64_t chunk_index,
                                 uint32_t wire_size, const error& failure,
                                 std::vector<uint8_t> frame_bytes,
                                 std::shared_ptr<pipeline_reservation> token) {
        auto it = operations_.find(id);
        if (it == operations_.end() || it->second.generation != generation) {
            token.reset();
            pump_stalled();
            return;
        }
        auto& op = it->second;
        if (op.in_flight_chunks > 0) {
            --op.in_flight_chunks;
        }
        const std::size_t slot = chunk_index % op.window_size;
        const std::size_t prev_reserved = op.window_wire_bytes[slot];
        const std::size_t actual_bytes = failure ? 0 : frame_bytes.size();
        op.window_wire_bytes[slot] = actual_bytes;
        op.unacked_download_bytes -= std::min(op.unacked_download_bytes, prev_reserved);
        op.unacked_download_bytes += actual_bytes;
        if (auto peer_it = peers_.find(op.owner); peer_it != peers_.end()) {
            peer_it->second.in_flight_download_bytes -=
                std::min(peer_it->second.in_flight_download_bytes, prev_reserved);
            peer_it->second.in_flight_download_bytes += actual_bytes;
        }
        auto client = resolve_peer_session(op.owner);
        if (failure || !client) {
            token.reset();
            if (client && failure) {
                reject(*client, message_type::download_request, id, failure);
            }
            finish(id, false, failure ? failure.message : "Client disconnected");
            pump_stalled();
            return;
        }
        try {
            op.encoded_ready.emplace(chunk_index,
                ready_download_chunk{std::move(frame_bytes), wire_size, std::move(token)});
            flush_ready_download_chunks(*client, op);
            pump_download(*client, op);
        } catch (const std::exception& e) {
            reject(*client, message_type::download_request, id, error{error_code::invalid_configuration, e.what()});
            finish(id, false, e.what());
        }
        pump_stalled();
    }

    void pump_stalled() {
        if (!accepting_work_.load(std::memory_order_acquire) || !admission_) return;
        while (!stalled_uploads_.empty()) {
            auto& front = stalled_uploads_.front();
            auto op_it = operations_.find(front.id);
            if (op_it == operations_.end() || op_it->second.generation != front.generation) {
                stalled_uploads_.pop_front();
                continue;
            }
            auto& op = op_it->second;
            const std::size_t budget =
                2 * std::max<std::size_t>(front.data.data.size(), front.data.header.original_size) + 4096;
            auto admitted = admission_->reserve(
                op.id, budget, std::chrono::milliseconds::zero(), pipeline_stop_.get_token());
            if (!admitted) break;
            auto pending = std::move(front);
            stalled_uploads_.pop_front();
            try {
                dispatch_upload_chunk(op, std::move(pending.data), pending.wire_size,
                                      std::move(admitted.value()));
            } catch (const std::exception& e) {
                if (auto client = resolve_peer_session(op.owner)) {
                    reject(*client, message_type::chunk_data, op.id,
                           error{error_code::invalid_configuration, e.what()});
                }
                finish(op.id, false, e.what());
            }
        }
        std::size_t attempts = stalled_downloads_.size();
        while (attempts-- > 0 && !stalled_downloads_.empty()) {
            auto id = stalled_downloads_.front();
            stalled_downloads_.pop_front();
            stalled_download_set_.erase(id);
            auto op_it = operations_.find(id);
            if (op_it == operations_.end()) continue;
            auto client = resolve_peer_session(op_it->second.owner);
            if (!client) continue;
            try {
                pump_download(*client, op_it->second);
            } catch (const std::exception& e) {
                reject(*client, message_type::download_request, id,
                       error{error_code::invalid_configuration, e.what()});
                finish(id, false, e.what());
            }
        }
    }
    void begin_upload(session& client, const msg_upload_request& request) {
        transfer_id id{request.transfer_id};
        auto fail = [&](error_code code, std::string message) {
            reject(client, message_type::upload_request, id, error{code, std::move(message)});
        };
        if (id.is_null() || operations_.contains(id)) return fail(error_code::invalid_configuration, "Invalid or duplicate transfer ID");
        if (!valid_filename(request.filename)) return fail(error_code::invalid_file_path, "Invalid filename");
        auto negotiated = negotiate_crypto(request, true);
        if (!negotiated) return fail(negotiated.error().code, negotiated.error().message);
        if(request.resumable>1 || request.resuming>1 || (request.resuming && !request.resumable) ||
           (request.resumable && !checkpoints_) || (!request.resumable && request.resume_from))
            return fail(error_code::invalid_configuration,"Durable resume is not available or invalid");
        std::optional<transfer_state> checkpoint;
        uint64_t resume_index=0;
        bool already_committed=false;
        if(request.resuming) {
            auto loaded=load_checkpoint(*checkpoints_,id);
            if(!loaded && loaded.error().code==error_code::file_not_found) {
                auto stored=storage_->get_metadata(request.filename);
                if(stored && stored.value().size==request.file_size && stored.value().content_hash==hash_hex(request.sha256_hash)) {
                    checkpoint=new_checkpoint(id,request.filename,request.file_size,config_.chunk_size,hash_hex(request.sha256_hash),
                        true,static_cast<uint8_t>(request.compression),request.encryption!=wire_encryption_algorithm::none,
                        has_option(request.options,transfer_options::overwrite_existing));
                    mark_prefix(*checkpoint,checkpoint->total_chunks); already_committed=true;
                }
            }
            if(!loaded && !already_committed) return fail(loaded.error().code,loaded.error().message);
            if(loaded) checkpoint=loaded.value();
            auto prefix=checkpoint_prefix(*checkpoint);
            if(!prefix || !checkpoint->upload || checkpoint->filename!=request.filename ||
               checkpoint->total_size!=request.file_size || checkpoint->sha256!=hash_hex(request.sha256_hash) ||
               checkpoint->chunk_size!=config_.chunk_size || checkpoint->chunk_size!=request.resume_chunk_size ||
               checkpoint->compression!=static_cast<uint8_t>(request.compression) ||
               checkpoint->encrypted!=(request.encryption!=wire_encryption_algorithm::none) ||
               checkpoint->overwrite!=has_option(request.options,transfer_options::overwrite_existing) ||
               request.resume_from>prefix.value())
                return fail(error_code::invalid_configuration,"Upload checkpoint identity or prefix mismatch");
            if(!already_committed) {
                auto valid=validate_partial(config_.checkpoint_directory/(id.to_string()+".part"),*checkpoint);
                if(!valid) return fail(valid.error().code,valid.error().message);
            }
            resume_index=prefix.value();
        } else if(request.resumable && checkpoints_->has_state(id))
            return fail(error_code::already_initialized,"Checkpoint already exists; explicitly request resume");
        if (static_cast<uint8_t>(request.compression) > 2)
            return fail(error_code::invalid_configuration, "Invalid compression mode");
        if (config_.max_file_size && request.file_size > config_.max_file_size)
            return fail(error_code::file_too_large, "File exceeds configured maximum");
        auto usage = storage_statistics();
        const auto previously_reserved=retained_.contains(id) ? retained_.at(id) : 0;
        const auto other_reserved=reserved_-previously_reserved;
        if (!already_committed && (request.file_size > UINT64_MAX - other_reserved ||
            (config_.storage_quota && (usage.used_size > config_.storage_quota ||
             other_reserved > config_.storage_quota - usage.used_size ||
             request.file_size > config_.storage_quota - usage.used_size - other_reserved))))
            return fail(error_code::quota_exceeded, "Storage quota is reserved or exhausted");
        for (const auto& [_, active] : operations_)
            if (active.upload && active.filename == request.filename)
                return fail(error_code::file_already_exists, "An upload already owns this filename");
        auto exists = storage_->exists(request.filename);
        if (!exists) return fail(exists.error().code, exists.error().message);
        bool overwrite = has_option(request.options, transfer_options::overwrite_existing);
        if (exists.value() && !overwrite && !already_committed) return fail(error_code::file_already_exists, "File already exists");
        uint64_t previous_size = 0;
        if (exists.value()) {
            std::error_code local_ec;
            auto local_path = config_.storage_directory / request.filename;
            if (config_.storage != storage_mode::cloud_only &&
                std::filesystem::exists(local_path, local_ec) && !local_ec) {
                previous_size = std::filesystem::file_size(local_path, local_ec);
                if (local_ec) return fail(error_code::file_read_error, local_ec.message());
            } else {
                auto metadata = storage_->get_metadata(request.filename);
                if (!metadata) return fail(metadata.error().code, metadata.error().message);
                previous_size = metadata.value().size;
            }
        }
        auto chunks = request.file_size / config_.chunk_size + (request.file_size % config_.chunk_size != 0);
        auto cb = snapshot_callbacks().upload;
        if (cb && !cb({request.filename, request.file_size, chunks, hash_hex(request.sha256_hash), peers_.at(&client).info.id}))
            return fail(error_code::file_access_denied, "Upload rejected by application");
        if(request.resumable && !checkpoint) {
            checkpoint=new_checkpoint(id,request.filename,request.file_size,config_.chunk_size,hash_hex(request.sha256_hash),
                true,static_cast<uint8_t>(request.compression),request.encryption!=wire_encryption_algorithm::none,overwrite);
            auto allocated=allocate_partial(config_.checkpoint_directory/(id.to_string()+".part"),request.file_size);
            if(!allocated) return fail(allocated.error().code,allocated.error().message);
            auto saved=checkpoints_->save_state(*checkpoint);
            if(!saved) {
                std::error_code ec; std::filesystem::remove(config_.checkpoint_directory/(id.to_string()+".part"),ec);
                return fail(saved.error().code,saved.error().message);
            }
        }
        if(!request.resumable) {
            auto started=assembler_->start_session(id,id.to_string(),request.file_size,chunks);
            if(!started) return fail(started.error().code,started.error().message);
        }
        operation op;
        op.id = id; op.generation = next_op_generation_++;
        op.owner = &client; op.filename = request.filename;
        op.path = staging_ / id.to_string(); op.size = request.file_size; op.chunks = chunks;
        op.hash = hash_hex(request.sha256_hash); op.upload = true; op.overwrite = overwrite;
        op.existed = exists.value(); op.previous_size = previous_size; op.compression = request.compression;
        op.crypto = negotiated.value().cipher; op.checkpoint=std::move(checkpoint);
        if(op.checkpoint) {
            op.path=config_.checkpoint_directory/(id.to_string()+".part");
            op.bytes=op.checkpoint->transferred_bytes;
            for(uint64_t i=0;i<resume_index;++i) {
                op.received.insert(i);
                op.dispatched.insert(i);
            }
            if (!already_committed) {
                auto opened = random_access_file::open_read_write(op.path, false);
                if (!opened) return fail(opened.error().code, opened.error().message);
                op.durable_file = std::move(opened.value());
                retained_[id]=op.size;
            }
        }
        op.already_committed=already_committed;
        operations_.emplace(id, std::move(op));
        if(!already_committed) reserved_ += request.file_size-previously_reserved;
        { std::lock_guard lock(stats_mutex_); ++stats_.active_transfers; ++stats_.active_uploads; }
        msg_upload_accept accepted{id.bytes, request.compression, request.encryption, static_cast<uint32_t>(config_.chunk_size), std::min<uint64_t>(request.file_size,resume_index*config_.chunk_size)};
        accepted.resumable=request.resumable;
        accepted.encryption_salt = negotiated.value().server_salt;
        if (!signed_send(client, message_type::upload_accept, accepted, negotiated.value().cipher))
            finish(id, false, "Failed to send upload acceptance");
    }
    auto owned(session& client, const transfer_id& id) -> operation& {
        auto it = operations_.find(id);
        if (it == operations_.end() || it->second.owner != &client)
            throw std::invalid_argument("Unknown transfer for this session");
        return it->second;
    }
    void receive_chunk(session& client, chunk data) {
        auto& op = owned(client, data.header.id);
        const auto& h = data.header;
        if (!op.upload || op.paused || op.pending_complete.has_value() || h.chunk_index >= op.chunks ||
            h.chunk_offset != h.chunk_index * config_.chunk_size ||
            h.original_size != std::min<uint64_t>(config_.chunk_size, op.size - h.chunk_offset) ||
            h.original_size > chunk_config::max_chunk_size || h.compressed_size > chunk_config::max_chunk_size + 65536 ||
            is_encrypted(h.flags) != static_cast<bool>(op.crypto) || (data.is_compressed() && op.compression == wire_compression_mode::none))
            throw std::invalid_argument("Chunk does not match accepted transfer metadata");
        if (op.dispatched.contains(h.chunk_index)) {
            if (op.received.contains(h.chunk_index)) {
                if (!signed_send(client, message_type::chunk_ack, msg_chunk_ack{op.id.bytes, h.chunk_index}, op.crypto))
                    finish(op.id, false, "Failed to acknowledge uploaded chunk");
            }
            return;
        }
        if (op.checkpoint && h.chunk_index != op.dispatched.size())
            throw std::invalid_argument("Resumable uploads require ordered chunks");
        op.dispatched.insert(h.chunk_index);
        ++op.in_flight_chunks;
        const auto wire_size = h.compressed_size;
        const std::size_t budget =
            2 * std::max<std::size_t>(data.data.size(), h.original_size) + 4096;
        auto admitted = admission_->reserve(
            op.id, budget, std::chrono::milliseconds::zero(), pipeline_stop_.get_token());
        if (!admitted) {
            if (admitted.error().code == error_code::transfer_timeout) {
                stalled_uploads_.push_back(deferred_upload{op.id, op.generation, std::move(data), wire_size});
                return;
            }
            throw std::invalid_argument(admitted.error().message);
        }
        dispatch_upload_chunk(op, std::move(data), wire_size, std::move(admitted.value()));
    }
    void finalize_upload(session& client, operation& op, const msg_upload_complete& complete) {
        const transfer_id id = op.id;
        if (!op.upload || complete.total_chunks != op.chunks || complete.bytes_sent != op.size ||
            op.bytes != op.size || op.received.size() != op.chunks || complete.bytes_on_wire != op.wire_bytes)
            throw std::invalid_argument("Upload is incomplete");
        if(op.already_committed) {
            auto filename=op.filename; auto crypto=op.crypto;
            finish(id,true);
            signed_send(client,message_type::upload_ack,msg_upload_ack{id.bytes,1,filename},crypto); return;
        }
        if (op.durable_file) {
            op.durable_file->close();
            op.durable_file.reset();
        }
        result<std::filesystem::path> assembled=op.path;
        if(op.checkpoint) {
            if(!checksum::verify_sha256(op.path,op.hash)) throw std::invalid_argument("Resumed upload SHA-256 mismatch");
        } else assembled=assembler_->finalize(id,op.hash);
        if(!assembled) throw std::invalid_argument(assembled.error().message);
        if (config_.storage == storage_mode::cloud_only) {
            store_options options;
            options.overwrite = op.overwrite; options.content_hash = op.hash;
            auto stored = storage_->store_file(op.filename, assembled.value(), options);
            if (!stored) {
                throw std::invalid_argument(stored.error().message);
            }
            if (stored.value().bytes_stored != op.size) throw std::invalid_argument("Backend did not store the complete file");
        } else {
            local_hash_cache_.erase(op.filename);
            auto target_path = config_.storage_directory / op.filename;
            auto committed = commit_file(assembled.value(), target_path, op.overwrite);
            if (!committed) {
                throw std::invalid_argument(committed.error().message);
            }
            cache_local_sha256(op.filename, target_path, op.hash);
            if (config_.storage == storage_mode::hybrid &&
                config_.cloud_config && config_.cloud_config->replicate_writes &&
                storage_->secondary_backend()) {
                store_options options;
                options.overwrite = op.overwrite; options.content_hash = op.hash;
                auto replicated = storage_->secondary_backend()->store_file(op.filename, target_path, options);
                if (!replicated) {
                    auto actual = list_all();
                    if (actual) {
                        std::lock_guard lock(stats_mutex_);
                        storage_stats_.used_size = 0; storage_stats_.file_count = actual.value().size();
                        for (const auto& object : actual.value()) storage_stats_.used_size += object.size;
                        storage_stats_.available_size = config_.storage_quota ? config_.storage_quota -
                            std::min(config_.storage_quota, storage_stats_.used_size) : UINT64_MAX;
                    }
                    throw std::invalid_argument(replicated.error().message);
                }
            }
        }
        auto filename = op.filename;
        auto crypto = op.crypto;
        finish(id, true);
        signed_send(client, message_type::upload_ack, msg_upload_ack{id.bytes, 1, filename}, crypto);
    }
    void complete_upload(session& client, const msg_upload_complete& complete) {
        transfer_id id{complete.transfer_id};
        auto& op = owned(client, id);
        if (op.crypto) { auto verified = op.crypto->verify(message_type::upload_complete, complete); if (!verified) throw std::invalid_argument(verified.error().message); }
        if (op.in_flight_chunks > 0) {
            op.pending_complete = complete;
            return;
        }
        finalize_upload(client, op, complete);
    }
    void begin_download(session& client, const msg_download_request& request) {
        transfer_id id{request.transfer_id};
        auto fail = [&](error_code code, std::string message) {
            reject(client, message_type::download_request, id, error{code, std::move(message)});
        };
        if (id.is_null() || operations_.contains(id)) return fail(error_code::invalid_configuration, "Invalid or duplicate transfer ID");
        if (!valid_filename(request.filename)) return fail(error_code::invalid_file_path, "Invalid filename");
        auto negotiated = negotiate_crypto(request, false);
        if (!negotiated) return fail(negotiated.error().code, negotiated.error().message);
        if(request.resumable>1 || request.resuming>1 || (request.resuming && !request.resumable) ||
           (request.resumable && !checkpoints_) || (!request.resumable && request.resume_from))
            return fail(error_code::invalid_configuration,"Durable resume is not available or invalid");
        std::optional<transfer_state> checkpoint;
        if(request.resuming) {
            auto loaded=load_checkpoint(*checkpoints_,id);
            if(!loaded) return fail(loaded.error().code,loaded.error().message);
            checkpoint=loaded.value();
            if(!checkpoint_prefix(*checkpoint) || checkpoint->upload || checkpoint->filename!=request.filename ||
               checkpoint->chunk_size!=config_.chunk_size || checkpoint->chunk_size!=request.resume_chunk_size ||
               checkpoint->sha256!=hash_hex(request.resume_hash) || request.resume_from>checkpoint->total_chunks ||
               checkpoint->compression!=static_cast<uint8_t>(request.compression) ||
               checkpoint->encrypted!=(request.encryption!=wire_encryption_algorithm::none))
                return fail(error_code::invalid_configuration,"Download checkpoint identity mismatch");
        }
        if (static_cast<uint8_t>(request.compression) > 2) return fail(error_code::invalid_configuration, "Invalid compression mode");
        auto cb = snapshot_callbacks().download;
        if (cb && !cb({request.filename, peers_.at(&client).info.id})) return fail(error_code::file_access_denied, "Download rejected by application");

        std::filesystem::path source_path;
        uint64_t file_size = 0;
        std::string hash;
        bool owns_path = false;
        std::error_code local_ec;
        auto local_candidate = config_.storage_directory / request.filename;
        const bool can_stream_local =
            (config_.storage == storage_mode::local_only) ||
            (config_.storage == storage_mode::hybrid &&
             std::filesystem::is_regular_file(local_candidate, local_ec) && !local_ec);

        if (can_stream_local) {
            if (!std::filesystem::exists(local_candidate, local_ec) || local_ec) {
                return fail(error_code::file_not_found, "Requested file not found");
            }
            file_size = std::filesystem::file_size(local_candidate, local_ec);
            if (local_ec) return fail(error_code::file_read_error, local_ec.message());
            auto computed = get_or_compute_local_sha256(request.filename, local_candidate);
            if (!computed) return fail(computed.error().code, computed.error().message);
            hash = std::move(computed.value());
            source_path = std::move(local_candidate);
        } else {
            auto exists = storage_->exists(request.filename);
            if (!exists) return fail(exists.error().code, exists.error().message);
            if (!exists.value()) return fail(error_code::file_not_found, "Requested file not found");
            source_path = staging_ / (id.to_string() + ".download");
            auto retrieved = storage_->retrieve_file(request.filename, source_path);
            if (!retrieved) return fail(retrieved.error().code, retrieved.error().message);
            file_size = retrieved.value().bytes_retrieved;
            auto computed = checksum::sha256_file(source_path);
            if (!computed) {
                std::error_code ec; std::filesystem::remove(source_path, ec);
                return fail(computed.error().code, computed.error().message);
            }
            hash = std::move(computed.value());
            owns_path = true;
        }

        if(checkpoint && (checkpoint->sha256!=hash || checkpoint->total_size!=file_size)) {
            if (owns_path) { std::error_code ec; std::filesystem::remove(source_path,ec); }
            return fail(error_code::file_hash_mismatch,"Download source changed since checkpoint");
        }
        auto opened_read = random_access_file::open_read(source_path, owns_path);
        if (!opened_read) {
            if (owns_path) { std::error_code ec; std::filesystem::remove(source_path, ec); }
            return fail(opened_read.error().code, opened_read.error().message);
        }
        if(request.resumable && !checkpoint) {
            checkpoint=new_checkpoint(id,request.filename,file_size,config_.chunk_size,hash,
                false,static_cast<uint8_t>(request.compression),request.encryption!=wire_encryption_algorithm::none,false);
            auto saved=checkpoints_->save_state(*checkpoint);
            if(!saved) {
                opened_read.value().reset();
                return fail(saved.error().code,saved.error().message);
            }
        }
        operation op;
        op.id = id; op.generation = next_op_generation_++;
        op.owner = &client; op.filename = request.filename; op.path = std::move(source_path);
        op.owns_path = owns_path; op.read_file = std::move(opened_read.value());
        op.size = file_size; op.hash = std::move(hash); op.compression = request.compression;
        op.crypto = negotiated.value().cipher;
        op.chunks = op.size / config_.chunk_size + (op.size % config_.chunk_size != 0);
        op.checkpoint = std::move(checkpoint);
        op.window_size = op.checkpoint ? 1 : std::max<std::size_t>(1, config_.pipeline_window);
        op.window_wire_bytes.assign(op.window_size, 0);
        op.index = request.resume_from;
        op.next_to_read = request.resume_from;
        op.next_to_send = request.resume_from;
        op.next_to_ack = request.resume_from;
        op.bytes = std::min<uint64_t>(op.size, op.index * config_.chunk_size);
        operations_.emplace(id, std::move(op));
        { std::lock_guard lock(stats_mutex_); ++stats_.active_transfers; ++stats_.active_downloads; }
        auto& active = operations_.at(id);
        msg_download_accept accepted{id.bytes, active.size, hash_bytes(active.hash), active.compression,
            request.encryption, static_cast<uint32_t>(config_.chunk_size), active.chunks, active.bytes, 0};
        accepted.resumable=request.resumable;
        accepted.encryption_salt = negotiated.value().server_salt;
        if (!signed_send(client, message_type::download_accept, accepted, active.crypto)) { finish(id, false, "Failed to accept download"); return; }
        pump_download(client, active);
    }
    static auto glob(std::string_view pattern, std::string_view value) -> bool {
        std::size_t p = 0, v = 0, star = std::string_view::npos, match = 0;
        while (v < value.size()) {
            if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == value[v])) { ++p; ++v; }
            else if (p < pattern.size() && pattern[p] == '*') { star = p++; match = v; }
            else if (star != std::string_view::npos) { p = star + 1; v = ++match; }
            else return false;
        }
        while (p < pattern.size() && pattern[p] == '*') ++p;
        return p == pattern.size();
    }
    auto list_all() -> result<std::vector<stored_object_metadata>> {
        std::vector<stored_object_metadata> objects;
        list_storage_options options;
        options.max_results = 100000;
        for (;;) {
            auto page = storage_->list(options);
            if (!page) return unexpected{page.error()};
            for (auto& object : page.value().objects) objects.push_back(std::move(object));
            if (!page.value().is_truncated) break;
            auto token = page.value().continuation_token;
            if (!token || token == options.continuation_token)
                return unexpected{error{error_code::file_read_error, "Backend returned an incomplete listing without a continuation token"}};
            options.continuation_token = token;
        }
        return objects;
    }
    void list(session& client, const msg_list_request& request) {
        if (static_cast<uint8_t>(request.sort_by) > 2 || static_cast<uint8_t>(request.sort_order) > 1)
            throw std::invalid_argument("Invalid listing sort option");
        auto all = list_all();
        if (!all) { reject(client, message_type::list_request, transfer_id{request.request_id}, all.error()); return; }
        auto& objects = all.value();
        std::erase_if(objects, [&](const auto& object) {
            return !valid_filename(object.key) || !glob(request.pattern.empty() ? "*" : request.pattern, object.key);
        });
        std::sort(objects.begin(), objects.end(), [&](const auto& a, const auto& b) {
            bool less;
            if (request.sort_by == list_sort_field::size && a.size != b.size) less = a.size < b.size;
            else if (request.sort_by == list_sort_field::time && a.last_modified != b.last_modified) less = a.last_modified < b.last_modified;
            else less = a.key < b.key;
            return request.sort_order == list_sort_order::ascending ? less :
                (a.key != b.key && !less);
        });
        msg_list_response response{};
        response.request_id = request.request_id;
        response.total_count = static_cast<uint32_t>(objects.size());
        auto end = std::min<uint64_t>(objects.size(), uint64_t{request.offset} + std::min<uint32_t>(request.limit ? request.limit : 1000, 10000));
        for (uint64_t i = request.offset; i < end; ++i) {
            auto object = objects[i];
            if (!object.content_hash && object.backend == storage_backend_type::local) {
                auto hashed = get_or_compute_local_sha256(
                    object.key, config_.storage_directory / object.key);
                if (!hashed) {
                    reject(client, message_type::list_request, transfer_id{request.request_id}, hashed.error());
                    return;
                }
                object.content_hash = std::move(hashed.value());
            }
            file_entry entry{};
            entry.filename = object.key; entry.file_size = object.size;
            entry.modified_time = std::chrono::duration_cast<std::chrono::seconds>(object.last_modified.time_since_epoch()).count();
            entry.created_time = entry.modified_time;
            if (object.content_hash) entry.sha256_hash = hash_bytes(*object.content_hash);
            response.entries.push_back(std::move(entry));
        }
        response.has_more = end < objects.size();
        send(client, message_type::list_response, response);
    }
    void serve(const std::shared_ptr<session>& client, const std::vector<uint8_t>& bytes) {
        if (!peers_.contains(client.get())) return;
        auto decoded = wire::decode_frame_view(bytes);
        if (!decoded) { reject(*client, message_type::error, {}, decoded.error()); return; }
        const auto& frame = decoded.value();
        transfer_id related;
        if (frame.payload.size() >= 16) std::copy_n(frame.payload.begin(), 16, related.bytes.begin());
        try {
            switch (frame.type) {
            case message_type::connect: {
                auto request = read<msg_connect>(frame);
                if (request.version != current_protocol_version) throw std::invalid_argument("Unsupported protocol version");
                send(*client, message_type::connect_ack, msg_connect_ack{current_protocol_version,
                    request.capabilities & client_capabilities::compression, transfer_id::generate().bytes,
                    static_cast<uint32_t>(config_.chunk_size), config_.max_file_size, "file_trans_system"});
                break;
            }
            case message_type::heartbeat: send(*client, message_type::heartbeat_ack, read<msg_heartbeat>(frame)); break;
            case message_type::upload_request: begin_upload(*client, read<msg_upload_request>(frame)); break;
            case message_type::chunk_data: receive_chunk(*client, read<chunk>(frame)); break;
            case message_type::upload_complete: complete_upload(*client, read<msg_upload_complete>(frame)); break;
            case message_type::download_request: begin_download(*client, read<msg_download_request>(frame)); break;
            case message_type::chunk_ack: {
                auto ack = read<msg_chunk_ack>(frame);
                auto& op = owned(*client, transfer_id{ack.transfer_id});
                if (op.crypto) { auto verified = op.crypto->verify(message_type::chunk_ack, ack); if (!verified) throw std::invalid_argument(verified.error().message); }
                if (op.upload || ack.chunk_index < op.next_to_ack || ack.chunk_index >= op.next_to_send)
                    throw std::invalid_argument("Unexpected chunk acknowledgement");
                if (!op.acked_chunks.insert(ack.chunk_index).second)
                    throw std::invalid_argument("Duplicate chunk acknowledgement");
                while (op.acked_chunks.erase(op.next_to_ack) > 0) {
                    ++op.next_to_ack;
                }
                const std::size_t ack_slot = ack.chunk_index % op.window_size;
                const std::size_t acked_bytes = op.window_wire_bytes[ack_slot];
                op.window_wire_bytes[ack_slot] = 0;
                op.unacked_download_bytes -= std::min(op.unacked_download_bytes, acked_bytes);
                if (auto peer_it = peers_.find(op.owner); peer_it != peers_.end()) {
                    peer_it->second.in_flight_download_bytes -=
                        std::min(peer_it->second.in_flight_download_bytes, acked_bytes);
                }
                op.index = op.next_to_ack;
                const uint64_t chunk_bytes = std::min<uint64_t>(
                    config_.chunk_size, op.size - ack.chunk_index * config_.chunk_size);
                op.bytes = std::min<uint64_t>(op.size, op.bytes + chunk_bytes);
                if (op.checkpoint) {
                    mark_prefix(*op.checkpoint, op.index);
                    auto saved = checkpoints_->save_state(*op.checkpoint);
                    if (!saved) throw std::invalid_argument(saved.error().message);
                }
                report_progress(op);
                pump_download(*client, op);
                pump_stalled();
                break;
            }
            case message_type::download_ack: {
                auto ack = read<msg_download_ack>(frame);
                auto& op = owned(*client, transfer_id{ack.transfer_id});
                if (op.crypto) { auto verified = op.crypto->verify(message_type::download_ack, ack); if (!verified) throw std::invalid_argument(verified.error().message); }
                if (op.upload || op.index != op.chunks || ack.verified != 1 || ack.bytes_received != op.size)
                    throw std::invalid_argument("Download verification failed");
                finish(op.id, true); break;
            }
            case message_type::list_request: list(*client, read<msg_list_request>(frame)); break;
            case message_type::transfer_cancel: {
                auto request = read<msg_transfer_cancel>(frame);
                auto& op = owned(*client, transfer_id{request.transfer_id});
                finish(op.id, false, "Transfer cancelled"); break;
            }
            case message_type::transfer_pause: owned(*client, transfer_id{read<msg_transfer_pause>(frame).transfer_id}).paused = true; break;
            case message_type::transfer_resume: {
                auto& op = owned(*client, transfer_id{read<msg_transfer_resume>(frame).transfer_id});
                bool paused = std::exchange(op.paused, false);
                if (paused && !op.upload) pump_download(*client, op);
                break;
            }
            case message_type::error: {
                auto err = read<msg_error>(frame);
                auto& op = owned(*client, transfer_id{err.related_id});
                finish(op.id, false, err.message); break;
            }
            case message_type::disconnect: client->close(); break;
            default: throw std::invalid_argument("Message is not supported in this state");
            }
        } catch (const std::exception& e) {
            reject(*client, frame.type, related, error{error_code::invalid_configuration, e.what()});
            auto it = operations_.find(related);
            if (it != operations_.end() && it->second.owner == client.get()) finish(related, false, e.what());
        }
    }

public:
    server_runtime(server_config config, std::function<server_callbacks()> callbacks)
        : config_(std::move(config)), callbacks_(std::move(callbacks)) {}
    ~server_runtime() { stop(); }

    auto start() -> result<void> {
        auto chunk_validation = chunk_config{config_.chunk_size}.validate();
        if (!chunk_validation) return chunk_validation;
        if(!config_.checkpoint_directory.empty()) {
            std::error_code ec; std::filesystem::create_directories(config_.checkpoint_directory,ec);
            if(ec) return unexpected{error{error_code::file_write_error,ec.message()}};
            resume_handler_config cfg(config_.checkpoint_directory); cfg.checkpoint_interval=1; cfg.auto_cleanup=false;
            checkpoints_=std::make_unique<resume_handler>(cfg);
            for(const auto& entry:std::filesystem::directory_iterator(config_.checkpoint_directory)) {
                if(entry.path().extension()!=".part" || entry.is_symlink() || !entry.is_regular_file()) continue;
                auto id=transfer_id::from_string(entry.path().stem().string()); if(!id) continue;
                auto size=entry.file_size(); if(size>UINT64_MAX-reserved_) return unexpected{error{error_code::quota_exceeded,"Retained resume quota overflow"}};
                retained_[*id]=size; reserved_+=size;
            }
        }
        if (config_.storage != storage_mode::cloud_only && !config_.storage_directory.empty()) {
            staging_ = config_.storage_directory / (".fts-staging-" + transfer_id::generate().to_string());
        } else {
            staging_ = std::filesystem::temp_directory_path() / ("fts-" + transfer_id::generate().to_string());
        }
        std::error_code ec;
        std::filesystem::create_directories(staging_, ec);
        if (ec) return unexpected{error{error_code::file_write_error, ec.message()}};
        assembler_ = std::make_unique<chunk_assembler>(staging_);
        storage_manager_config storage_config;
        if (config_.storage != storage_mode::cloud_only)
            storage_config.primary_backend = local_storage_backend::create(config_.storage_directory);
        if (config_.cloud_config) {
            const auto& cloud = *config_.cloud_config;
            auto backend = cloud_storage_backend::create_shared(cloud.cloud_storage, storage_backend_type::cloud_s3, cloud.key_prefix);
            if (config_.storage == storage_mode::cloud_only) storage_config.primary_backend = std::move(backend);
            else if (config_.storage == storage_mode::hybrid) storage_config.secondary_backend = std::move(backend);
            storage_config.hybrid_storage = config_.storage == storage_mode::hybrid;
            storage_config.replicate_writes = cloud.replicate_writes;
            storage_config.fallback_reads = cloud.fallback_reads;
            if (cloud.enable_cache) storage_config.cache_directory = cloud.cache_directory;
            storage_config.max_cache_size = cloud.max_cache_size;
        }
        storage_ = storage_manager::create(storage_config);
        if (!storage_) return unexpected{error{error_code::invalid_configuration, "Invalid storage configuration"}};
        auto initialized = storage_->initialize();
        if (!initialized) return initialized;
        auto objects = list_all();
        if (!objects) return unexpected{objects.error()};
        storage_stats_.total_capacity = config_.storage_quota;
        for (const auto& object : objects.value()) { storage_stats_.used_size += object.size; ++storage_stats_.file_count; }
        storage_stats_.available_size = config_.storage_quota ? config_.storage_quota - std::min(config_.storage_quota, storage_stats_.used_size) : UINT64_MAX;

        pipeline_config admission_cfg;
        admission_cfg.queue_size = 128;
        admission_cfg.max_buffered_bytes = 64 * 1024 * 1024;
        admission_cfg.max_memory_per_transfer = 32 * 1024 * 1024;
        admission_ = std::make_shared<pipeline_admission>(admission_cfg, pipeline_stats_);
        admission_->open();
        pipeline_stop_ = std::stop_source{};
        const auto hw = std::thread::hardware_concurrency();
        const std::size_t workers = std::clamp<std::size_t>(hw ? hw : 4, 4, 16);
        pool_ = std::make_unique<runtime_worker_pool>();
        pool_->start(workers);

        accepting_work_.store(true, std::memory_order_release);
        stopping_ = false;
        worker_ = std::thread([this] {
            current_worker_ = this;
            for (;;) {
                task next;
                {
                    std::unique_lock lock(queue_mutex_);
                    queue_cv_.wait(lock, [&] { return stopping_ || !tasks_.empty(); });
                    if (stopping_ && tasks_.empty()) break;
                    next = std::move(tasks_.front()); tasks_.pop_front();
                }
                try { next.run(); } catch (...) { /* application callbacks cannot terminate the executor */ }
                // Destroy retained frames before releasing their reservation.
                next.run = {};
                if (next.bytes) {
                    std::lock_guard lock(queue_mutex_);
                    queued_bytes_ -= next.bytes; --admitted_frames_;
                    capacity_cv_.notify_all();
                }
            }
            current_worker_ = nullptr;
        });
        return {};
    }
    static constexpr std::size_t receive_budget = 8 * 1024 * 1024;
    static constexpr std::size_t receive_slots = 256;
    static constexpr std::size_t max_receive_frame = chunk_config::max_chunk_size + 65536 + 4096;
    struct receive_snapshot {
        std::size_t reserved_bytes, admitted_frames, peak_bytes, waiting_producers, backpressure_events;
    };
    auto receive_statistics() const -> receive_snapshot {
        std::lock_guard lock(queue_mutex_);
        return {queued_bytes_, admitted_frames_, peak_bytes_, waiting_producers_, backpressure_events_};
    }
    auto post(std::function<void()> task, std::size_t bytes = 0,
              const std::atomic<bool>* cancelled = nullptr) -> bool {
        if (bytes > receive_budget || (bytes && current_worker_ == this)) return false;
        std::unique_lock lock(queue_mutex_);
        auto closed = [&] { return stopping_ || (cancelled && cancelled->load()); };
        auto fits = [&] { return !bytes || (admitted_frames_ < receive_slots && bytes <= receive_budget - queued_bytes_); };
        if (!closed() && !fits()) {
            ++backpressure_events_; ++waiting_producers_;
            capacity_cv_.wait(lock, [&] { return closed() || fits(); });
            --waiting_producers_;
        }
        if (closed()) return false;
        tasks_.push_back({std::move(task), bytes}); queued_bytes_ += bytes;
        if (bytes) ++admitted_frames_;
        peak_bytes_ = std::max(peak_bytes_, queued_bytes_);
        queue_cv_.notify_one(); return true;
    }
    void cancel_admission(const std::shared_ptr<std::atomic<bool>>& cancelled) {
        std::lock_guard lock(queue_mutex_);
        cancelled->store(true); capacity_cv_.notify_all();
    }
    void connect(const std::shared_ptr<session>& client) {
        bool accepted;
        {
            std::lock_guard lock(queue_mutex_);
            accepted = !stopping_ && connection_reservations_ < config_.max_connections;
            if (accepted) ++connection_reservations_;
        }
        // Reserve before installing a decoder or queuing lifecycle work. Pending
        // connection/disconnection metadata is consequently bounded by 3*N.
        if (!accepted) {
            reject(*client, message_type::error, {}, error{error_code::connection_refused, "Connection limit exceeded"});
            client->close(); return;
        }
        auto weak = weak_from_this();
        auto session_weak = std::weak_ptr<session>{client};
        auto cancelled = std::make_shared<std::atomic<bool>>(false);
        auto disconnected = std::make_shared<std::atomic<bool>>(false);
        client->on_disconnect([weak, cancelled, disconnected, identity = client.get()] {
            if (disconnected->exchange(true)) return;
            if (auto self = weak.lock()) {
                self->cancel_admission(cancelled);
                self->post([self, identity] { self->remove_peer(identity); });
            }
        });
        auto decoder = std::make_shared<wire::stream_decoder>(max_receive_frame);
        client->on_receive([weak, session_weak, decoder, cancelled](const std::vector<uint8_t>& data) {
            auto self = weak.lock(); auto peer = session_weak.lock();
            if (!self || !peer || cancelled->load()) return;
            auto frames = decoder->feed_each(data, [&](std::vector<uint8_t>&& frame) {
                // Encoded frame + decoded payload + decoded message/chunk, plus
                // closure metadata. Pipeline transformation has its own budget.
                auto bytes = 3 * frame.capacity() + sizeof(task) + 128;
                return self->post([self, peer, data = std::move(frame)] { self->serve(peer, data); }, bytes, cancelled.get());
            });
            if (!frames && !cancelled->load()) {
                self->cancel_admission(cancelled);
                self->reject(*peer, message_type::error, {}, frames.error());
                self->post([peer] { peer->close(); });
            }
        });
        if (!post([self = shared_from_this(), client, cancelled] {
            if (cancelled->load()) {
                std::lock_guard lock(self->queue_mutex_); --self->connection_reservations_; return;
            }
            client_info info{client_id{self->next_client_++}, "", 0};
            self->peers_[client.get()] = {client, info};
            { std::lock_guard lock(self->stats_mutex_); self->stats_.active_connections = self->peers_.size(); }
            auto cb = self->snapshot_callbacks().connected;
            if (cb) cb(info);
        })) {
            { std::lock_guard lock(queue_mutex_); --connection_reservations_; }
            client->close();
        }
    }
    void stop() {
        accepting_work_.store(false, std::memory_order_release);
        pipeline_stop_.request_stop();
        if (admission_) admission_->close();
        { std::lock_guard lock(queue_mutex_); stopping_ = true; queue_cv_.notify_all(); capacity_cv_.notify_all(); }
        if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) worker_.join();
        if (pool_) {
            pool_->stop();
            pool_.reset();
        }
        if (admission_) {
            admission_->drain();
            admission_.reset();
        }
        stalled_uploads_.clear();
        stalled_downloads_.clear();
        stalled_download_set_.clear();
        while (!operations_.empty()) finish(operations_.begin()->first, false, "Server stopped", true);
        while (!peers_.empty()) remove_peer(peers_.begin()->first);
        if (storage_) (void)storage_->shutdown();
        std::error_code ec;
        if (!staging_.empty()) std::filesystem::remove_all(staging_, ec);
    }
    auto statistics() const -> server_statistics { std::lock_guard lock(stats_mutex_); return stats_; }
    auto storage_statistics() const -> storage_stats { std::lock_guard lock(stats_mutex_); return storage_stats_; }
};
} // namespace kcenon::file_transfer::detail
