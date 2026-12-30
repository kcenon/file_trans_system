/**
 * @file quic_transport.cpp
 * @brief QUIC transport implementation
 */

#include "kcenon/file_transfer/transport/quic_transport.h"
#include "kcenon/file_transfer/transport/connection_migration.h"
#include "kcenon/file_transfer/transport/session_resumption.h"
#include "kcenon/file_transfer/core/logging.h"

#include <algorithm>
#include <condition_variable>
#include <queue>
#include <thread>

#include <kcenon/network/facade/quic_facade.h>
#include <kcenon/network/observability.h>
#include <kcenon/network/transport_security.h>

namespace kcenon::file_transfer {

struct quic_transport::impl {
    quic_transport_config config;
    std::atomic<transport_state> current_state{transport_state::disconnected};

    // Connection info
    std::optional<endpoint> local_ep;
    std::optional<endpoint> remote_ep;

    // Callbacks
    std::function<void(const transport_event_data&)> event_callback;
    std::function<void(transport_state)> state_callback;

    // Statistics
    mutable std::mutex stats_mutex;
    transport_statistics stats;

    std::mutex connect_mutex;
    std::condition_variable connect_cv;
    bool connected = false;
    bool connect_cancelled = false;
    std::string connect_error;

    // Receive buffer
    mutable std::mutex receive_mutex;
    std::condition_variable receive_cv;
    std::queue<std::vector<std::byte>> receive_queue;

    // Handshake state
    std::atomic<bool> handshake_complete{false};
    std::optional<std::string> negotiated_alpn;

    // 0-RTT session resumption
    std::shared_ptr<session_resumption_manager> session_manager;
    std::atomic<bool> used_0rtt_{false};
    std::atomic<bool> is_0rtt_accepted_{false};

    // Connection migration
    std::shared_ptr<connection_migration_manager> migration_manager_;
    std::function<void(const migration_event_data&)> migration_callback;
    std::mutex migration_mutex;

    kcenon::network::runtime_metrics network_metrics;
    std::atomic<std::uint64_t> queued_bytes{0};
    std::shared_ptr<kcenon::network::interfaces::i_protocol_client> quic_client;

    explicit impl(quic_transport_config cfg) : config(std::move(cfg)) {}

    void set_state(transport_state new_state) {
        auto old_state = current_state.exchange(new_state);
        if (old_state != new_state) {
            FT_LOG_DEBUG(log_category::transfer,
                "QUIC transport state changed: " +
                std::string(to_string(old_state)) + " -> " +
                std::string(to_string(new_state)));

            if (state_callback) {
                state_callback(new_state);
            }

            // Emit event for connected/disconnected
            if (event_callback) {
                if (new_state != transport_state::connected && new_state != transport_state::disconnected && new_state != transport_state::error) return;
                transport_event_data event_data{};
                if (new_state == transport_state::connected) {
                    event_data.event = transport_event::connected;
                } else if (new_state == transport_state::disconnected) {
                    event_data.event = transport_event::disconnected;
                } else if (new_state == transport_state::error) {
                    event_data.event = transport_event::error;
                }
                event_callback(event_data);
            }
        }
    }

    void update_send_stats(std::size_t bytes) {
        std::lock_guard lock(stats_mutex);
        stats.bytes_sent += bytes;
        stats.packets_sent++;
    }

    void update_receive_stats(std::size_t bytes) {
        std::lock_guard lock(stats_mutex);
        stats.bytes_received += bytes;
        stats.packets_received++;
    }

    void increment_errors() {
        std::lock_guard lock(stats_mutex);
        stats.errors++;
    }

