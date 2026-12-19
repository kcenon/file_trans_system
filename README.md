# file_trans_system

**Status: active** | **Source version:** 0.2.0 (no tagged release published yet)

[![C++20](https://img.shields.io/badge/C%2B%2B-20-blue.svg)](https://isocpp.org/std/the-standard)
[![License: BSD-3-Clause](https://img.shields.io/badge/License-BSD_3--Clause-blue.svg)](LICENSE)
[![Version](https://img.shields.io/badge/version-0.2.0-green.svg)](CMakeLists.txt)

> **Language:** **English** | [한국어](README.kr.md)

## Overview

`file_trans_system` is a C++20 client-server file transfer library in the [kcenon](https://github.com/kcenon) ecosystem supporting chunked TCP transfers over Zero-Asio `network_system` v1.0.0 (`#193`), adaptive LZ4 compression, CRC32/SHA-256 integrity checks, optional AES-256-GCM chunk encryption, resume checkpoints, bandwidth throttling, quotas, and S3/GCS cloud storage adapters.

- [Requirement status and remaining work](docs/IMPLEMENTATION_STATUS.md)
- [Executed tests and regression gates](docs/validation/REGRESSION_GATES.md)
- [Measured performance](docs/validation/PUBLIC_API_BENCHMARKS.md)
- [Issues #175–#191 implementation report](docs/validation/ISSUES_175_191.md)

## Key Features & Measured Scope

- **Zero-Asio TCP Transport**: Migrated to `network_system` v1.0.0 (`#193`) with verified upload, download, and metadata listing through public APIs. QUIC, 0-RTT, and connection migration remain experimental/disabled by default (`FILE_TRANS_ENABLE_QUIC=OFF`).
- **Compression & Integrity**: Adaptive LZ4 compression, per-chunk CRC32, and whole-file SHA-256 verification.
- **Chunk Encryption & Security**: Optional AES-256-GCM chunk encryption with configured shared secrets (`FILE_TRANS_ENABLE_ENCRYPTION=ON`), plus `protocol_codec` libFuzzer target and diagnostic soak CI (`#195`, `#197`).
- **Recovery & Flow Control**: Disconnect-driven reconnect, durable transfer checkpoints, completion-driven batches, bandwidth throttling, quotas, and bounded pipeline admission.
- **Measured Concurrency Limits**: Loopback 1 GB round trips and the 2026-10-15 100-client upload/download full-profile rerun pass locally (44/44 runs); dedicated LAN throughput remains unmeasured (see [docs/validation/PUBLIC_API_BENCHMARKS.md](docs/validation/PUBLIC_API_BENCHMARKS.md)).
- **Cloud Storage**: S3 passed local MinIO validation and GCS signing passed independent vectors; live cloud endpoints remain unverified in CI.

> **Security / Transport Default Notice:** The default `file_transfer_server` TCP listener uses plaintext TCP unless TLS transport or AES-256-GCM chunk encryption is explicitly configured. Shared-secret chunk encryption does not replace TLS 1.3 transport authentication; bind to loopback or an isolated network during local testing and enable transport security for production deployments.

## Quick Start

### Requirements

| Dependency | Version | Required | Notes |
|------------|---------|----------|-------|
| C++20 Compiler | GCC 11+ / Clang 14+ / Apple Clang 15+ / MSVC 2022+ | Yes | C++20 required |
| CMake | 3.20+ | Yes | Build system |
| `libcurl` (`CURL`) | system / vcpkg | Yes | Required by `CMakeLists.txt` (`find_package(CURL REQUIRED)`) |
| OpenSSL | 3.x | Yes | Required for encryption and `network_system` TLS support |
| LZ4 | system / vcpkg | Optional | Enabled by default (`FILE_TRANS_ENABLE_LZ4=ON`) |
| kcenon Ecosystem | `common_system`, `thread_system`, `container_system`, `logger_system`, `network_system` | Yes | Sibling directories or installed packages |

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
| `FILE_TRANS_BUILD_TESTS` | `ON` | Build unit tests |
| `FILE_TRANS_BUILD_INTEGRATION_TESTS` | `ON` | Build integration tests |
| `FILE_TRANS_BUILD_EXAMPLES` | `ON` | Build example programs |
| `FILE_TRANS_BUILD_BENCHMARKS` | `OFF` | Build benchmark targets |
| `FILE_TRANS_ENABLE_LZ4` | `ON` | Enable adaptive LZ4 compression |
| `FILE_TRANS_ENABLE_ENCRYPTION` | `ON` | Enable AES-256-GCM chunk encryption (OpenSSL) |
| `FILE_TRANS_ENABLE_QUIC` | `OFF` | Enable experimental QUIC transport |
| `FILE_TRANS_ENABLE_ASAN` / `TSAN` / `UBSAN` | `OFF` | Enable sanitizer builds |
| `KCENON_WITH_COMMON_SYSTEM` | `ON` | Required `common_system` integration |
| `KCENON_WITH_THREAD_SYSTEM` | `ON` | Required `thread_system` integration |
| `KCENON_WITH_CONTAINER_SYSTEM` | `ON` | Required `container_system` integration |
| `KCENON_WITH_LOGGER_SYSTEM` | `ON` | `logger_system` structured logging integration |

## Ecosystem Integration

`file_trans_system` sits at **Tier 5** of the 14-repository kcenon C++20 ecosystem, building on `common_system` (Tier 0), `thread_system` and `container_system` (Tier 1), `logger_system` (Tier 2), and Zero-Asio `network_system` (Tier 4).

See [docs/ECOSYSTEM.md](docs/ECOSYSTEM.md) for the dependency matrix and [kcenon Ecosystem Overview](https://github.com/kcenon/common_system/blob/main/docs/ECOSYSTEM_OVERVIEW.md) for the full 14-repository catalog.

## Implementation Roadmap

<!-- roadmap:start -->
| PRD phase | Requirements | Current status and evidence | Remaining acceptance |
|---|---|---|---|
| 1. Core infrastructure | FR-08, FR-11, FR-14, FR-17/18 | Validated (scoped): codec, CRC/SHA, LZ4 and bounded pipeline [#175–#178, #188](docs/protocol/PIPELINE_CAPACITY.md) | NFR-03/07/08 absolute performance unmeasured [#190](https://github.com/kcenon/file_trans_system/issues/190) |
| 2. Server foundation | FR-01/03/05/07/16 | Validated (scoped): real storage, requests, listing, quotas [#175–#179](docs/validation/REGRESSION_GATES.md) | Broad platform/service qualification; retention policies have component evidence only |
| 3. Client foundation | FR-02/03/05/07, NFR-13 | Validated (scoped): TCP transfers, failure handling and reconnect [#176–#179, #185](docs/protocol/RECONNECTION.md) | Optional authentication and TLS 1.3 NFR-16/17 remain open; reconnect does not imply resume |
| 4. Compression and resume | FR-09/11/14/15 | Validated (scoped): plain/encrypted process crash recovery and compression [#183, #186](docs/protocol/RESUME.md) | Subsecond recovery only measured on a small loopback fixture; large-prefix validation remains linear |
| 5. Advanced features | FR-04/06/10/12/13/16/18 | Validated (scoped): batch, progress, throttling, quotas and admission [#187–#188](docs/protocol/BATCH_TRANSFERS.md) | “Without degradation” and 5% bandwidth tolerance need qualification; 100-client uploads and downloads now all pass [#190](docs/validation/PUBLIC_API_BENCHMARKS.md) |
| 6. Integration and polish | PRD §10, NFR-01–10/22 | Validated (scoped): public monitoring/quota, logger, cloud/hybrid persistence and compiled examples [#189–#191](docs/validation/CONTINUATION_176_190.md) | Line coverage gate passes in CI (80.94%, 16556/20455 lines on 2026-12-16; PR #192 at 80.11%); full macOS TSAN fails on reproduced errno runtime reports; leak freedom, Windows, live cloud endpoints, and dedicated LAN remain unverified |
| 7. QUIC (optional) | PRD §9 phase 7, NFR-16 | Component: public transport selection and repaired QUIC timeout cleanup [#184](docs/protocol/TRANSPORTS.md) | QUIC handshake/key installation and certificate/UDP routing remain blocked in pinned dependency; 0-RTT/migration unvalidated |
<!-- roadmap:end -->

## Documentation

| Document | Description |
|----------|-------------|
| [Getting Started](docs/getting-started.md) | Step-by-step setup and transfer tutorial |
| [Architecture](docs/architecture.md) | Client-server pipeline, chunking, and recovery design |
| [Sequence Diagrams](docs/sequence-diagrams.md) | Upload, download, resume, and reconnect flows |
| [Implementation Status](docs/IMPLEMENTATION_STATUS.md) | Requirement verification status and remaining gaps |
| [PRD](docs/PRD.md) / [SRS](docs/SRS.md) / [SDS](docs/SDS.md) | Requirements and design specifications |
| [Verification](docs/Verification.md) / [Validation](docs/Validation.md) | Verification and validation reports |
| [Ecosystem Integration](docs/ECOSYSTEM.md) | Position in the 14-repository kcenon ecosystem |

## Contributing & License

Contributions and bug reports are welcome via [GitHub Issues](https://github.com/kcenon/file_trans_system/issues) and Pull Requests.

Licensed under the BSD 3-Clause License — see [LICENSE](LICENSE) for details.
