---
doc_id: "FTS-PERF-002"
doc_title: "File Transfer System Performance Benchmarks"
doc_version: "1.1.0"
doc_date: "2026-12-21"
doc_status: "Released"
project: "file_trans_system"
category: "PERF"
---

# File Transfer System Performance Benchmarks

> **SSOT**: This document summarizes measured loopback benchmarks for `kcenon/file_trans_system`. Complete environment manifests, per-case tables, and verification commands are recorded in [performance/BASELINE.md](performance/BASELINE.md) and [validation/PUBLIC_API_BENCHMARKS.md](validation/PUBLIC_API_BENCHMARKS.md).

**Version**: 1.1.0
**Last Updated**: 2026-12-21
**Language**: **English** | [한국어](BENCHMARKS.kr.md)

---

## Executive Summary

Loopback TCP benchmarks (`tools/run_transfer_benchmarks.py`, `smoke` profile: 1 warmup + 2 measured repetitions per case, Release `-O3 -DNDEBUG`) were collected on Apple M1 (8 logical CPUs, 8 GiB RAM, macOS 27.2.1 `arm64`, Apple Clang 21.0.0) across issues `#207`, `#208`, and `#209` and re-measured after upgrading `cmake/dependency-revisions.json` to the final Tier 0–4 `origin/main` releases (`thread_system` P0–P3 + `logger_system` v1.0.0 + `network_system` `6cfb13a4`).

Key post-Tier-4 loopback highlights vs. pre-optimization baseline (`33836d4e`):

- **16 MB Upload (`BM_upload_16MB_1c_none`)**: **278.24 MB/s** p50 (**284.96 MB/s** mean, `57.52 ms` p50, **14.94x** latency speedup over `859.20 ms` / `18.00 MB/s` baseline)
- **16 MB Download (`BM_download_16MB_1c_none`)**: **289.27 MB/s** p50 (**304.97 MB/s** mean, `52.32 ms` p50, **9.55x** latency speedup over `499.77 ms` / `32.94 MB/s` baseline)
- **8 MB Adaptive Upload (`BM_upload_8MB_1c_adaptive`)**: **239.39 MB/s** p50 (**267.42 MB/s** mean, `28.39 ms` p50, **15.57x** latency speedup over `442.06 ms` / `18.59 MB/s` baseline)
- **8 MB Adaptive Download (`BM_download_8MB_1c_adaptive`)**: **322.13 MB/s** p50 (**323.72 MB/s** mean, `25.79 ms` p50, **6.42x** latency speedup over `165.59 ms` / `39.89 MB/s` baseline)
- **Verification & Sanitizers**: `1110/1110` unit tests, `171/171` integration tests, `ProcessRestartResume`, and macOS Debug ThreadSanitizer (`0` warnings across full unit, integration, and repeated stress suites).

---

## Smoke Profile Comparison (Post-Tier-4 vs. Pre-Optimization Baseline)

| Benchmark Case | Baseline p50 Lat (ms) | Post-Tier-4 p50 Lat (ms) | Latency Speedup | Post-Tier-4 p50 Tput (MB/s) | Post-Tier-4 Mean Tput (MB/s) | Server RSS p50 (MB) | Client Idle Max (MB) |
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

All 27 smoke runs (9 cases x (1 warmup + 2 measured)) passed independent destination byte-size and SHA-256 verification. Throughput is reported in decimal MB/s (`1,000,000` bytes/s) from API invocation through verified terminal completion.

---

## Optimization Summary (#207–#209)

1. **Sliding-Window Pipelining & Parallel Server Execution (#207)**:
   - Added configurable `pipeline_window` (default `16`, valid range `[1, 64]`) on `file_transfer_client` and `file_transfer_server` with a `768 KiB` per-connection wire-byte in-flight budget and `8 MiB` server receive admission budget.
   - Replaced single-worker `server_pipeline` / promise serialization with a multi-worker `kcenon::thread::thread_pool` (4..16 workers) and bounded `detail::pipeline_admission` (`64` chunks, `64 MiB` global, `32 MiB` per transfer).
2. **Persistent I/O, Co-Located Staging & Streaming Hashing (#208)**:
   - Replaced per-chunk open/seek/write/close cycles with persistent `detail::random_access_file` handles per transfer.
   - Staged upload chunks in co-located `.fts-staging-<id>` directories and finalized atomically with `commit_file()` (`rename()` with `EXDEV` cross-device fallback).
   - Added incremental `sha256_hasher` (`EVP_sha256` buffered reads) and `stat`-keyed server metadata hash caching.
3. **Zero-Copy Codec, Context Reuse & Interruptible Throttling (#209)**:
   - Eliminated per-frame buffer copies via pre-reserved codec buffers and `decode_frame_view()`.
   - Reused worker-local `compression_engine` instances and key-expanded OpenSSL `EVP_CIPHER_CTX` pools while preserving per-chunk unique random IVs.
   - Replaced 2 ms sleep polling in `bandwidth_limiter` with `calculate_wait_time()` interrupted by `std::stop_token`.

---

## Memory Footprint & Open Qualification Boundaries

- **NFR-04 / NFR-05 Budgets**: Server peak RSS remained `10.58–14.96 MB` across all smoke cases (within the `100 MB + 1 MB * clients` budget), and single-client idle RSS remained `7.06–7.09 MB` (within the `50 MB` budget).
- **Full-Profile Historical Run (2026-10-15)**: All `44/44` runs (`848` persisted files, including 1 GB round trips and 100 concurrent clients) passed on Apple M4 Max loopback (`19.45 +/- 0.25 MB/s` upload, `75.01 +/- 0.34 MB/s` download prior to `#207–#209`); see [validation/PUBLIC_API_BENCHMARKS.md](validation/PUBLIC_API_BENCHMARKS.md).
- **Remaining Unmeasured Targets**: Dedicated physical-NIC LAN throughput (`>= 500 MB/s` for 1 GB files), NFR-03 per-chunk processing latency, NFR-06 per-core CPU efficiency, isolated NFR-07/08 codec targets, NFR-09 text ratio, NFR-10 10K-file listing latency, Windows validation, and live cloud provider endpoints remain unmeasured.

---

## Reproduction

```sh
python3 tools/bootstrap_dependencies.py --build-directory build-release --build-type Release --jobs 6
python3 tools/build_transfer_benchmarks.py --build build-release --dependency-build build-release
python3 tools/run_transfer_benchmarks.py --build build-release --profile smoke \
  --warmups 1 --repeats 2 --artifacts artifacts/smoke
```

## See Also

- [Performance Baseline](performance/BASELINE.md) — Pre/post-optimization and post-Tier-4 tables
- [Public API Benchmarks](validation/PUBLIC_API_BENCHMARKS.md) — Methodology and 2026-10-15 100-client full profile
- [Pipeline Architecture](reference/pipeline-architecture.md) — `thread_pool`, `pipeline_window`, and admission bounds