    auto build_quic_config(const std::string& host, uint16_t port,
                           std::chrono::milliseconds timeout,
                           std::span<const std::byte> early_data = {})
        -> kcenon::network::facade::quic_facade::client_config {
        kcenon::network::facade::quic_facade::client_config quic_cfg{};
        quic_cfg.client_id = "quic_transport";
        quic_cfg.host = host;
        quic_cfg.port = port;
        quic_cfg.timeout = timeout;

        kcenon::network::tls_policy_config pol{};
        if (config.cert_path && !config.cert_path->empty()) {
            pol.cert_chain_path = *config.cert_path;
        }
        if (config.key_path && !config.key_path->empty()) {
            pol.private_key_path = *config.key_path;
        }
        if (config.ca_path && !config.ca_path->empty()) {
            pol.ca_bundle_path = *config.ca_path;
        }
        if (config.server_name && !config.server_name->empty()) {
            pol.server_name = *config.server_name;
        }
        if (!config.alpn.empty()) {
            pol.alpn_protocols = {config.alpn};
            quic_cfg.alpn_protocols = {config.alpn};
        }
        quic_cfg.security = config.skip_cert_verify
            ? kcenon::network::transport_security::insecure_no_verification(std::move(pol))
            : kcenon::network::transport_security::tls_strict(std::move(pol));

        // Load session ticket for 0-RTT if available
        if (config.enable_0rtt && session_manager) {
            auto ticket = session_manager->get_ticket_for_server(host, port);
            if (ticket.has_value()) {
                quic_cfg.resume_session_ticket = std::move(ticket.value());
                FT_LOG_DEBUG(log_category::transfer,
                    "Using session ticket for 0-RTT connection to " +
                    host + ":" + std::to_string(port));
            }
        }
        if (!early_data.empty() && !quic_cfg.resume_session_ticket.empty()) {
            quic_cfg.early_data.resize(early_data.size());
            std::transform(early_data.begin(), early_data.end(), quic_cfg.early_data.begin(),
                [](std::byte b) { return static_cast<std::uint8_t>(b); });
            quic_cfg.on_early_data_status = [this](bool accepted) {
                is_0rtt_accepted_.store(accepted, std::memory_order_release);
            };
        }

        return quic_cfg;
    }

