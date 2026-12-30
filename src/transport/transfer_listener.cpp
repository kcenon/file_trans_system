#include <kcenon/file_transfer/transport/transfer_listener.h>
#include <kcenon/network/core/messaging_server.h>
#include <kcenon/network/facade/quic_facade.h>
#include <kcenon/network/session/messaging_session.h>
#include <kcenon/network/transport_security.h>
#include <map>
#include <mutex>
namespace kcenon::file_transfer {
namespace {
template<class T> auto converted(T r) -> result<void> {
    if (r.is_err()) return unexpected{error{error_code::connection_failed, r.error().message}};
    return {};
}
class tcp_connection final : public accepted_transport {
    std::shared_ptr<network::interfaces::i_session> session_;
    std::function<void()> cleanup_;
public:
    tcp_connection(std::shared_ptr<network::interfaces::i_session> session, std::function<void()> cleanup)
        : session_(std::move(session)), cleanup_(std::move(cleanup)) {}
    auto send(std::vector<uint8_t> bytes) -> result<void> override { return converted(session_->send(std::move(bytes))); }
    void close() override { session_->close(); }
    void on_receive(std::function<void(const std::vector<uint8_t>&)> cb) override { session_->set_receive_callback(std::move(cb)); }
    void on_disconnect(std::function<void()> cb) override { session_->set_disconnection_callback([cb=std::move(cb), cleanup=cleanup_](const std::string&) { cb(); cleanup(); }); }
};
class tcp_listener final : public transfer_listener {
    std::shared_ptr<network::core::messaging_server> server_ = std::make_shared<network::core::messaging_server>("fts-tcp");
    std::function<void(std::shared_ptr<accepted_transport>)> callback_;
    std::mutex mutex_;
    std::map<void*, std::shared_ptr<accepted_transport>> connections_;
public:
    ~tcp_listener() override { (void)stop(); }
    void on_accept(std::function<void(std::shared_ptr<accepted_transport>)> cb) override { callback_=std::move(cb); }
    auto type() const -> std::string override { return "tcp"; }
    auto start(const endpoint& endpoint) -> result<void> override {
        server_->set_connection_callback([this](auto session) {
            auto connection=std::make_shared<tcp_connection>(session, [this, id=session.get()] {
                std::shared_ptr<accepted_transport> removed;
                { std::lock_guard lock(mutex_); auto it=connections_.find(id); if(it!=connections_.end()) { removed=std::move(it->second); connections_.erase(it); } }
            });
            { std::lock_guard lock(mutex_); connections_[session.get()]=connection; }
            callback_(std::move(connection));
        });
        return converted(server_->start_server(endpoint.port));
    }
    auto stop() -> result<void> override {
        decltype(connections_) connections;
        { std::lock_guard lock(mutex_); connections.swap(connections_); }
        for(auto& [_, connection] : connections) connection->close();
        connections.clear();
        return converted(server_->stop_server());
    }
};
class quic_connection final : public accepted_transport {
    std::shared_ptr<network::interfaces::i_session> session_;
    std::mutex cb_mutex_;
    std::function<void()> disconnected_;
public:
    explicit quic_connection(std::shared_ptr<network::interfaces::i_session> session)
        : session_(std::move(session)) {}
    auto send(std::vector<uint8_t> bytes) -> result<void> override {
        return converted(session_->send(std::move(bytes)));
    }
    void close() override { session_->close(); }
    void on_receive(std::function<void(const std::vector<uint8_t>&)> cb) override {
        session_->set_receive_callback(std::move(cb));
    }
    void on_disconnect(std::function<void()> cb) override {
        std::lock_guard lock(cb_mutex_);
        disconnected_ = std::move(cb);
    }
    void disconnected() {
        std::function<void()> cb;
        {
            std::lock_guard lock(cb_mutex_);
            cb = disconnected_;
        }
        if (cb) cb();
    }
};
class quic_listener final : public transfer_listener {
    quic_transport_config config_;
    std::shared_ptr<network::interfaces::i_protocol_server> server_;
    std::function<void(std::shared_ptr<accepted_transport>)> callback_;
    std::mutex mutex_;
    std::map<std::string, std::shared_ptr<quic_connection>> connections_;
public:
    explicit quic_listener(quic_transport_config config) : config_(std::move(config)) {}
    ~quic_listener() override { (void)stop(); }
    void on_accept(std::function<void(std::shared_ptr<accepted_transport>)> cb) override { callback_=std::move(cb); }
    auto type() const -> std::string override { return "quic"; }
    auto start(const endpoint& endpoint) -> result<void> override {
#ifndef FILE_TRANS_ENABLE_QUIC
        (void)endpoint; return unexpected{error{error_code::invalid_configuration, "QUIC transport is disabled"}};
#else
        if (!config_.cert_path || !config_.key_path || config_.cert_path->empty() || config_.key_path->empty()) {
            return unexpected{error{error_code::invalid_configuration, "QUIC server requires certificate and key files"}};
        }
        network::facade::quic_facade::server_config cfg{};
        cfg.server_id = "fts-quic";
        cfg.bind_address = (endpoint.host == "localhost") ? "127.0.0.1" : endpoint.host;
        cfg.port = endpoint.port;
        cfg.max_connections = 1024;

        network::tls_policy_config pol{};
        pol.cert_chain_path = *config_.cert_path;
        pol.private_key_path = *config_.key_path;
        if (config_.ca_path && !config_.ca_path->empty()) {
            pol.ca_bundle_path = *config_.ca_path;
        }
        if (!config_.alpn.empty()) {
            pol.alpn_protocols = {config_.alpn};
            cfg.alpn_protocols = {config_.alpn};
        }
        cfg.security = network::transport_security::tls_strict(std::move(pol));

        auto created = network::facade::quic_facade::create_server(cfg);
        if (created.is_err()) {
            return converted(created);
        }
        auto server = std::move(created.value());
        server->set_connection_callback([this](std::shared_ptr<network::interfaces::i_session> session) {
            if (!session) return;
            auto connection = std::make_shared<quic_connection>(session);
            {
                std::lock_guard lock(mutex_);
                connections_[session->id()] = connection;
            }
            if (callback_) {
                callback_(std::move(connection));
            }
        });
        server->set_disconnection_callback([this](const std::string& session_id) {
            std::shared_ptr<quic_connection> connection;
            {
                std::lock_guard lock(mutex_);
                auto it = connections_.find(session_id);
                if (it != connections_.end()) {
                    connection = std::move(it->second);
                    connections_.erase(it);
                }
            }
            if (connection) {
                connection->disconnected();
            }
        });
        auto started = server->start(endpoint.port);
        if (started.is_err()) {
            return converted(started);
        }
        server_ = std::move(server);
        return {};
#endif
    }
    auto stop() -> result<void> override {
        decltype(connections_) connections;
        {
            std::lock_guard lock(mutex_);
            connections.swap(connections_);
        }
        for (auto& [_, connection] : connections) connection->close();
        connections.clear();
        if (!server_) return {};
        auto stopped = server_->stop();
        server_->wait_for_stop();
        server_.reset();
        return converted(stopped);
    }
};
} // namespace
auto transfer_listener::create(const transfer_transport_config& config) -> std::unique_ptr<transfer_listener> {
    if(auto quic=std::get_if<quic_transport_config>(&config)) return std::make_unique<quic_listener>(*quic);
    return std::make_unique<tcp_listener>();
}
} // namespace kcenon::file_transfer
