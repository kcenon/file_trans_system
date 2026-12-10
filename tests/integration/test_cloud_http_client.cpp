#include <gtest/gtest.h>
#include <kcenon/file_transfer/cloud/cloud_http_client.h>
#include "scripted_http_peer.h"

#include <future>
#include <string>

namespace kcenon::file_transfer {
namespace {

// One real HTTP exchange backed by scripted_http_peer (network_system v1.0.0).
class http_peer {
public:
    http_peer(int status, const std::string& response_body)
        : peer_(std::make_unique<test::scripted_http_peer>(
              std::vector<test::http_reply>{
                  {status, response_body, {{"X-Request-Id", "loopback"}}}})),
          received_(request_.get_future()) {
        watcher_ = std::thread([this] {
            try {
                auto reqs = peer_->received().get();
                if (!reqs.empty()) {
                    request_.set_value({reqs[0].headers, reqs[0].body});
                } else {
                    request_.set_value({"", ""});
                }
            } catch (...) {
            }
        });
    }

    ~http_peer() {
        if (peer_) {
            peer_->stop();
        }
        if (watcher_.joinable()) {
            watcher_.join();
        }
        peer_.reset();
    }

    std::string url() const { return peer_->endpoint() + "/object"; }
    std::future<std::pair<std::string, std::string>>& received() { return received_; }

private:
    std::unique_ptr<test::scripted_http_peer> peer_;
    std::promise<std::pair<std::string, std::string>> request_;
    std::future<std::pair<std::string, std::string>> received_;
    std::thread watcher_;
};

TEST(CloudHttpLoopbackTest, AllVerbsPreserveWireBodiesHeadersAndStatus) {
    const std::string payload("binary\0\xff\r\n", 10);
    const std::vector<uint8_t> binary(payload.begin(), payload.end());
    auto client = make_cloud_http_client(std::chrono::milliseconds(1500));
    ASSERT_TRUE(client->is_available());
    const std::map<std::string, std::string> headers{{"X-Test-Token", "test-token"}};
    for (const std::string verb : {"GET", "POST", "POST-binary", "PUT", "PUT-binary", "DELETE", "HEAD"}) {
        SCOPED_TRACE(verb);
        const std::string reply = verb == "HEAD" ? "" : payload;
        http_peer peer(verb == "DELETE" ? 403 : 200, reply);
        auto response = [&]() -> result<http_response_base> {
            if (verb == "GET") return client->get(peer.url(), {{"key", "space + &"}}, headers);
            if (verb == "POST") return client->post(peer.url(), payload, headers);
            if (verb == "POST-binary") return client->post(peer.url(), binary, headers);
            if (verb == "PUT") return client->put(peer.url(), payload, headers);
            if (verb == "PUT-binary") return client->put(peer.url(), binary, headers);
            if (verb == "DELETE") return client->del(peer.url(), headers);
            return client->head(peer.url(), headers);
        }();
        ASSERT_TRUE(response) << response.error().message;
        EXPECT_EQ(response.value().status_code, verb == "DELETE" ? 403 : 200);
        EXPECT_EQ(response.value().body, std::vector<uint8_t>(reply.begin(), reply.end()));
        EXPECT_EQ(response.value().headers.at("X-Request-Id"), "loopback");
        ASSERT_EQ(peer.received().wait_for(std::chrono::seconds(2)), std::future_status::ready);
        const auto [request_headers, body] = peer.received().get();
        const auto method = verb.substr(0, verb.find('-'));
        EXPECT_TRUE(request_headers.starts_with(method + " /object"));
        EXPECT_NE(request_headers.find("X-Test-Token: test-token\r\n"), std::string::npos);
        if (verb == "GET") EXPECT_NE(request_headers.find("key=space%20%2B%20%26"), std::string::npos);
        EXPECT_EQ(body, method == "POST" || method == "PUT" ? payload : "");
    }
}

TEST(CloudHttpLoopbackTest, ConnectionFailuresPropagateForEveryVerbAndRetriesAreBounded) {
    kcenon::network::facade::tcp_server_config probe_cfg{};
    probe_cfg.bind_address = "127.0.0.1";
    probe_cfg.port = 0;
    auto probe = kcenon::network::facade::tcp_facade::create_server(probe_cfg);
    ASSERT_TRUE(probe.is_ok());
    ASSERT_TRUE(probe.value()->start(0).is_ok());
    const auto closed_port = probe.value()->bound_port();
    (void)probe.value()->stop();
    const auto url = "http://127.0.0.1:" + std::to_string(closed_port) + "/object";
    cloud_http_client client(std::chrono::milliseconds(200));
    EXPECT_FALSE(client.get(url, {}, {}));
    EXPECT_FALSE(client.post(url, std::string("data"), {}));
    EXPECT_FALSE(client.post(url, std::vector<uint8_t>{0, 255}, {}));
    EXPECT_FALSE(client.put(url, std::string("data"), {}));
    EXPECT_FALSE(client.put(url, std::vector<uint8_t>{0, 255}, {}));
    EXPECT_FALSE(client.del(url, {}));
    EXPECT_FALSE(client.head(url, {}));

    cloud_retry_policy retry;
    retry.max_attempts = 3;
    retry.initial_delay = retry.max_delay = std::chrono::milliseconds(1);
    retry.use_jitter = false;
    int attempts = 0;
    auto failed = client.execute_with_retry([&] { ++attempts; return client.get(url, {}, {}); }, retry);
    EXPECT_FALSE(failed);
    EXPECT_EQ(attempts, 3);

    http_peer peer(200, "recovered");
    attempts = 0;
    auto recovered = client.execute_with_retry([&] {
        return client.get(++attempts == 1 ? url : peer.url(), {}, {});
    }, retry);
    ASSERT_TRUE(recovered);
    EXPECT_EQ(attempts, 2);
    EXPECT_EQ(recovered.value().body, (std::vector<uint8_t>{'r','e','c','o','v','e','r','e','d'}));
}

}  // namespace
}  // namespace kcenon::file_transfer
