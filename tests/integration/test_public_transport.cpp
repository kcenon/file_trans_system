#include "protocol_peer.h"
#include <kcenon/network/facade/udp_facade.h>
#include <kcenon/file_transfer/client/file_transfer_client.h>
#include <kcenon/file_transfer/server/file_transfer_server.h>
#include <kcenon/file_transfer/transport/quic_transport.h>
#include <fstream>
#include <stop_token>
#include <thread>
namespace kcenon::file_transfer::test {
namespace {
inline auto available_quic_port() -> uint16_t {
    kcenon::network::facade::udp_facade::server_config cfg{};
    cfg.bind_address = "127.0.0.1";
    cfg.port = 0;
    auto srv = kcenon::network::facade::udp_facade::create_server(cfg);
    if (!srv.is_ok()) throw std::runtime_error(srv.error().message);
    auto st = srv.value()->start(0);
    if (!st.is_ok()) throw std::runtime_error(st.error().message);
    const auto port = srv.value()->bound_port();
    (void)srv.value()->stop();
    return port;
}
} // namespace
class PublicTransportTest : public ::testing::TestWithParam<bool> {};
TEST_P(PublicTransportTest, UploadListDownloadUsesSelectedTransportAndPersistsExactBytes) {
    auto root = std::filesystem::temp_directory_path() / ("fts-transport-" + transfer_id::generate().to_string());
    struct cleanup { std::filesystem::path path; ~cleanup() { std::error_code ec; std::filesystem::remove_all(path, ec); } } cleanup{root};
    auto server_builder = file_transfer_server::builder().with_storage_directory(root / "server");
    auto client_builder = file_transfer_client::builder().with_connect_timeout(1500ms).with_transfer_timeout(3s);
    if (GetParam()) {
        auto data = std::filesystem::path(FILE_TRANS_TEST_DATA_DIR) / "quic";
        quic_transport_config server_config; server_config.enable_0rtt=false;
        server_config.cert_path=(data / "server-cert.pem").string(); server_config.key_path=(data / "server-key.pem").string();
        server_builder.with_transport(server_config);
        quic_transport_config client_config; client_config.enable_0rtt=false; client_config.ca_path=server_config.cert_path;
        client_config.server_name="localhost"; client_builder.with_transport(client_config);
    }
    auto built = server_builder.build(); ASSERT_TRUE(built) << built.error().message; auto& server=built.value();
    auto port=GetParam() ? available_quic_port() : available_port(); ASSERT_TRUE(server.start({"127.0.0.1",port}));
    auto c=client_builder.build(); ASSERT_TRUE(c); auto& client=c.value();
    auto connected=client.connect({"127.0.0.1",port}); ASSERT_TRUE(connected) << connected.error().message;
    EXPECT_EQ(client.transport_name(), GetParam() ? "quic" : "tcp"); EXPECT_EQ(server.transport_name(), client.transport_name());
    auto source=root / "source"; { std::ofstream f(source,std::ios::binary); for(int i=0;i<200000;++i) f.put(static_cast<char>(i%251)); }
    auto up=client.upload_file(source,"data"); ASSERT_TRUE(up); auto uploaded=up.value().wait_for(5s);
    ASSERT_TRUE(uploaded); ASSERT_TRUE(uploaded.value().success) << uploaded.value().error_message.value_or("");
    auto listed=client.list_files(); ASSERT_TRUE(listed); ASSERT_EQ(listed.value().size(),1); EXPECT_EQ(listed.value()[0].filename,"data");
    auto down=client.download_file("data",root / "download"); ASSERT_TRUE(down); auto downloaded=down.value().wait_for(5s);
    ASSERT_TRUE(downloaded); ASSERT_TRUE(downloaded.value().success) << downloaded.value().error_message.value_or("");
    EXPECT_EQ(checksum::sha256_file(source).value(),checksum::sha256_file(root / "server/data").value());
    EXPECT_EQ(checksum::sha256_file(source).value(),checksum::sha256_file(root / "download").value());
    auto bytes=client.network_bytes(); EXPECT_GT(bytes.first,0); EXPECT_GT(bytes.second,0);
    EXPECT_TRUE(client.disconnect()); EXPECT_TRUE(server.stop());
}
INSTANTIATE_TEST_SUITE_P(Tcp,PublicTransportTest,::testing::Values(false));
#ifdef FILE_TRANS_ENABLE_QUIC
INSTANTIATE_TEST_SUITE_P(Quic,PublicTransportTest,::testing::Values(true));
TEST(PublicTransportPolicyTest, QuicHandshakeTimeoutCanBeRepeatedAndDestroyedSafely) {
    // A bound UDP endpoint that never answers makes the deadline deterministic.
    kcenon::network::facade::udp_facade::server_config udp_cfg{};
    udp_cfg.bind_address = "127.0.0.1";
    udp_cfg.port = 0;
    udp_cfg.auto_start = true;
    auto silent_peer = kcenon::network::facade::udp_facade::create_server(udp_cfg);
    ASSERT_TRUE(silent_peer.is_ok());
    ASSERT_TRUE(silent_peer.value()->start(0).is_ok());
    auto port = silent_peer.value()->bound_port();
    for (int attempt = 0; attempt < 3; ++attempt) {
        quic_transport_config config; config.enable_0rtt = false;
        auto built = file_transfer_client::builder().with_transport(config)
            .with_connect_timeout(100ms).build();
        ASSERT_TRUE(built);
        auto start = std::chrono::steady_clock::now();
        EXPECT_FALSE(built.value().connect({"127.0.0.1", port}));
        EXPECT_FALSE(built.value().is_connected());
        EXPECT_LT(std::chrono::steady_clock::now() - start, 2s);
        EXPECT_TRUE(built.value().disconnect());
    }
}

TEST(PublicTransportPolicyTest, QuicRejectsUntrustedCertificate) {
    auto root = std::filesystem::temp_directory_path() / ("fts-quic-untrusted-" + transfer_id::generate().to_string());
    struct cleanup { std::filesystem::path path; ~cleanup() { std::error_code ec; std::filesystem::remove_all(path, ec); } } cleanup{root};
    auto data = std::filesystem::path(FILE_TRANS_TEST_DATA_DIR) / "quic";
    quic_transport_config server_config; server_config.enable_0rtt = false;
    server_config.cert_path = (data / "server-cert.pem").string();
    server_config.key_path = (data / "server-key.pem").string();
    auto built_srv = file_transfer_server::builder()
        .with_storage_directory(root / "server")
        .with_transport(server_config)
        .build();
    ASSERT_TRUE(built_srv) << built_srv.error().message;
    auto port = available_quic_port();
    ASSERT_TRUE(built_srv.value().start({"127.0.0.1", port}));

    // No ca_path provided -> tls_strict rejects self-signed server certificate.
    quic_transport_config client_config; client_config.enable_0rtt = false;
    client_config.server_name = "localhost";
    auto built_cli = file_transfer_client::builder()
        .with_transport(client_config)
        .with_connect_timeout(1500ms)
        .build();
    ASSERT_TRUE(built_cli);
    auto conn = built_cli.value().connect({"127.0.0.1", port});
    EXPECT_FALSE(conn);
    EXPECT_FALSE(built_cli.value().is_connected());
    EXPECT_TRUE(built_cli.value().disconnect());
    EXPECT_TRUE(built_srv.value().stop());
}

TEST(PublicTransportPolicyTest, QuicRejectsMismatchedSni) {
    auto root = std::filesystem::temp_directory_path() / ("fts-quic-sni-" + transfer_id::generate().to_string());
    struct cleanup { std::filesystem::path path; ~cleanup() { std::error_code ec; std::filesystem::remove_all(path, ec); } } cleanup{root};
    auto data = std::filesystem::path(FILE_TRANS_TEST_DATA_DIR) / "quic";
    quic_transport_config server_config; server_config.enable_0rtt = false;
    server_config.cert_path = (data / "server-cert.pem").string();
    server_config.key_path = (data / "server-key.pem").string();
    auto built_srv = file_transfer_server::builder()
        .with_storage_directory(root / "server")
        .with_transport(server_config)
        .build();
    ASSERT_TRUE(built_srv);
    auto port = available_quic_port();
    ASSERT_TRUE(built_srv.value().start({"127.0.0.1", port}));

    quic_transport_config client_config; client_config.enable_0rtt = false;
    client_config.ca_path = server_config.cert_path;
    client_config.server_name = "mismatched.invalid";
    auto built_cli = file_transfer_client::builder()
        .with_transport(client_config)
        .with_connect_timeout(1500ms)
        .build();
    ASSERT_TRUE(built_cli);
    EXPECT_FALSE(built_cli.value().connect({"127.0.0.1", port}));
    EXPECT_FALSE(built_cli.value().is_connected());
    EXPECT_TRUE(built_cli.value().disconnect());
    EXPECT_TRUE(built_srv.value().stop());
}

TEST(PublicTransportPolicyTest, QuicRejectsMismatchedAlpn) {
    auto root = std::filesystem::temp_directory_path() / ("fts-quic-alpn-" + transfer_id::generate().to_string());
    struct cleanup { std::filesystem::path path; ~cleanup() { std::error_code ec; std::filesystem::remove_all(path, ec); } } cleanup{root};
    auto data = std::filesystem::path(FILE_TRANS_TEST_DATA_DIR) / "quic";
    quic_transport_config server_config; server_config.enable_0rtt = false;
    server_config.alpn = "file-transfer/1";
    server_config.cert_path = (data / "server-cert.pem").string();
    server_config.key_path = (data / "server-key.pem").string();
    auto built_srv = file_transfer_server::builder()
        .with_storage_directory(root / "server")
        .with_transport(server_config)
        .build();
    ASSERT_TRUE(built_srv);
    auto port = available_quic_port();
    ASSERT_TRUE(built_srv.value().start({"127.0.0.1", port}));

    quic_transport_config client_config; client_config.enable_0rtt = false;
    client_config.alpn = "unsupported-proto/99";
    client_config.ca_path = server_config.cert_path;
    client_config.server_name = "localhost";
    auto built_cli = file_transfer_client::builder()
        .with_transport(client_config)
        .with_connect_timeout(1500ms)
        .build();
    ASSERT_TRUE(built_cli);
    EXPECT_FALSE(built_cli.value().connect({"127.0.0.1", port}));
    EXPECT_FALSE(built_cli.value().is_connected());
    EXPECT_TRUE(built_cli.value().disconnect());
    EXPECT_TRUE(built_srv.value().stop());
}

TEST(PublicTransportPolicyTest, QuicConnectCancellationAbortsPromptly) {
    kcenon::network::facade::udp_facade::server_config udp_cfg{};
    udp_cfg.bind_address = "127.0.0.1";
    udp_cfg.port = 0;
    auto silent_peer = kcenon::network::facade::udp_facade::create_server(udp_cfg);
    ASSERT_TRUE(silent_peer.is_ok());
    ASSERT_TRUE(silent_peer.value()->start(0).is_ok());
    const auto port = silent_peer.value()->bound_port();

    quic_transport_config cfg; cfg.enable_0rtt = false;
    auto transport = quic_transport::create(cfg);
    ASSERT_NE(transport, nullptr);

    std::stop_source stop_src;
    std::jthread canceller([&](std::stop_token) {
        std::this_thread::sleep_for(100ms);
        stop_src.request_stop();
    });

    const auto start = std::chrono::steady_clock::now();
    auto res = transport->connect_cancellable({"127.0.0.1", port}, 5000ms, stop_src.get_token());
    EXPECT_FALSE(res.has_value());
    EXPECT_LT(std::chrono::steady_clock::now() - start, 1500ms);
    EXPECT_FALSE(transport->is_connected());
    EXPECT_TRUE(transport->disconnect());
}

TEST(PublicTransportPolicyTest, QuicCleanShutdownDuringActiveConnection) {
    auto root = std::filesystem::temp_directory_path() / ("fts-quic-shutdown-" + transfer_id::generate().to_string());
    struct cleanup { std::filesystem::path path; ~cleanup() { std::error_code ec; std::filesystem::remove_all(path, ec); } } cleanup{root};
    auto data = std::filesystem::path(FILE_TRANS_TEST_DATA_DIR) / "quic";
    quic_transport_config server_config; server_config.enable_0rtt = false;
    server_config.cert_path = (data / "server-cert.pem").string();
    server_config.key_path = (data / "server-key.pem").string();
    auto built_srv = file_transfer_server::builder()
        .with_storage_directory(root / "server")
        .with_transport(server_config)
        .build();
    ASSERT_TRUE(built_srv);
    auto port = available_quic_port();
    ASSERT_TRUE(built_srv.value().start({"127.0.0.1", port}));

    quic_transport_config client_config; client_config.enable_0rtt = false;
    client_config.ca_path = server_config.cert_path;
    client_config.server_name = "localhost";
    auto built_cli = file_transfer_client::builder()
        .with_transport(client_config)
        .with_connect_timeout(1500ms)
        .with_transfer_timeout(3s)
        .build();
    ASSERT_TRUE(built_cli);
    ASSERT_TRUE(built_cli.value().connect({"127.0.0.1", port}));
    EXPECT_TRUE(built_cli.value().is_connected());
    ASSERT_TRUE(built_cli.value().list_files());

    // Stop server while client is connected, then verify client disconnects cleanly.
    EXPECT_TRUE(built_srv.value().stop());
    EXPECT_TRUE(built_cli.value().disconnect());
    EXPECT_FALSE(built_cli.value().is_connected());
}

#else
TEST(PublicTransportPolicyTest, DisabledQuicCannotSilentlyOpenTcp) {
    EXPECT_FALSE(file_transfer_client::builder().with_transport(quic_transport_config{}).build());
    EXPECT_FALSE(file_transfer_server::builder().with_storage_directory(std::filesystem::temp_directory_path()).with_transport(quic_transport_config{}).build());
}
#endif
TEST(PublicTransportPolicyTest, UnavailableTcpPeerFailsWithinDeadline) {
    auto built=file_transfer_client::builder().with_connect_timeout(100ms).build(); ASSERT_TRUE(built);
    auto start=std::chrono::steady_clock::now(); EXPECT_FALSE(built.value().connect({"127.0.0.1",available_port()}));
    EXPECT_LT(std::chrono::steady_clock::now()-start,2s); EXPECT_FALSE(built.value().is_connected());
}
} // namespace kcenon::file_transfer::test