    auto connect_internal(const endpoint& remote, std::chrono::milliseconds timeout,
                          std::stop_token stop,
                          std::span<const std::byte> early_data = {}) -> result<connection_result> {
        if (current_state == transport_state::connected ||
            current_state == transport_state::connecting) {
            return unexpected{error{error_code::already_initialized,
                "Transport is already connected or connecting"}};
        }
        if (remote.host.empty() || remote.port == 0) {
            increment_errors();
            set_state(transport_state::error);
            return unexpected{error{error_code::invalid_configuration,
                "Invalid QUIC remote endpoint"}};
        }
        if (stop.stop_requested()) {
            set_state(transport_state::disconnected);
            return unexpected{error{error_code::connection_failed,
                "Connection attempt cancelled"}};
        }

        FT_LOG_INFO(log_category::transfer,
            "QUIC transport connecting to " + remote.host + ":" + std::to_string(remote.port));

        set_state(transport_state::connecting);

        connection_result conn_result;
        conn_result.remote_address = remote.host;
        conn_result.remote_port = remote.port;

        used_0rtt_ = false;
        is_0rtt_accepted_ = false;
        handshake_complete = false;
        negotiated_alpn = std::nullopt;

        auto quic_cfg = build_quic_config(remote.host, remote.port, timeout, early_data);
        const bool attempting_0rtt = !quic_cfg.early_data.empty();
        if (attempting_0rtt) {
            used_0rtt_ = true;
        }

        auto created = kcenon::network::facade::quic_facade::create_client(
            quic_cfg, nullptr, &network_metrics);
        if (created.is_err()) {
            set_state(transport_state::error);
            increment_errors();
            return unexpected{error{error_code::connection_failed,
                "Connection failed: " + created.error().message}};
        }
        auto client = std::move(created.value());

        {
            std::lock_guard lock(connect_mutex);
            connected = false;
            connect_cancelled = false;
            connect_error.clear();
        }
        queued_bytes.store(
            network_metrics.bytes_sent.load(std::memory_order_acquire),
            std::memory_order_release);

        client->set_receive_callback(
            [this](const std::vector<std::uint8_t>& data) {
                const auto* src = reinterpret_cast<const std::byte*>(data.data());
                std::vector<std::byte> byte_data(src, src + data.size());

                if (!config.event_delivery_only) {
                    std::lock_guard lock(receive_mutex);
                    receive_queue.push(byte_data);
                }
                receive_cv.notify_one();
                update_receive_stats(data.size());

                if (event_callback) {
                    transport_event_data event_data;
                    event_data.event = transport_event::data_received;
                    if (config.event_delivery_only) {
                        event_data.data = std::move(byte_data);
                    } else {
                        event_data.data = byte_data;
                    }
                    event_callback(event_data);
                }
            });

        client->set_connected_callback([this]() {
            handshake_complete = true;
            {
                std::lock_guard lock(connect_mutex);
                connected = true;
            }
            connect_cv.notify_all();
            FT_LOG_DEBUG(log_category::transfer, "QUIC handshake complete");
        });

        client->set_disconnected_callback([this]() {
            {
                std::lock_guard lock(connect_mutex);
                connected = false;
                if (connect_error.empty()) {
                    connect_error = "Connection lost";
                }
            }
            connect_cv.notify_all();
            set_state(transport_state::disconnected);
            receive_cv.notify_all();
        });

        client->set_error_callback([this](const kcenon::network::error_info& err) {
            FT_LOG_ERROR(log_category::transfer,
                "QUIC transport error: " + err.message);
            {
                std::lock_guard lock(connect_mutex);
                connect_error = err.message.empty() ? "QUIC connection error" : err.message;
            }
            connect_cv.notify_all();
            increment_errors();

            if (event_callback) {
                transport_event_data event_data;
                event_data.event = transport_event::error;
                event_data.error_message = err.message;
                event_callback(event_data);
            }
        });

        std::stop_callback cancelled(stop, [this]() {
            {
                std::lock_guard lock(connect_mutex);
                connect_cancelled = true;
                connect_error = "Connection attempt cancelled";
            }
            connect_cv.notify_all();
        });

        if (stop.stop_requested()) {
            set_state(transport_state::disconnected);
            return unexpected{error{error_code::connection_failed,
                "Connection attempt cancelled"}};
        }

        quic_client = client;
        auto started = client->start(remote.host, remote.port);
        if (started.is_err()) {
            quic_client.reset();
            set_state(transport_state::error);
            increment_errors();
            return unexpected{error{error_code::connection_failed,
                "Connection failed: " + started.error().message}};
        }

        std::unique_lock lock(connect_mutex);
        const bool ready = connect_cv.wait_for(lock, timeout, [&] {
            return connected || connect_cancelled || !connect_error.empty();
        });
        if (!ready || !connected) {
            const bool was_cancelled = connect_cancelled;
            const std::string message = ready
                ? (connect_error.empty() ? "Connection failed" : connect_error)
                : "Connection timeout";
            lock.unlock();
            (void)client->stop();
            client->wait_for_stop();
            quic_client.reset();
            set_state(was_cancelled ? transport_state::disconnected : transport_state::error);
            if (!was_cancelled) {
                increment_errors();
            }
            return unexpected{error{
                ready ? error_code::connection_failed : error_code::connection_timeout,
                message}};
        }
        lock.unlock();

        remote_ep = remote;
        set_state(transport_state::connected);

        if (!quic_cfg.alpn_protocols.empty()) {
            negotiated_alpn = quic_cfg.alpn_protocols.front();
        }

        {
            std::lock_guard stats_lock(stats_mutex);
            stats.connected_at = std::chrono::steady_clock::now();
        }

        if (attempting_0rtt && session_manager) {
            if (is_0rtt_accepted_) {
                session_manager->on_0rtt_accepted(remote.host, remote.port);
            } else {
                session_manager->on_0rtt_rejected(remote.host, remote.port);
            }
        }

        conn_result.success = true;
        FT_LOG_INFO(log_category::transfer,
            "QUIC transport connected to " + remote.host + ":" + std::to_string(remote.port));

        return conn_result;
    }
};

quic_transport::quic_transport(quic_transport_config config)
    : impl_(std::make_unique<impl>(std::move(config))) {
    get_logger().initialize();
    FT_LOG_DEBUG(log_category::transfer, "QUIC transport created");
}

quic_transport::~quic_transport() {
    if (impl_ && impl_->quic_client) {
        (void)impl_->quic_client->stop();
        impl_->quic_client->wait_for_stop();
    }
}

quic_transport::quic_transport(quic_transport&&) noexcept = default;
auto quic_transport::operator=(quic_transport&&) noexcept -> quic_transport& = default;

auto quic_transport::create(const quic_transport_config& config)
    -> std::unique_ptr<quic_transport> {
    return std::unique_ptr<quic_transport>(new quic_transport(config));
}

auto quic_transport::type() const -> std::string_view {
    return "quic";
}

auto quic_transport::connect(const endpoint& remote) -> result<connection_result> {
    return connect(remote, impl_->config.connect_timeout);
}

auto quic_transport::connect(
    const endpoint& remote,
    std::chrono::milliseconds timeout) -> result<connection_result> {
    return connect_cancellable(remote, timeout, {});
}

auto quic_transport::connect_cancellable(
    const endpoint& remote,
    std::chrono::milliseconds timeout,
    std::stop_token stop) -> result<connection_result> {
    return impl_->connect_internal(remote, timeout, stop);
}

void quic_transport::cancel_pending() {
    {
        std::lock_guard lock(impl_->connect_mutex);
        impl_->connect_cancelled = true;
        impl_->connect_error = "Connection attempt cancelled";
    }
    impl_->connect_cv.notify_all();
}

auto quic_transport::connect_async(const endpoint& remote)
    -> std::future<result<connection_result>> {
    return std::async(std::launch::async, [this, remote]() {
        return connect(remote);
    });
}

auto quic_transport::disconnect() -> result<void> {
    if (!impl_->quic_client) {
        impl_->local_ep = std::nullopt;
        impl_->remote_ep = std::nullopt;
        impl_->handshake_complete = false;
        impl_->negotiated_alpn = std::nullopt;
        impl_->used_0rtt_ = false;
        impl_->is_0rtt_accepted_ = false;
        impl_->set_state(transport_state::disconnected);
        return {};
    }

    FT_LOG_INFO(log_category::transfer, "QUIC transport disconnecting");
    impl_->set_state(transport_state::disconnecting);

    // Wait briefly for queued packets already handed to quic_client to flush
    // before stop() terminates the worker loop.
    const auto target_sent = impl_->queued_bytes.load(std::memory_order_acquire);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
    while (impl_->quic_client->is_connected() &&
           impl_->network_metrics.bytes_sent.load(std::memory_order_acquire) < target_sent &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }

    auto result = impl_->quic_client->stop();
    impl_->quic_client->wait_for_stop();
    impl_->quic_client.reset();

    if (result.is_err()) {
        impl_->increment_errors();
        FT_LOG_ERROR(log_category::transfer,
            "QUIC transport disconnect failed: " + result.error().message);
        impl_->set_state(transport_state::error);
        return unexpected{error{error_code::internal_error,
            "Disconnect failed: " + result.error().message}};
    }

    impl_->local_ep = std::nullopt;
    impl_->remote_ep = std::nullopt;
    impl_->handshake_complete = false;
    impl_->negotiated_alpn = std::nullopt;
    impl_->used_0rtt_ = false;
    impl_->is_0rtt_accepted_ = false;
    impl_->set_state(transport_state::disconnected);

    FT_LOG_INFO(log_category::transfer, "QUIC transport disconnected");
    return {};
}

auto quic_transport::is_connected() const -> bool {
    return impl_->current_state == transport_state::connected &&
           impl_->quic_client &&
           impl_->quic_client->is_connected();
}

auto quic_transport::state() const -> transport_state {
    return impl_->current_state;
}

auto quic_transport::send(
    std::span<const std::byte> data,
    const send_options& options) -> result<std::size_t> {

    if (!is_connected()) {
        return unexpected{error{error_code::not_initialized,
            "Transport is not connected"}};
    }

    if (data.empty()) {
        return 0;
    }

    // Convert to uint8_t vector
    const auto* src = reinterpret_cast<const std::uint8_t*>(data.data());
    std::vector<std::uint8_t> send_data(src, src + data.size());

    auto result = impl_->quic_client->send(std::move(send_data));
    if (result.is_err()) {
        impl_->increment_errors();
        return unexpected{error{error_code::internal_error,
            "Send failed: " + result.error().message}};
    }

    impl_->queued_bytes.fetch_add(data.size(), std::memory_order_release);
    impl_->update_send_stats(data.size());

    if (options.on_progress) {
        options.on_progress(data.size());
    }

    return data.size();
}

auto quic_transport::receive(const receive_options& options)
    -> result<std::vector<std::byte>> {

    if (!is_connected()) {
        return unexpected{error{error_code::not_initialized,
            "Transport is not connected"}};
    }

    std::unique_lock lock(impl_->receive_mutex);

    if (impl_->receive_queue.empty()) {
        // Wait for data
        auto wait_result = impl_->receive_cv.wait_for(lock, options.timeout,
            [this] { return !impl_->receive_queue.empty() ||
                            impl_->current_state != transport_state::connected; });

        if (!wait_result) {
            return unexpected{error{error_code::transfer_timeout,
                "Receive timeout"}};
        }

        if (impl_->current_state != transport_state::connected) {
            return unexpected{error{error_code::connection_lost,
                "Connection lost"}};
        }
    }

    if (impl_->receive_queue.empty()) {
        return unexpected{error{error_code::internal_error,
            "No data available"}};
    }

    auto data = std::move(impl_->receive_queue.front());
    impl_->receive_queue.pop();

    // Truncate if exceeds max_size
    if (data.size() > options.max_size) {
        data.resize(options.max_size);
    }

    return data;
}

auto quic_transport::receive_into(
    std::span<std::byte> buffer,
    const receive_options& options) -> result<std::size_t> {

    auto data_result = receive(options);
    if (!data_result.has_value()) {
        return unexpected{data_result.error()};
    }

    auto& data = data_result.value();
    auto copy_size = std::min(buffer.size(), data.size());
    std::copy_n(data.begin(), copy_size, buffer.begin());

    return copy_size;
}

auto quic_transport::send_async(
    std::span<const std::byte> data,
    const send_options& options) -> std::future<result<std::size_t>> {

    // Copy data for async operation
    std::vector<std::byte> data_copy(data.begin(), data.end());

    return std::async(std::launch::async, [this, data_copy = std::move(data_copy), options]() {
        return send(std::span<const std::byte>(data_copy), options);
    });
}

auto quic_transport::receive_async(const receive_options& options)
    -> std::future<result<std::vector<std::byte>>> {
    return std::async(std::launch::async, [this, options]() {
        return receive(options);
    });
}

void quic_transport::on_event(std::function<void(const transport_event_data&)> callback) {
    impl_->event_callback = std::move(callback);
}

void quic_transport::on_state_changed(std::function<void(transport_state)> callback) {
    impl_->state_callback = std::move(callback);
}

auto quic_transport::get_statistics() const -> transport_statistics {
    std::lock_guard lock(impl_->stats_mutex);
    return impl_->stats;
}

auto quic_transport::local_endpoint() const -> std::optional<endpoint> {
    return impl_->local_ep;
}

auto quic_transport::remote_endpoint() const -> std::optional<endpoint> {
    return impl_->remote_ep;
}

auto quic_transport::config() const -> const transport_config& {
    return impl_->config;
}

// ============================================================================
// QUIC-specific features
// ============================================================================

auto quic_transport::create_stream() -> result<uint64_t> {
    if (!is_connected()) {
        return unexpected{error{error_code::not_initialized,
            "Transport is not connected"}};
    }
    return static_cast<uint64_t>(0);
}

auto quic_transport::create_unidirectional_stream() -> result<uint64_t> {
    if (!is_connected()) {
        return unexpected{error{error_code::not_initialized,
            "Transport is not connected"}};
    }
    return static_cast<uint64_t>(2);
}

auto quic_transport::send_on_stream(
    uint64_t /*stream_id*/,
    std::span<const std::byte> data,
    bool fin) -> result<std::size_t> {

    if (!is_connected()) {
        return unexpected{error{error_code::not_initialized,
            "Transport is not connected"}};
    }

    if (data.empty() && !fin) {
        return 0;
    }

    const auto* src = reinterpret_cast<const std::uint8_t*>(data.data());
    std::vector<std::uint8_t> send_data(src, src + data.size());

    auto result = impl_->quic_client->send(std::move(send_data));

    if (result.is_err()) {
        impl_->increment_errors();
        return unexpected{error{error_code::internal_error,
            "Send on stream failed: " + result.error().message}};
    }

    impl_->queued_bytes.fetch_add(data.size(), std::memory_order_release);
    impl_->update_send_stats(data.size());
    return data.size();
}

auto quic_transport::close_stream(uint64_t /*stream_id*/) -> result<void> {
    if (!is_connected()) {
        return unexpected{error{error_code::not_initialized,
            "Transport is not connected"}};
    }
    return {};
}

auto quic_transport::is_handshake_complete() const -> bool {
    return impl_->handshake_complete &&
           impl_->quic_client &&
           impl_->quic_client->is_connected();
}

auto quic_transport::alpn_protocol() const -> std::optional<std::string> {
    return impl_->negotiated_alpn;
}

// ============================================================================
// 0-RTT Session Resumption Implementation
// ============================================================================

void quic_transport::set_session_manager(
    std::shared_ptr<session_resumption_manager> manager) {
    impl_->session_manager = std::move(manager);
}

auto quic_transport::session_manager() const
    -> std::shared_ptr<session_resumption_manager> {
    return impl_->session_manager;
}

auto quic_transport::is_0rtt_available() const -> bool {
    if (!impl_->config.enable_0rtt || !impl_->session_manager) {
        return false;
    }

    auto remote = impl_->remote_ep;
    if (!remote.has_value()) {
        return false;
    }

    return impl_->session_manager->can_use_0rtt(remote->host, remote->port);
}

auto quic_transport::used_0rtt() const -> bool {
    return impl_->used_0rtt_;
}

auto quic_transport::is_0rtt_accepted() const -> bool {
    return impl_->is_0rtt_accepted_;
}

auto quic_transport::connect_with_0rtt(
    const endpoint& remote,
    std::span<const std::byte> early_data) -> result<connection_result> {

    if (impl_->current_state == transport_state::connected ||
        impl_->current_state == transport_state::connecting) {
        return unexpected{error{error_code::already_initialized,
            "Transport is already connected or connecting"}};
    }

    // Check if 0-RTT is possible
    bool can_0rtt = impl_->config.enable_0rtt && impl_->session_manager &&
                    impl_->session_manager->can_use_0rtt(remote.host, remote.port);

    if (!can_0rtt) {
        FT_LOG_DEBUG(log_category::transfer,
            "0-RTT not available for " + remote.host + ":" + std::to_string(remote.port) +
            ", falling back to regular connection");

        auto conn_result = connect(remote);
        if (conn_result.has_value() && !early_data.empty()) {
            auto send_result = send(early_data);
            if (!send_result.has_value()) {
                FT_LOG_WARN(log_category::transfer,
                    "Failed to send data after fallback connection: " +
                    send_result.error().message);
            }
        }
        return conn_result;
    }

    return impl_->connect_internal(remote, impl_->config.connect_timeout, {}, early_data);
}

// ============================================================================
// QUIC transport factory implementation
// ============================================================================

auto quic_transport_factory::create(const transport_config& config)
    -> std::unique_ptr<transport_interface> {
    if (config.type != transport_type::quic) {
        return nullptr;
    }

    const auto* quic_config = dynamic_cast<const quic_transport_config*>(&config);
    if (quic_config) {
        return quic_transport::create(*quic_config);
    }

    // Use base config with defaults
    quic_transport_config default_config;
    default_config.connect_timeout = config.connect_timeout;
    default_config.read_timeout = config.read_timeout;
    default_config.write_timeout = config.write_timeout;
    default_config.send_buffer_size = config.send_buffer_size;
    default_config.receive_buffer_size = config.receive_buffer_size;
    default_config.keep_alive = config.keep_alive;
    default_config.keep_alive_interval = config.keep_alive_interval;
    default_config.max_retry_attempts = config.max_retry_attempts;
    default_config.retry_delay = config.retry_delay;

    return quic_transport::create(default_config);
}

auto quic_transport_factory::supported_types() const -> std::vector<std::string> {
    return {"quic"};
}

// ============================================================================
// Connection Migration Implementation
// ============================================================================

void quic_transport::set_migration_manager(
    std::shared_ptr<connection_migration_manager> manager) {
    std::lock_guard lock(impl_->migration_mutex);
    impl_->migration_manager_ = std::move(manager);

    // Set up internal migration event forwarding
    if (impl_->migration_manager_) {
        impl_->migration_manager_->on_migration_event(
            [this](const migration_event_data& event) {
                std::function<void(const migration_event_data&)> callback;
                { std::lock_guard lock(impl_->migration_mutex); callback = impl_->migration_callback; }
                if (callback) callback(event);
            });
    }
}

auto quic_transport::migration_manager() const
    -> std::shared_ptr<connection_migration_manager> {
    std::lock_guard lock(impl_->migration_mutex);
    return impl_->migration_manager_;
}

auto quic_transport::is_migration_available() const -> bool {
    if (!is_connected()) {
        return false;
    }

    std::lock_guard lock(impl_->migration_mutex);
    if (!impl_->migration_manager_) {
        return false;
    }

    return impl_->migration_manager_->is_migration_available();
}

auto quic_transport::current_network_path() const -> std::optional<network_path> {
    std::lock_guard lock(impl_->migration_mutex);
    if (!impl_->migration_manager_) {
        // Build path from current connection info
        if (impl_->remote_ep.has_value()) {
            network_path path;
            path.remote_address = impl_->remote_ep->host;
            path.remote_port = impl_->remote_ep->port;
            if (impl_->local_ep.has_value()) {
                path.local_address = impl_->local_ep->host;
                path.local_port = impl_->local_ep->port;
            }
            path.validated = true;
            path.created_at = std::chrono::steady_clock::now();
            return path;
        }
        return std::nullopt;
    }

    return impl_->migration_manager_->current_path();
}

auto quic_transport::migrate_to(const network_path& new_path)
    -> result<migration_result> {

    if (!is_connected()) {
        return unexpected{error{error_code::not_initialized,
            "Transport is not connected"}};
    }

    auto manager = migration_manager();
    if (!manager) {
        return unexpected{error{error_code::not_initialized,
            "Migration manager not configured"}};
    }

    FT_LOG_INFO(log_category::transfer,
        "Initiating migration to: " + new_path.to_string());

    auto result = manager->migrate_to_path(new_path);
    if (!result.has_value()) {
        FT_LOG_ERROR(log_category::transfer,
            "Migration failed: " + result.error().message);
        return result;
    }

    if (result.value().success) {
        // Update local endpoint if migration succeeded
        if (!new_path.local_address.empty()) {
            std::lock_guard lock(impl_->migration_mutex);
            endpoint new_local;
            new_local.host = new_path.local_address;
            new_local.port = new_path.local_port;
            impl_->local_ep = new_local;
        }

        FT_LOG_INFO(log_category::transfer,
            "Migration completed successfully in " +
            std::to_string(result.value().duration.count()) + "ms");
    }

    return result;
}

void quic_transport::on_migration_event(
    std::function<void(const migration_event_data&)> callback) {
    std::lock_guard lock(impl_->migration_mutex);
    impl_->migration_callback = std::move(callback);
}

auto quic_transport::get_migration_state() const
    -> ::kcenon::file_transfer::migration_state {
    std::lock_guard lock(impl_->migration_mutex);
    if (!impl_->migration_manager_) {
        return migration_state::idle;
    }
    return impl_->migration_manager_->state();
}

auto quic_transport::get_migration_statistics() const -> migration_statistics {
    std::lock_guard lock(impl_->migration_mutex);
    if (!impl_->migration_manager_) {
        return migration_statistics{};
    }
    return impl_->migration_manager_->get_statistics();
}

auto quic_transport::start_network_monitoring() -> result<void> {
    std::unique_lock lock(impl_->migration_mutex);
    if (!impl_->migration_manager_) {
        // Create a default migration manager if not set
        impl_->migration_manager_ = connection_migration_manager::create();

        // Set up event forwarding
        impl_->migration_manager_->on_migration_event(
            [this](const migration_event_data& event) {
                std::function<void(const migration_event_data&)> callback;
                { std::lock_guard lock(impl_->migration_mutex); callback = impl_->migration_callback; }
                if (callback) callback(event);
            });
    }

    // Set current path based on connection info
    if (is_connected() && impl_->remote_ep.has_value()) {
        network_path current_path;
        current_path.remote_address = impl_->remote_ep->host;
        current_path.remote_port = impl_->remote_ep->port;
        if (impl_->local_ep.has_value()) {
            current_path.local_address = impl_->local_ep->host;
            current_path.local_port = impl_->local_ep->port;
        }
        current_path.validated = true;
        current_path.created_at = std::chrono::steady_clock::now();
        impl_->migration_manager_->set_current_path(current_path);
    }

    auto manager = impl_->migration_manager_;
    lock.unlock();
    return manager->start_monitoring();
}

void quic_transport::stop_network_monitoring() {
    auto manager = migration_manager();
    if (manager) manager->stop_monitoring();
}

}  // namespace kcenon::file_transfer
