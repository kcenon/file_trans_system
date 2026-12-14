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
- **Measured Concurrency Limits**: 1 GB round trips pass locally. Under 100 concurrent clients, downloads pass while concurrent uploads can hit the server receive budget (see [docs/validation/PUBLIC_API_BENCHMARKS.md](docs/validation/PUBLIC_API_BENCHMARKS.md)).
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

```cpp
#include <kcenon/file_transfer/file_transfer.h>
#include <iostream>

using namespace kcenon::file_transfer;

int main() {
    auto built = file_transfer_server::builder()
        .with_storage_directory("./storage")
        .with_max_connections(100)
        .build();
    if (!built) {
        std::cerr << built.error().message << '\n';
        return 1;
    }

    auto server = std::move(built.value());
    server.on_transfer_complete([](const transfer_result& result) {
        if (result.success) {
            std::cout << "Verified transfer: " << result.filename << '\n';
        }
    });

    if (auto started = server.start({"127.0.0.1", 19000}); !started) {
        std::cerr << started.error().message << '\n';
        return 1;
    }
    // ... wait for shutdown signal ...
    (void)server.stop();
    return 0;
}
```

#### Client (`examples/quick_start_client.cpp`)

```cpp
#include <kcenon/file_transfer/file_transfer.h>
#include <chrono>
#include <iostream>

using namespace kcenon::file_transfer;
using namespace std::chrono_literals;

int main() {
    auto built = file_transfer_client::builder()
        .with_compression(compression_mode::adaptive)
        .with_auto_reconnect(true, reconnect_policy{})
        .with_connect_timeout(5s)
        .with_transfer_timeout(30s)
        .build();
    if (!built) return 1;

    auto client = std::move(built.value());
    if (!client.connect({"127.0.0.1", 19000})) return 1;

    if (auto handle = client.upload_file("input.bin", "remote.bin"); handle) {
        auto done = handle.value().wait_for(120s);
        if (done && done.value().success) {
            std::cout << "Uploaded " << done.value().bytes_transferred << " bytes\n";
        }
    }
    (void)client.disconnect();
    return 0;
}
```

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
