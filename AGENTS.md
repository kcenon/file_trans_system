# file_trans_system

## Overview

C++20 client-server file transfer library (`0.2.0.0`, untagged) in the kcenon ecosystem
providing chunked streaming transfers over Zero-Asio `network_system`, sliding-window
pipelining, adaptive LZ4 compression, CRC32/SHA-256 integrity checks, optional AES-256-GCM
chunk encryption, durable resume checkpoints, bandwidth throttling, quotas, and S3/GCS/Azure
cloud storage adapters.

## Architecture

```
include/kcenon/file_transfer/   (59 public headers, namespace kcenon::file_transfer)
  file_transfer.h               - Umbrella public header
  client/                       - file_transfer_client, client_types, reconnect_sequence
  server/                       - file_transfer_server, server_pipeline, pipeline_jobs,
                                  detail/pipeline_admission, storage_manager, quota_manager
  core/                         - protocol_codec (FTS1), protocol_types, chunk_splitter,
                                  chunk_assembler, compression_engine, checksum, file_commit,
                                  resume_handler, bandwidth_limiter, transfer_checkpoint
  encryption/                   - aes_gcm_engine, key_manager, key_derivation, transfer_crypto
  transport/                    - transport_interface, tcp_transport, quic_transport (experimental)
  cloud/                        - cloud_storage_interface, s3_storage, gcs_storage,
                                  azure_blob_storage, cloud_http_client
  adapters/                     - thread_pool_adapter, logger_adapter, monitoring_adapter
  config/                       - feature_flags.h (KCENON_WITH_* macros)
```

Key pipeline and I/O components (`#207`, `#208`, `#209`):
- `server_pipeline` / `pipeline_jobs` -- Uses `kcenon::thread::thread_pool` (4..16 workers) with bounded `detail::pipeline_admission` reservations (`64` chunks, `64 MiB` global, `32 MiB` per transfer), NOT `typed_thread_pool`
- Sliding window & wire cap -- Configurable `pipeline_window` (default `16`, range `[1, 64]`) with `768 KiB` in-flight wire-byte budget (`8 MiB` server receive budget)
- Persistent I/O & staging -- `detail::random_access_file` open handles per transfer, co-located `.fts-staging-<id>` staging directories, and atomic `commit_file()` rename with `EXDEV` fallback
- Zero-copy codec & hashing -- Pre-reserved codec buffers with `decode_frame_view()`, worker-local `compression_engine` / `EVP_CIPHER_CTX` reuse, incremental `sha256_hasher`, and interruptible throttling via `std::stop_token`

## Build & Test

```bash
# Bootstrap pinned dependencies (cmake/dependency-revisions.json)
python3 tools/bootstrap_dependencies.py --build-directory build-release --build-type Release --jobs 6

# Build and run CI test suite
python3 tools/ci_build.py --build build-release --examples --encryption ON --dependency-build build-release
python3 tools/run_ci_tests.py --build build-release --artifacts build-release/test-results

# Compile-backed README snippet and example checks
python3 tools/sync_readme_snippets.py
python3 tools/check_quick_start.py --build build-release --artifacts build-release/quick-start-results

# Documentation checks
python3 -m unittest discover -s scripts/tests -p 'test_readme_lint.py'
python3 scripts/readme_lint.py README.md README.kr.md
```

Key CMake options:
- `KCENON_WITH_COMMON_SYSTEM` (`ON`, Required), `KCENON_WITH_THREAD_SYSTEM` (`ON`, Required), `KCENON_WITH_CONTAINER_SYSTEM` (`ON`, Required), `KCENON_WITH_NETWORK_SYSTEM` (`ON`, Forced/Required)
- `KCENON_WITH_LOGGER_SYSTEM` (`ON` by default, Optional)
- `FILE_TRANS_ENABLE_LZ4` (`ON`, Optional), `FILE_TRANS_ENABLE_ENCRYPTION` (`ON`, requires OpenSSL)
- `FILE_TRANS_ENABLE_QUIC` (`OFF` -- experimental/blocked in pinned `network_system`)
- `FILE_TRANS_BUILD_TESTS` / `FILE_TRANS_BUILD_INTEGRATION_TESTS` / `FILE_TRANS_BUILD_EXAMPLES` (`ON`), `FILE_TRANS_BUILD_BENCHMARKS` / `FILE_TRANS_BUILD_TRANSFER_BENCHMARKS` (`OFF`)

Targets: `FileTransSystem` (`OUTPUT_NAME file_transfer`), aliases `kcenon::FileTransSystem`, `kcenon::file_transfer`.

## Ecosystem Position

**Tier 5** -- Domain Services & Messaging layer (`BSD-3-Clause` license).

| Dependency | Requirement | Purpose |
|---|---|---|
| `common_system` | Required (Tier 0) | `Result<T>`, error handling, shared interfaces |
| `thread_system` | Required (Tier 1) | `kcenon::thread::thread_pool` for pipeline execution |
| `container_system` | Required (Tier 1) | Containers and bounded queues |
| `network_system` | Required (Tier 4) | Zero-Asio TCP/TLS transport (`6cfb13a4`, OpenSSL >= 3.5) |
| `logger_system` | Optional (Tier 2, ON by default) | Structured async logging |
| `CURL::libcurl` / `OpenSSL` | Required (system/vcpkg) | HTTP cloud transport, TLS, AES-256-GCM, SHA-256 |
| `LZ4` | Optional (ON by default) | Adaptive chunk compression |

## Known Constraints

- **C++20 `std::jthread` + `std::stop_token`**: Hard CMake `check_cxx_source_compiles` gate (`CMakeLists.txt:140-158`) matching `thread_system` ABI (`USE_STD_JTHREAD`). Validated on Apple Clang 21 / Xcode 26 (macOS), GCC 11+, MSVC 2022+.
- **Default plaintext listener**: TCP transport runs plaintext unless TLS or AES-256-GCM chunk encryption is explicitly configured.
- **QUIC disabled**: `FILE_TRANS_ENABLE_QUIC=OFF` by default; QUIC handshake/key installation remains unvalidated in pinned `network_system`.
- **README sync invariant**: `tools/sync_readme_snippets.py` checks `<!-- server -->`, `<!-- client -->`, and `<!-- roadmap -->` markers across `README.md`, `README.kr.md`, and `docs/IMPLEMENTATION_STATUS.md`. Keep `README.md` / `README.kr.md` <= 300 lines and passing `scripts/readme_lint.py`.

## Documentation & Branching Conventions

- **Diagrams**: Active Markdown docs use declarative Light/Dark SVG pairs under `docs/assets/diagrams/`. Do not embed Mermaid blocks in active docs.
- **Doc checks**: Run `python3 scripts/readme_lint.py README.md README.kr.md`, `tools/sync_readme_snippets.py`, and `common_system` `diagram-gen lint` / `doc_audit`.
- **Branching**: Feature PRs squash-merge into `develop`; `develop` promotes to `main` via merge commit (`gh pr merge --merge`). Never direct-push to `main` or `develop`.
- **Local macOS verification**: Ready same-repository PRs into `develop` and `develop -> main` promotions verify `scripts/ci/macos-arm64.yml` locally via `kcenon-ci run --repo file_trans_system --pr <number> --merge-sha <sha> --publish` and the read-only `.github/workflows/local-macos.yml` gate. Hosted macOS is reserved for `v*` release tags.
