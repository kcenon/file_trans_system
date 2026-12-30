# file_trans_system

**Status: active** | **Source version:** 2.0.0-beta.1 (no tagged release published yet)

[![CI](https://github.com/kcenon/file_trans_system/actions/workflows/ci.yml/badge.svg)](https://github.com/kcenon/file_trans_system/actions/workflows/ci.yml)
[![Coverage](https://github.com/kcenon/file_trans_system/actions/workflows/coverage.yml/badge.svg)](https://github.com/kcenon/file_trans_system/actions/workflows/coverage.yml)
[![Sanitizers](https://github.com/kcenon/file_trans_system/actions/workflows/sanitizers.yml/badge.svg)](https://github.com/kcenon/file_trans_system/actions/workflows/sanitizers.yml)

> **Language:** **English** | [한국어](README.kr.md)

## Overview

`file_trans_system` is a C++20 client-server file transfer library in the [kcenon](https://github.com/kcenon) ecosystem supporting chunked TCP transfers over Zero-Asio `network_system`, sliding-window pipelining (`#207`), persistent `detail::random_access_file` I/O with `.fts-staging-<id>` atomic commit (`#208`), pre-reserved codec frame views (`#209`), adaptive LZ4 compression, CRC32/SHA-256 verification, optional AES-256-GCM chunk encryption, resume checkpoints, bandwidth throttling, quotas, and S3/GCS/Azure cloud storage adapters.

- [Requirement status and remaining work](docs/IMPLEMENTATION_STATUS.md)
- [Performance benchmarks](docs/BENCHMARKS.md) and [loopback baseline](docs/performance/BASELINE.md)
- [Executed tests and regression gates](docs/validation/REGRESSION_GATES.md)

## Features & Scope

- **Zero-Asio TCP & Sliding-Window Pipeline**: `file_transfer_client` and `file_transfer_server` support configurable `pipeline_window` (default `16`, range `[1, 64]`), `768 KiB` per-connection in-flight wire-byte bounds, and a multi-worker `kcenon::thread::thread_pool` server pipeline. QUIC remains experimental and disabled by default (`FILE_TRANS_ENABLE_QUIC=OFF`).
- **Persistent I/O & Integrity**: Open handles per transfer (`detail::random_access_file`), `.fts-staging-<id>` atomic commits (`commit_file()`), adaptive LZ4 compression, per-chunk CRC32, and incremental SHA-256 verification (`sha256_hasher`).
- **Chunk Encryption & Security**: Optional AES-256-GCM chunk encryption with configured shared secrets (`FILE_TRANS_ENABLE_ENCRYPTION=ON`), plus `protocol_codec` libFuzzer target and diagnostic soak CI.
- **Recovery & Cloud Adapters**: Disconnect-driven reconnect, durable checkpoints, completion-driven batches, `std::stop_token`-interruptible throttling, quotas, S3 (validated against local MinIO), and GCS signing vectors (live cloud endpoints remain unverified in CI).

> **Security / Transport Default Notice:** The default `file_transfer_server` TCP listener uses plaintext TCP unless TLS transport or AES-256-GCM chunk encryption is explicitly configured. Shared-secret chunk encryption does not replace TLS 1.3 transport authentication; bind to loopback or an isolated network during local testing and enable transport security for non-loopback deployments.

## Architecture & Ecosystem Integration

`file_trans_system` sits at **Tier 5** of the 14-repository kcenon C++20 ecosystem, building on `common_system` (Tier 0), `thread_system` and `container_system` (Tier 1), Zero-Asio `network_system` (Tier 4), and optional `logger_system` (Tier 2, enabled by default).

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/assets/diagrams/ecosystem-self-dark.svg">
  <img src="docs/assets/diagrams/ecosystem-self.svg" alt="kcenon ecosystem topology highlighting file_trans_system">
</picture>

See [docs/architecture.md](docs/architecture.md), [docs/ECOSYSTEM.md](docs/ECOSYSTEM.md), and the [kcenon Ecosystem Overview](https://github.com/kcenon/common_system/blob/main/docs/ECOSYSTEM_OVERVIEW.md).

## Getting Started

### Requirements

| Dependency | Version | Required | Notes |
|------------|---------|----------|-------|
| C++20 Compiler | GCC 11+ / Clang 14+ / Apple Clang 21+ (Xcode 26) / MSVC 2022+ | Yes | C++20 `std::jthread` + `std::stop_token` verified by CMake |
| CMake | 3.20+ | Yes | Build system |
| `libcurl` (`CURL`) | system / vcpkg | Yes | Required (`find_package(CURL REQUIRED)`) |
| OpenSSL | 3.5+ | Yes | Required for encryption and pinned `network_system` TLS |
| `common_system`, `thread_system`, `container_system`, `network_system` | pinned in `cmake/dependency-revisions.json` | Yes | Required ecosystem modules (`thread_pool`, `Result<T>`, Zero-Asio) |
| `logger_system` | pinned in `cmake/dependency-revisions.json` | Optional (ON by default) | Structured async logging (`KCENON_WITH_LOGGER_SYSTEM=ON`) |
| LZ4 | system / vcpkg | Optional (ON by default) | Adaptive compression (`FILE_TRANS_ENABLE_LZ4=ON`) |

### Building from Source

```bash
git clone https://github.com/kcenon/file_trans_system.git
cd file_trans_system
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

### Consuming via CMake

```cmake
find_package(FileTransSystem CONFIG REQUIRED)
target_link_libraries(your_target PRIVATE kcenon::FileTransSystem)
```

For `add_subdirectory` / `FetchContent` builds, both `kcenon::FileTransSystem` and `kcenon::file_transfer` aliases are provided.

### Basic Usage Example

#### Server (`examples/quick_start_server.cpp`)

<!-- server:start -->
~~~cpp
#include <kcenon/file_transfer/file_transfer.h>
#include <iostream>

using namespace kcenon::file_transfer;

int main(int argc, char** argv) {
    if (argc != 3) {
        std::cerr << "Usage: quick_start_server STORAGE_DIRECTORY PORT\n";
        return 2;
    }
    try {
        const auto port = std::stoul(argv[2]);
        if (!port || port > 65535) return 2;
        auto built = file_transfer_server::builder()
            .with_storage_directory(argv[1])
            .with_max_connections(100)
            .build();
        if (!built) {
            std::cerr << built.error().message << '\n';
            return 1;
        }
        auto server = std::move(built.value());
        server.on_transfer_complete([](const transfer_result& result) {
            if (result.success)
                std::cout << "Verified transfer: " << result.filename << '\n';
            else
                std::cerr << "Transfer failed: " << result.error_message << '\n';
        });
        auto started = server.start({"127.0.0.1", static_cast<uint16_t>(port)});
        if (!started) {
            std::cerr << started.error().message << '\n';
            return 1;
        }
        std::cout << "READY; press Enter to stop." << std::endl;
        std::string line;
        std::getline(std::cin, line);
        auto stopped = server.stop();
        if (!stopped) std::cerr << stopped.error().message << '\n';
        return stopped ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
~~~
<!-- server:end -->

#### Client (`examples/quick_start_client.cpp`)

<!-- client:start -->
~~~cpp
#include <kcenon/file_transfer/file_transfer.h>
#include <chrono>
#include <iostream>
#include <stdexcept>

using namespace kcenon::file_transfer;
using namespace std::chrono_literals;

int main(int argc, char** argv) {
    if (argc != 4) {
        std::cerr << "Usage: quick_start_client PORT SOURCE_FILE DOWNLOAD_PATH\n";
        return 2;
    }
    try {
        const auto port = std::stoul(argv[1]);
        if (!port || port > 65535) return 2;
        auto built = file_transfer_client::builder()
            .with_compression(compression_mode::adaptive)
            .with_auto_reconnect(true, reconnect_policy{})
            .with_connect_timeout(5s)
            .with_transfer_timeout(30s)
            .build();
        if (!built) throw std::runtime_error(built.error().message);
        auto client = std::move(built.value());
        auto connected = client.connect({"127.0.0.1", static_cast<uint16_t>(port)});
        if (!connected) throw std::runtime_error(connected.error().message);

        auto wait_verified = [](result<transfer_handle> pending) {
            if (!pending) throw std::runtime_error(pending.error().message);
            auto finished = pending.value().wait_for(120s);
            if (!finished) throw std::runtime_error(finished.error().message);
            if (!finished.value().success)
                throw std::runtime_error(finished.value().error_message.value_or("Transfer failed"));
            return finished.value().bytes_transferred;
        };
        const auto uploaded = wait_verified(client.upload_file(argv[2], "quick-start.bin"));
        const auto downloaded = wait_verified(client.download_file("quick-start.bin", argv[3]));
        auto disconnected = client.disconnect();
        if (!disconnected) throw std::runtime_error(disconnected.error().message);
        std::cout << "Verified upload: " << uploaded
                  << " bytes; verified download: " << downloaded << " bytes\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
~~~
<!-- client:end -->

## Build Options

| Option | Default | Description |
|--------|---------|-------------|
| `BUILD_SHARED_LIBS` | `OFF` | Build shared instead of static library |
| `FILE_TRANS_BUILD_TESTS` / `INTEGRATION_TESTS` / `EXAMPLES` | `ON` | Build test suites and verified examples |
| `FILE_TRANS_BUILD_BENCHMARKS` / `TRANSFER_BENCHMARKS` | `OFF` | Build microbenchmarks and public API benchmark runner |
| `FILE_TRANS_ENABLE_LZ4` / `FILE_TRANS_ENABLE_ENCRYPTION` | `ON` | Adaptive LZ4 compression and AES-256-GCM encryption |
| `FILE_TRANS_ENABLE_QUIC` | `OFF` | Experimental QUIC transport |
| `FILE_TRANS_ENABLE_ASAN` / `TSAN` / `UBSAN` | `OFF` | Sanitizer builds |
| `KCENON_WITH_COMMON_SYSTEM` / `THREAD_SYSTEM` / `CONTAINER_SYSTEM` | `ON` | Required ecosystem integration |
| `KCENON_WITH_LOGGER_SYSTEM` | `ON` | Optional `logger_system` structured logging integration |

## Performance & Benchmarks

Measured loopback throughput, latency, RSS footprint, and verification runs (including macOS Debug ThreadSanitizer runs with zero warnings across unit, integration, and stress suites on upgraded Tier 0-4 dependencies) are recorded in [docs/BENCHMARKS.md](docs/BENCHMARKS.md), [docs/performance/BASELINE.md](docs/performance/BASELINE.md), and [docs/validation/PUBLIC_API_BENCHMARKS.md](docs/validation/PUBLIC_API_BENCHMARKS.md). Dedicated physical-NIC LAN qualification remains unmeasured.

## Implementation Roadmap

<!-- roadmap:start -->
| PRD phase | Requirements | Current status and evidence | Remaining acceptance |
|---|---|---|---|
| 1. Core infrastructure | FR-08, FR-11, FR-14, FR-17/18 | Validated (scoped): codec, CRC/SHA, LZ4 and bounded `thread_pool` pipeline [#175–#178, #188, #207–#209](docs/protocol/PIPELINE_CAPACITY.md) | NFR-03/07/08 absolute performance unmeasured [#190](https://github.com/kcenon/file_trans_system/issues/190) |
| 2. Server foundation | FR-01/03/05/07/16 | Validated (scoped): real storage, `.fts-staging-<id>` atomic commit, listing, quotas [#175–#179, #208](docs/validation/REGRESSION_GATES.md) | Broad platform/service qualification; retention policies have component evidence only |
| 3. Client foundation | FR-02/03/05/07, NFR-13 | Validated (scoped): TCP transfers, sliding-window pipelining, failure handling and reconnect [#176–#179, #185, #207](docs/protocol/RECONNECTION.md) | Optional authentication and TLS 1.3 NFR-16/17 remain open; reconnect does not imply resume |
| 4. Compression and resume | FR-09/11/14/15 | Validated (scoped): plain/encrypted process crash recovery, worker-local LZ4 and streaming SHA-256 [#183, #186, #208–#209](docs/protocol/RESUME.md) | Subsecond recovery only measured on a small loopback fixture; large-prefix validation remains linear |
| 5. Advanced features | FR-04/06/10/12/13/16/18 | Validated (scoped): batch, progress, interruptible throttling, quotas and admission [#187–#188, #209](docs/protocol/BATCH_TRANSFERS.md) | "Without degradation" and bandwidth-limiter tolerance need qualification; concurrent client runs pass locally [#190](docs/validation/PUBLIC_API_BENCHMARKS.md) |
| 6. Integration and polish | PRD §10, NFR-01–10/22 | Validated (scoped): public monitoring/quota, logger v1.0.0, cloud/hybrid persistence, compiled examples [#189–#191](docs/validation/REGRESSION_GATES.md) | CI line coverage gate passes; macOS Debug TSan passes with zero warnings across unit, integration, and stress suites; leak freedom, Windows, live cloud endpoints, and dedicated LAN remain unverified |
| 7. QUIC (optional) | PRD §9 phase 7, NFR-16 | Validated (scoped): parameterized TCP/QUIC public API routing via `quic_facade` with `tls_strict`, cert/SNI/ALPN rejection, cancellation, and shutdown [#184](docs/protocol/TRANSPORTS.md) | Optional runtime feature (`FILE_TRANS_ENABLE_QUIC=OFF` by default; requires OpenSSL 3.5+); 0-RTT early data and connection migration remain separately qualified |
<!-- roadmap:end -->

## Documentation

| Document | Description |
|----------|-------------|
| [Documentation Registry](docs/README.md) | SSOT document index and metadata catalog |
| [Getting Started](docs/getting-started.md) | Step-by-step setup and transfer tutorial |
| [Architecture](docs/architecture.md) | Client-server pipeline, chunking, and recovery design |
| [Sequence Diagrams](docs/sequence-diagrams.md) | Upload, download, resume, and reconnect flows |
| [Benchmarks](docs/BENCHMARKS.md) / [Baseline](docs/performance/BASELINE.md) | Loopback benchmark summaries and environment manifests |
| [Implementation Status](docs/IMPLEMENTATION_STATUS.md) | Requirement verification status and remaining gaps |
| [PRD](docs/PRD.md) / [SRS](docs/SRS.md) / [SDS](docs/SDS.md) | Requirements and design specifications |
| [Verification](docs/Verification.md) / [Validation](docs/Validation.md) | Verification and validation specifications |
| [Ecosystem Integration](docs/ECOSYSTEM.md) | Position in the 14-repository kcenon ecosystem |

## Contributing & License

Contributions and bug reports are welcome via [GitHub Issues](https://github.com/kcenon/file_trans_system/issues) and Pull Requests. See [CHANGELOG.md](CHANGELOG.md) for change history.

Licensed under the BSD 3-Clause License — see [LICENSE](LICENSE) for details.
