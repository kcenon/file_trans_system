# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

Licensed under the [BSD-3-Clause](LICENSE) license.

## [Unreleased]

## [2.0.0-beta.1] - 2026-12-26

### Changed

- Align `file_trans_system` with the unified ecosystem `2.0.0` baseline: add root `VERSION` (`2.0.0-beta.1`) as SSOT read by `CMakeLists.txt`, update `kcenon::file_transfer::version` (`2.0.0`), `Doxyfile`, documentation, and add `.github/workflows/release.yml` pinned to `common_system@ddd690782e53f5a30f47fb80aa7818c6630547cd`.

### Added

- Sliding-window pipelining and parallel server execution (`pipeline_window` default `16`, range `[1, 64]`, `768 KiB` per-connection in-flight wire-byte cap, multi-worker `kcenon::thread::thread_pool`) ([#207](https://github.com/kcenon/file_trans_system/issues/207))
- Persistent open file handles (`detail::random_access_file`), co-located `.fts-staging-<id>` staging directories, atomic `commit_file()` with `EXDEV` cross-device fallback, streaming `sha256_hasher`, and `stat`-keyed server metadata hash caching ([#208](https://github.com/kcenon/file_trans_system/issues/208))
- Pre-reserved codec buffers with `decode_frame_view()`, worker-local `compression_engine` and `EVP_CIPHER_CTX` pooling, and interruptible throttling via `std::stop_token` ([#209](https://github.com/kcenon/file_trans_system/issues/209))
- Documentation infrastructure: `scripts/readme_lint.py`, unit tests, `docs/contributing/README_POLICY.md`, `.github/workflows/doc-audit.yml`, `Doxyfile`, `CLAUDE.md`, `docs/BENCHMARKS.md`, `docs/BENCHMARKS.kr.md`, `docs/performance/BASELINE.md`, `docs/performance/BASELINE.kr.md`, `docs/IMPLEMENTATION_STATUS.kr.md`, and `docs/README.md` SSOT registry ([#212](https://github.com/kcenon/file_trans_system/issues/212))
- Declarative light/dark SVG architecture, pipeline, state-machine, sequence, protocol frame, and ecosystem topology diagrams under `docs/assets/diagrams/` ([#212](https://github.com/kcenon/file_trans_system/issues/212))

### Changed

- Upgraded pinned Tier 0-4 dependencies in `cmake/dependency-revisions.json` (`common_system`, `thread_system` P0-P3, `logger_system` v1.0.0, `container_system`, `network_system` `6cfb13a4`) and migrated `logging.h` / `logger_adapter.cpp` to `logger_system` v1.0.0 APIs
- Upgraded CI workflow actions (`actions/checkout`, `actions/setup-python`, `actions/upload-artifact`) ([#203](https://github.com/kcenon/file_trans_system/pull/203))
- Aligned `IMPLEMENTATION_STATUS.md` and README roadmap/requirements with CI evidence and verified macOS Debug TSan 0-warning results ([#205](https://github.com/kcenon/file_trans_system/pull/205), [#212](https://github.com/kcenon/file_trans_system/issues/212))
- Standardized Korean documentation filenames from `*_KR.md` to `*.kr.md` and replaced stale `typed_thread_pool` references with `kcenon::thread::thread_pool` ([#212](https://github.com/kcenon/file_trans_system/issues/212))
- Archived point-in-time #175-#191 validation reports under `docs/archive/validation/` with deprecation banners ([#212](https://github.com/kcenon/file_trans_system/issues/212))

### Fixed

- Resolved historical macOS ThreadSanitizer warnings across full unit (`1110/1110`), integration (`171/171`), `ProcessRestartResume`, and concurrent stress suites (`0` TSan warnings on upgraded Tier 0-4 dependencies)
- Included rate limit parameters in throttled transfer benchmark names ([#201](https://github.com/kcenon/file_trans_system/pull/201))
- Corrected README CMake target names and ecosystem integration documentation ([#199](https://github.com/kcenon/file_trans_system/pull/199), [#200](https://github.com/kcenon/file_trans_system/pull/200))

## [0.2.0.0] - Development Baseline (untagged)

### Added

- Zero-Asio TCP/TLS transport via `network_system` v1.0.0 ([#193](https://github.com/kcenon/file_trans_system/pull/193))
- Bounded pipeline and receive admission controls (`detail::pipeline_admission`, `8 MiB` receive budget) ([#188](https://github.com/kcenon/file_trans_system/issues/188))
- Authenticated AES-256-GCM chunk encryption extension with PBKDF2/HKDF key derivation ([#183](https://github.com/kcenon/file_trans_system/issues/183))
- Durable transfer checkpoints, disconnect-driven auto-reconnection, completion-driven batch transfers, bandwidth throttling, and storage quotas ([#185](https://github.com/kcenon/file_trans_system/issues/185), [#186](https://github.com/kcenon/file_trans_system/issues/186), [#187](https://github.com/kcenon/file_trans_system/issues/187))
- Cloud storage backends (S3 with MinIO integration, GCS signing, Azure Blob) ([#180](https://github.com/kcenon/file_trans_system/issues/180), [#181](https://github.com/kcenon/file_trans_system/issues/181), [#182](https://github.com/kcenon/file_trans_system/issues/182))
- `protocol_codec` libFuzzer target, diagnostic soak workflow, 80% line coverage gate, and regression mutation checks ([#189](https://github.com/kcenon/file_trans_system/issues/189), [#195](https://github.com/kcenon/file_trans_system/issues/195), [#197](https://github.com/kcenon/file_trans_system/issues/197))
