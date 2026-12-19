# file_trans_system

**Status: active** | **Source version:** 0.2.0 (no tagged release published yet)

[![C++20](https://img.shields.io/badge/C%2B%2B-20-blue.svg)](https://isocpp.org/std/the-standard)
[![License: BSD-3-Clause](https://img.shields.io/badge/License-BSD_3--Clause-blue.svg)](LICENSE)
[![Version](https://img.shields.io/badge/version-0.2.0-green.svg)](CMakeLists.txt)

> **Language:** [English](README.md) | **한국어**

## 개요

`file_trans_system`은 [kcenon](https://github.com/kcenon) 에코시스템의 C++20 클라이언트-서버 파일 전송 라이브러리입니다. Zero-Asio `network_system` v1.0.0 기반 청크 TCP 전송(`#193`), 적응형 LZ4 압축, CRC32/SHA-256 무결성 검증, 선택적 AES-256-GCM 청크 암호화, 이어받기 체크포인트, 대역폭 제한, 쿼터 및 S3/GCS 클라우드 스토리지 어댑터를 지원합니다.

- [요구사항 구현 현황 및 잔여 항목](docs/IMPLEMENTATION_STATUS.md)
- [실행된 테스트 및 회귀 게이트](docs/validation/REGRESSION_GATES.md)
- [측정된 성능 벤치마크](docs/validation/PUBLIC_API_BENCHMARKS.md)
- [이슈 #175–#191 구현 보고서](docs/validation/ISSUES_175_191.md)

## 주요 기능 및 검증 범위

- **Zero-Asio TCP 전송**: `network_system` v1.0.0으로 이전 완료(`#193`)되었으며 공개 API를 통한 업로드, 다운로드, 메타데이터 조회가 검증되었습니다. QUIC, 0-RTT 및 연결 마이그레이션은 실험적 기능으로 기본 비활성화(`FILE_TRANS_ENABLE_QUIC=OFF`) 상태입니다.
- **압축 및 무결성**: 적응형 LZ4 압축, 청크별 CRC32 및 전체 파일 SHA-256 검증.
- **청크 암호화 및 보안**: 사전 공유 키 기반 선택적 AES-256-GCM 청크 암호화(`FILE_TRANS_ENABLE_ENCRYPTION=ON`), `protocol_codec` libFuzzer 타깃 및 진단 소크 CI(`#195`, `#197`).
- **복구 및 흐름 제어**: 연결 끊김 감지 자동 재연결, 영속 전송 체크포인트, 완료 기반 배치 전송, 대역폭 스로틀링, 쿼터 및 유계 파이프라인 수락 제어.
- **측정된 동시성 한계**: 로컬 루프백 1 GB 왕복 전송과 2026-10-15 100 클라이언트 동시 업로드/다운로드 전체 프로파일 재실행(44/44 실행)이 통과했습니다. 전용 LAN 환경 처리량은 미측정 상태입니다([docs/validation/PUBLIC_API_BENCHMARKS.md](docs/validation/PUBLIC_API_BENCHMARKS.md) 참조).
- **클라우드 스토리지**: S3는 로컬 MinIO 검증 통과, GCS 서명은 독립 테스트 벡터 검증 통과(라이브 클라우드 엔드포인트는 CI 미검증).

> **보안 / 전송 기본값 안내:** 기본 `file_transfer_server` TCP 리스너는 TLS 전송 또는 AES-256-GCM 청크 암호화를 명시적으로 구성하지 않으면 평문 TCP로 통신합니다. 공유 키 기반 청크 암호화는 TLS 1.3 전송 계층 인증을 대체하지 않으므로 로컬 테스트 시 루프백/격리 네트워크를 사용하고 운영 환경에서는 전송 계층 보안을 활성화하세요.

## 빠른 시작

### 요구사항

| 의존성 | 버전 | 필수 | 비고 |
|--------|------|------|------|
| C++20 컴파일러 | GCC 11+ / Clang 14+ / Apple Clang 15+ / MSVC 2022+ | 예 | C++20 필수 |
| CMake | 3.20+ | 예 | 빌드 시스템 |
| `libcurl` (`CURL`) | 시스템 / vcpkg | 예 | `CMakeLists.txt` 필수 (`find_package(CURL REQUIRED)`) |
| OpenSSL | 3.x | 예 | 암호화 및 `network_system` TLS 지원에 필요 |
| LZ4 | 시스템 / vcpkg | 선택 | 기본 활성화 (`FILE_TRANS_ENABLE_LZ4=ON`) |
| kcenon 에코시스템 | `common_system`, `thread_system`, `container_system`, `logger_system`, `network_system` | 예 | 형제 디렉터리 또는 설치 패키지 |

### 소스 빌드

```bash
git clone https://github.com/kcenon/file_trans_system.git
cd file_trans_system
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

### CMake 연동

```cmake
find_package(FileTransSystem CONFIG REQUIRED)
target_link_libraries(your_target PRIVATE kcenon::FileTransSystem)
```

`add_subdirectory` / `FetchContent` 빌드에서는 `kcenon::FileTransSystem`과 `kcenon::file_transfer` 별칭이 모두 제공됩니다.

### 기본 사용 예제

#### 서버 (`examples/quick_start_server.cpp`)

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

#### 클라이언트 (`examples/quick_start_client.cpp`)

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

## 빌드 옵션

| 옵션 | 기본값 | 설명 |
|------|--------|------|
| `BUILD_SHARED_LIBS` | `OFF` | 정적 대신 공유 라이브러리 빌드 |
| `FILE_TRANS_BUILD_TESTS` | `ON` | 유닛 테스트 빌드 |
| `FILE_TRANS_BUILD_INTEGRATION_TESTS` | `ON` | 통합 테스트 빌드 |
| `FILE_TRANS_BUILD_EXAMPLES` | `ON` | 예제 프로그램 빌드 |
| `FILE_TRANS_BUILD_BENCHMARKS` | `OFF` | 벤치마크 타깃 빌드 |
| `FILE_TRANS_ENABLE_LZ4` | `ON` | 적응형 LZ4 압축 활성화 |
| `FILE_TRANS_ENABLE_ENCRYPTION` | `ON` | AES-256-GCM 청크 암호화 활성화 (OpenSSL) |
| `FILE_TRANS_ENABLE_QUIC` | `OFF` | 실험적 QUIC 전송 활성화 |
| `FILE_TRANS_ENABLE_ASAN` / `TSAN` / `UBSAN` | `OFF` | 새니타이저 빌드 활성화 |
| `KCENON_WITH_COMMON_SYSTEM` | `ON` | 필수 `common_system` 통합 |
| `KCENON_WITH_THREAD_SYSTEM` | `ON` | 필수 `thread_system` 통합 |
| `KCENON_WITH_CONTAINER_SYSTEM` | `ON` | 필수 `container_system` 통합 |
| `KCENON_WITH_LOGGER_SYSTEM` | `ON` | `logger_system` 구조화 로깅 통합 |

## 에코시스템 통합

`file_trans_system`은 14개 저장소 kcenon C++20 에코시스템의 **Tier 5**에 위치하며, `common_system`(Tier 0), `thread_system`/`container_system`(Tier 1), `logger_system`(Tier 2) 및 Zero-Asio `network_system`(Tier 4) 위에 구축됩니다.

자세한 의존성 매트릭스는 [docs/ECOSYSTEM.md](docs/ECOSYSTEM.md), 전체 14개 저장소 카탈로그는 [kcenon Ecosystem Overview](https://github.com/kcenon/common_system/blob/main/docs/ECOSYSTEM_OVERVIEW.md)를 참조하세요.

## 구현 로드맵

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

## 문서

| 문서 | 설명 |
|------|------|
| [시작하기](docs/getting-started_KR.md) | 단계별 환경 구성 및 전송 튜토리얼 |
| [아키텍처](docs/architecture_KR.md) | 클라이언트-서버 파이프라인, 청킹 및 복구 설계 |
| [시퀀스 다이어그램](docs/sequence-diagrams_KR.md) | 업로드, 다운로드, 이어받기, 재연결 흐름 |
| [구현 현황](docs/IMPLEMENTATION_STATUS.md) | 요구사항 검증 현황 및 잔여 항목 |
| [PRD](docs/PRD_KR.md) / [SRS](docs/SRS_KR.md) / [SDS](docs/SDS_KR.md) | 요구사항 및 설계 명세서 |
| [검증 보고서](docs/Verification_KR.md) / [유효성 검증](docs/Validation_KR.md) | 검증 및 유효성 확인 보고서 |
| [에코시스템 통합](docs/ECOSYSTEM.md) | 14개 저장소 kcenon 에코시스템 내 위치 |

## 기여 및 라이선스

기여와 버그 리포트는 [GitHub Issues](https://github.com/kcenon/file_trans_system/issues) 및 Pull Request로 환영합니다.

BSD 3-Clause License — 자세한 내용은 [LICENSE](LICENSE) 파일을 참조하세요.
