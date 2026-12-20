---
doc_id: "FTS-PERF-001"
doc_title: "File Transfer System Performance Baseline"
doc_version: "1.1.0"
doc_date: "2026-12-20"
doc_status: "Released"
project: "file_trans_system"
category: "PERF"
---

# File Transfer System Performance Baseline

This document records the measured loopback performance baseline for
`kcenon/file_trans_system` before and after the throughput, I/O, and hot-path
optimizations implemented for issues #207, #208, and #209 on branch
`perf/tier5-file-trans-optimizations`.

## Measurement Environment and Scope

Measurements were collected using `tools/run_transfer_benchmarks.py` with the
`smoke` profile (1 warmup and 2 measured repetitions per case) against Release
out-of-tree builds on loopback TCP (`127.0.0.1`):

- Baseline commit (`main`): `33836d4e2ca343361ccc088dc70fd9379c39c97f`
- OS / Architecture: macOS 27.2.1 (`arm64`)
- CPU / Logical CPUs: Apple M1 (8 logical CPUs)
- Physical Memory: 8,589,934,592 bytes (8 GiB)
- Compiler: Apple Clang 21.0.0 (`clang-2100.4.1.1`)
- Build Type: `Release` (`-O3 -DNDEBUG`), LZ4 enabled, QUIC disabled, 256 KiB chunk size
- Transport / Storage: Plain TCP over loopback; local temporary filesystem

### Scope Notes

- Timing spans public API invocation (`upload_file` / `download_file`) through
  verified completion; connection establishment and external dataset hashing
  are outside transfer timing.
- Throughput (`MB/s`) is reported as decimal `1,000,000` bytes/s of useful
  payload per `aggregate_payload_MB_per_second`.
- Latency (`ms`) and peak server RSS (`MB`, `1,000,000` bytes) correspond to
  median (`p50`) values converted per `.github/workflows/performance-regression.yml`.
- Dedicated LAN targets (NFR-01 / NFR-02 / PERF-001 / PERF-002 >= 500 MB/s for
  1 GB files) require dedicated physical NIC hosts and remain unmeasured on
  loopback.

## Pre-Optimization vs. Optimized Results (Smoke Profile)

All 27 benchmark runs (9 cases * (1 warmup + 2 measured)) passed independent
destination byte-size and SHA-256 verification on both baseline (`main`) and
optimized (`perf/tier5-file-trans-optimizations`) builds, with zero
regressions across all workloads.

### Latency and Throughput Comparison (p50 / Mean)

| Benchmark Case | Baseline p50 Lat (ms) | Optimized p50 Lat (ms) | Latency Speedup | Baseline p50 Tput (MB/s) | Optimized p50 Tput (MB/s) | p50 Tput Speedup | Mean Tput (Base -> Head MB/s) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `BM_upload_1MB_1c_none` | 70.20 | 9.76 | 7.19x | 14.49 | 105.62 | 7.29x | 14.71 -> 106.51 |
| `BM_download_1MB_1c_none` | 32.67 | 23.48 | 1.39x | 28.13 | 38.98 | 1.39x | 30.11 -> 41.82 |
| `BM_upload_16MB_1c_none` | 859.20 | 49.43 | 17.38x | 18.00 | 203.68 | 11.32x | 18.76 -> 271.56 |
| `BM_download_16MB_1c_none` | 499.77 | 133.96 | 3.73x | 32.94 | 121.91 | 3.70x | 33.26 -> 123.58 |
| `BM_upload_1MB_4c_none` | 152.00 | 16.44 | 9.25x | 25.78 | 229.96 | 8.92x | 26.11 -> 251.46 |
| `BM_download_1MB_4c_none` | 58.27 | 16.08 | 3.62x | 68.56 | 248.27 | 3.62x | 70.27 -> 256.73 |
| `BM_download_4MB_4c_none_limit1MBps` | 3112.10 | 3018.71 | 1.03x | 5.32 | 5.55 | 1.04x | 5.33 -> 5.55 |
| `BM_upload_8MB_1c_adaptive` | 442.06 | 22.75 | 19.43x | 18.59 | 326.63 | 17.57x | 18.78 -> 347.67 |
| `BM_download_8MB_1c_adaptive` | 165.59 | 22.49 | 7.36x | 39.89 | 280.42 | 7.03x | 45.27 -> 326.72 |

