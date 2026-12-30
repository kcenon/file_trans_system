---
doc_id: "FTS-GUID-021"
doc_title: "Public transport selection"
doc_version: "1.1.0"
doc_date: "2026-12-31"
doc_status: "Released"
project: "file_trans_system"
category: "GUID"
---

# Public transport selection

Both public builders accept `with_transport(transfer_transport_config)`, a value
variant of `tcp_transport_config` and `quic_transport_config`. Existing callers
use TCP. Upload, download, listing, and lifecycle events share one FTS1 codec and
server runtime. `transport_name()` reports the instantiated adapter identity;
client `network_bytes()` reports bytes sent/received by that adapter, including
FTS1 frames and encrypted/compressed application payloads (not IP/TCP headers).

TCP connects only after the actual connected event and honors the configured
connection deadline. Event-delivery mode avoids retaining a duplicate receive
queue. The server listener wraps accepted TCP sessions behind `accepted_transport`.
The pinned listener API binds by port; the endpoint host does not constrain its
bind address. TCP socket-tuning options are retained by the component config but
are not forwarded by the pinned messaging API.

QUIC public selection is disabled by default (`FILE_TRANS_ENABLE_QUIC=OFF`) and
is rejected explicitly with no TCP fallback. Building `network_system` (`6cfb13a4`)
with OpenSSL 3.5+ (`-DKCENON_NETWORK_ENABLE_TLS=ON`) and configuring with
`-DFILE_TRANS_ENABLE_QUIC=ON` enables the public QUIC adapter backed by
`kcenon::network::facade::quic_facade::create_server` / `create_client`.

Both endpoints enforce `kcenon::network::transport_security::tls_strict(...)` by
default:
- `quic_listener` forwards PEM certificate chain, private key, optional CA bundle,
  bind address, and ALPN protocol list (`file-transfer/1` by default) to
  `quic_facade::create_server`, and routes session disconnect events by session ID.
- `quic_transport` forwards CA bundle, client certificate/key paths, SNI
  `server_name`, ALPN protocols, and handshake timeout to `quic_facade::create_client`,
  honors `std::stop_token` cancellation via `connect_cancellable`, flushes queued
  writes before `disconnect()`, and tracks `bytes_sent`/`bytes_received`.

Validated public QUIC behaviors (via `PublicTransportTest` and
`PublicTransportPolicyTest` under `-DFILE_TRANS_ENABLE_QUIC=ON`):
- Parameterized `UploadListDownloadUsesSelectedTransportAndPersistsExactBytes`
  executes identical 200 KB upload, directory listing, download, and SHA-256
  byte-parity checks over both `"tcp"` and `"quic"` with matching peer configs.
- `QuicRejectsUntrustedCertificate`, `QuicRejectsMismatchedSni`, and
  `QuicRejectsMismatchedAlpn` verify strict TLS/SNI/ALPN rejection without fallback.
- `QuicHandshakeTimeoutCanBeRepeatedAndDestroyedSafely` and
  `QuicConnectCancellationAbortsPromptly` verify deterministic handshake timeouts,
  `std::stop_token` cancellation, and safe teardown.
- `QuicCleanShutdownDuringActiveConnection` verifies clean server/client shutdown.
- Standalone `0-RTT` server early data and connection migration remain scoped
  separately from the public `file_transfer_client`/`file_transfer_server` contract.

Build and run with QUIC enabled in an isolated OpenSSL 3.5+ environment:

```sh
python3 tools/bootstrap_dependencies.py --build-directory build-quic --enable-quic --openssl-root /opt/openssl-3.5
python3 tools/ci_build.py --build build-quic --dependency-build build-quic --quic --openssl-root /opt/openssl-3.5
LD_LIBRARY_PATH=/opt/openssl-3.5/lib python3 tools/run_ci_tests.py --build build-quic --artifacts build-quic/test-results
```

Default TCP validation uses the identical upload/list/download hash test,
unsupported-QUIC selection tests, failed-connect deadline tests, and existing
public protocol/encryption regressions. Certificates under `tests/test_data/quic`
are generated public fixtures, not operational credentials.
