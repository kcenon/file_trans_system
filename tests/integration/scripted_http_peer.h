#pragma once
#include <kcenon/network/facade/tcp_facade.h>
#include <kcenon/network/interfaces/i_protocol_server.h>
#include <kcenon/network/interfaces/i_session.h>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace kcenon::file_transfer::test {
struct http_reply {
    int status;
    std::string body;
    std::map<std::string, std::string> headers;
};
struct http_request { std::string headers, body; };

// Bounded real HTTP exchanges backed by network_system v1.0.0 tcp_facade.
class scripted_http_peer {
public:
    explicit scripted_http_peer(std::vector<http_reply> replies)
        : replies_(std::move(replies)), received_(promise_.get_future()) {
        kcenon::network::facade::tcp_server_config cfg{};
        cfg.bind_address = "127.0.0.1";
        cfg.port = 0;
        auto srv = kcenon::network::facade::tcp_facade::create_server(cfg);
        if (!srv.is_ok()) {
            throw std::runtime_error(srv.error().message);
        }
        server_ = std::move(srv.value());
        server_->set_connection_callback(
            [this](std::shared_ptr<kcenon::network::interfaces::i_session> session) {
                if (!session) return;
                auto buf = std::make_shared<std::string>();
                auto responded = std::make_shared<bool>(false);
                session->set_receive_callback([this, session, buf, responded](const std::vector<uint8_t>& chunk) {
                    if (*responded) return;
                    buf->append(reinterpret_cast<const char*>(chunk.data()), chunk.size());
                    const auto sep = buf->find("\r\n\r\n");
                    if (sep == std::string::npos) return;
                    const std::string hdrs = buf->substr(0, sep + 4);
                    std::istringstream lines(hdrs);
                    std::string line;
                    std::size_t length = 0;
                    while (std::getline(lines, line)) {
                        if (line.starts_with("Content-Length: ")) {
                            length = std::stoul(line.substr(16));
                        }
                    }
                    if (length > 64 * 1024) return;
                    if (buf->size() < sep + 4 + length) return;

                    *responded = true;
                    http_request req{hdrs, buf->substr(sep + 4, length)};
                    http_reply reply{};
                    bool finished = false;
                    std::vector<http_request> all_requests;
                    {
                        std::lock_guard lock(mu_);
                        if (next_ >= replies_.size()) return;
                        requests_.push_back(std::move(req));
                        reply = replies_.at(next_++);
                        if (next_ == replies_.size() && !promise_set_) {
                            promise_set_ = true;
                            finished = true;
                            all_requests = requests_;
                        }
                    }
                    reply.headers.try_emplace("Content-Length", std::to_string(reply.body.size()));
                    reply.headers["Connection"] = "close";
                    std::string wire = "HTTP/1.1 " + std::to_string(reply.status) + " Test\r\n";
                    for (const auto& [k, v] : reply.headers) {
                        wire += k + ": " + v + "\r\n";
                    }
                    wire += "\r\n" + reply.body;
                    (void)session->send(std::vector<uint8_t>(wire.begin(), wire.end()));
                    session->close();
                    if (finished) {
                        promise_.set_value(std::move(all_requests));
                    }
                });
            });
        auto st = server_->start(0);
        if (!st.is_ok()) {
            throw std::runtime_error(st.error().message);
        }
        port_ = server_->bound_port();
    }

    void stop() {
        if (server_) {
            (void)server_->stop();
            server_->wait_for_stop();
        }
        std::lock_guard lock(mu_);
        if (!promise_set_) {
            promise_set_ = true;
            promise_.set_value(requests_);
        }
    }

    ~scripted_http_peer() {
        stop();
    }

    std::string endpoint() const {
        return "http://127.0.0.1:" + std::to_string(port_);
    }

    std::future<std::vector<http_request>>& received() { return received_; }

private:
    std::shared_ptr<kcenon::network::interfaces::i_protocol_server> server_;
    uint16_t port_{0};
    std::mutex mu_;
    std::vector<http_reply> replies_;
    std::vector<http_request> requests_;
    std::size_t next_{0};
    bool promise_set_{false};
    std::promise<std::vector<http_request>> promise_;
    std::future<std::vector<http_request>> received_;
};
} // namespace kcenon::file_transfer::test