### Peak Memory Footprint (Server RSS p50 and Client Idle RSS)

NFR-04 budget is `100,000,000 + 1,000,000 * clients` bytes for server peak RSS;
NFR-05 budget is `50,000,000` bytes for single-client idle RSS.

| Benchmark Case | Baseline Server RSS p50 (MB) | Optimized Server RSS p50 (MB) | Optimized Client Idle Max (MB) | NFR-04 / NFR-05 Observation |
| --- | ---: | ---: | ---: | --- |
| `BM_upload_1MB_1c_none` | 10.22 | 11.01 | 7.06 | Within numeric budget |
| `BM_download_1MB_1c_none` | 11.16 | 11.27 | 7.06 | Within numeric budget |
| `BM_upload_16MB_1c_none` | 10.37 | 11.78 | 7.03 | Within numeric budget |
| `BM_download_16MB_1c_none` | 11.47 | 12.03 | 7.06 | Within numeric budget |
| `BM_upload_1MB_4c_none` | 11.89 | 14.96 | 7.37 | NFR-04 within budget (4-client aggregate driver) |
| `BM_download_1MB_4c_none` | 10.99 | 12.44 | 7.36 | NFR-04 within budget (4-client aggregate driver) |
| `BM_download_4MB_4c_none_limit1MBps` | 13.83 | 14.73 | 7.34 | NFR-04 within budget (4-client aggregate driver) |
| `BM_upload_8MB_1c_adaptive` | 9.62 | 11.26 | 7.05 | Within numeric budget |
| `BM_download_8MB_1c_adaptive` | 9.67 | 11.34 | 7.05 | Within numeric budget |

## Summary of Implemented Optimizations

1. **Sliding-Window Pipelining and Parallel Server Pipeline (#207)**:
   - Added configurable `pipeline_window` (default 16, valid range `[1, 64]`) on
     both `file_transfer_client` and `file_transfer_server`.
   - Enforced per-connection wire-byte in-flight budgets (`768 KiB`) on upload
     and download paths, compatible with `network_system` 1 MiB transport
     `send_queue` caps, while preserving `receive_budget` and `receive_slots`.
   - Replaced single-worker `server_pipeline` / promise serialization with a
     bounded multi-worker `thread::thread_pool` (4..16 workers) and non-blocking
     per-transfer chunk completion dispatch.

2. **File I/O, Staging, and Streaming Hashing (#208)**:
   - Replaced per-chunk open/seek/write/close cycles with persistent open file
     handles (`detail::random_access_file`) per active transfer, closing all
     handles prior to verification, rename, or cleanup.
   - Staged upload chunks inside co-located `.fts-staging-<id>` directories and
     finalized via `commit_file()` atomic `rename()` with `EXDEV` copy fallback.
   - Added `sha256_hasher` incremental SHA-256 (`EVP_sha256` with large buffered
     reads when OpenSSL is available, portable fallback otherwise), eliminated
     duplicate CRC32 and synchronous `sha256_file()` calls on `list()` /
     `begin_upload()`, added POSIX `stat`-keyed metadata hash caching on the
     server, and streamed local download chunks directly from open handles.

3. **Zero-Copy Codec, Context Reuse, and Throttling (#209)**:
   - Eliminated per-frame temporary buffer copies and `decode_frame()` payload
     duplication via pre-reserved codec buffers, `decode_frame_view()`, and move
     semantics on `pipeline_chunk` and `receive_bytes` spans.
   - Reused worker-local `compression_engine` instances and key-expanded
     OpenSSL `EVP_CIPHER_CTX` pools while strictly preserving unique per-chunk
     random IV generation.
   - Replaced fixed 2 ms sleep polling in bandwidth throttling with interruptible
     exact-wait calculations driven by `bandwidth_limiter::calculate_wait_time()`
     and `std::stop_token` / transfer shutdown wakeups.

## Post-Tier-4 Dependency Upgrade (`thread_system` P0-P3 + Final Tier 0-4 `main`) Re-measurement

After upgrading `cmake/dependency-revisions.json` to the final Tier 0-4
`origin/main` releases (`common_system` `31978e90`, `thread_system` `1e025c97`,
`logger_system` `aa67751e`, `container_system` `6d315e3e`, and `network_system`
`6cfb13a4`), refreshing `cmake/patches/logger-system-console-formatting.patch`,
and migrating `logging.h` / `logger_adapter.cpp` to `logger_system v1.0.0` APIs,
all 27 smoke benchmark runs passed verification on the same Apple M1 Release
environment. Note that pre-optimization `origin/main` (`33836d4e`) references
deprecated `logger_system` APIs removed in `aa67751e`, so baseline comparison
below uses the pre-optimization `33836d4e` smoke capture from the same host.

### Post-Tier-4 Smoke Results vs. Pre-Optimization Baseline

| Benchmark Case | Baseline p50 Lat (ms) | Post-Tier-4 p50 Lat (ms) | Latency Speedup vs. Base | Post-Tier-4 p50 Tput (MB/s) | Post-Tier-4 Mean Tput (MB/s) | Server RSS p50 (MB) | Client Idle Max (MB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `BM_upload_1MB_1c_none` | 70.20 | 10.61 | 6.62x | 98.49 | 98.66 | 10.58 | 7.06 |
| `BM_download_1MB_1c_none` | 32.67 | 9.15 | 3.57x | 96.04 | 105.29 | 11.11 | 7.06 |
| `BM_upload_16MB_1c_none` | 859.20 | 57.52 | 14.94x | 278.24 | 284.96 | 10.65 | 7.09 |
| `BM_download_16MB_1c_none` | 499.77 | 52.32 | 9.55x | 289.27 | 304.97 | 12.60 | 7.09 |
| `BM_upload_1MB_4c_none` | 152.00 | 30.14 | 5.04x | 133.51 | 134.10 | 14.17 | 7.39 |
| `BM_download_1MB_4c_none` | 58.27 | 22.95 | 2.54x | 176.59 | 185.65 | 14.01 | 7.36 |
| `BM_download_4MB_4c_none_limit1MBps` | 3112.10 | 3034.17 | 1.03x | 5.53 | 5.53 | 14.96 | 7.36 |
| `BM_upload_8MB_1c_adaptive` | 442.06 | 28.39 | 15.57x | 239.39 | 267.42 | 11.96 | 7.08 |
| `BM_download_8MB_1c_adaptive` | 165.59 | 25.79 | 6.42x | 322.13 | 323.72 | 12.57 | 7.08 |

## Verification Status

All automated unit, integration, quick-start, process-restart resume, and
sanitizer suites passed after the final code edit against the upgraded Tier 0-4
dependencies:

- **Release (`FILE_TRANS_ENABLE_ENCRYPTION=ON`, examples enabled)**: 1110/1110
  unit tests, 171/171 integration tests, `ProcessRestartResume` (`exit_code: 0`),
  and `tools/check_quick_start.py` verified (`exit_code: 0`).
- **Release (`FILE_TRANS_ENABLE_ENCRYPTION=OFF`)**: 864/864 unit tests, 149/149
  integration tests, and `ProcessRestartResume` passed (`exit_code: 0`).
- **ASan + UBSan (`Debug`, `ASAN_OPTIONS=detect_leaks=0:halt_on_error=1`, `UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1`)**:
  1110/1110 unit tests, 171/171 integration tests, and `ProcessRestartResume`
  passed (`exit_code: 0`).
- **TSan (`Debug`, `TSAN_OPTIONS=halt_on_error=1`)**:
  1110/1110 unit tests, 171/171 integration tests, `ProcessRestartResume`
  (`exit_code: 0`), and `DownloadControlTest.*:ConcurrentConnectionTest.*:ConcurrentStressTest.*`
  x3 repeat passed with 0 ThreadSanitizer warnings.

## Reproduction

```sh
python3 tools/bootstrap_dependencies.py --build-directory build-release --build-type Release --jobs 6
python3 tools/build_transfer_benchmarks.py --build build-release --dependency-build build-release
python3 tools/run_transfer_benchmarks.py --build build-release --profile smoke \
  --warmups 1 --repeats 2 --artifacts artifacts/smoke
```

## Historical Changes

| Version | Date | Summary |
| --- | --- | --- |
| 1.0.0 | 2026-12-20 | Initial loopback baseline covering issues #207, #208, and #209 |
| 1.1.0 | 2026-12-20 | Post-Tier-4 dependency upgrade re-measurement and verification (`thread_system` P0-P3 + final Tier 0-4 `main` pins) |
