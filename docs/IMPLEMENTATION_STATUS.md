---
doc_id: "FTS-QUAL-001"
doc_title: "Implementation and Validation Status"
doc_version: "1.1.0"
doc_date: "2026-12-21"
doc_status: "Released"
project: "file_trans_system"
category: "QUAL"
---

# Implementation and validation status

**Language:** **English** | [한국어](IMPLEMENTATION_STATUS.kr.md)

This implementation series tracks audit issues #175–#191 and subsequent
throughput/concurrency optimizations (#207–#209) with upgraded Tier 0–4
dependencies (`cmake/dependency-revisions.json`). Original issue closure alone
is not acceptance evidence; verified local and CI runs are recorded below and in
[performance/BASELINE.md](performance/BASELINE.md).

The PRD's seven phases are the shared roadmap for both READMEs. **Planned** means
requirements only; **Component** means isolated code/tests; **Integrated** means
the public API executes the feature; **Validated (scoped)** means the stated
workload passed. A validated workload does not certify every requirement in its
phase. No whole phase is marked complete.

<!-- roadmap:start -->
| PRD phase | Requirements | Current status and evidence | Remaining acceptance |
|---|---|---|---|
| 1. Core infrastructure | FR-08, FR-11, FR-14, FR-17/18 | Validated (scoped): codec, CRC/SHA, LZ4 and bounded `thread_pool` pipeline [#175–#178, #188, #207–#209](protocol/PIPELINE_CAPACITY.md) | NFR-03/07/08 absolute performance unmeasured [#190](https://github.com/kcenon/file_trans_system/issues/190) |
| 2. Server foundation | FR-01/03/05/07/16 | Validated (scoped): real storage, `.fts-staging-<id>` atomic commit, listing, quotas [#175–#179, #208](validation/REGRESSION_GATES.md) | Broad platform/service qualification; retention policies have component evidence only |
| 3. Client foundation | FR-02/03/05/07, NFR-13 | Validated (scoped): TCP transfers, sliding-window pipelining, failure handling and reconnect [#176–#179, #185, #207](protocol/RECONNECTION.md) | Optional authentication and TLS 1.3 NFR-16/17 remain open; reconnect does not imply resume |
| 4. Compression and resume | FR-09/11/14/15 | Validated (scoped): plain/encrypted process crash recovery, worker-local LZ4 and streaming SHA-256 [#183, #186, #208–#209](protocol/RESUME.md) | Subsecond recovery only measured on a small loopback fixture; large-prefix validation remains linear |
| 5. Advanced features | FR-04/06/10/12/13/16/18 | Validated (scoped): batch, progress, interruptible throttling, quotas and admission [#187–#188, #209](protocol/BATCH_TRANSFERS.md) | "Without degradation" and bandwidth-limiter tolerance need qualification; concurrent client runs pass locally [#190](validation/PUBLIC_API_BENCHMARKS.md) |
| 6. Integration and polish | PRD §10, NFR-01–10/22 | Validated (scoped): public monitoring/quota, logger v1.0.0, cloud/hybrid persistence, compiled examples [#189–#191](validation/REGRESSION_GATES.md) | CI line coverage gate passes; macOS Debug TSan passes with zero warnings across unit, integration, and stress suites; leak freedom, Windows, live cloud endpoints, and dedicated LAN remain unverified |
| 7. QUIC (optional) | PRD §9 phase 7, NFR-16 | Validated (scoped): parameterized TCP/QUIC public API routing via `quic_facade` with `tls_strict`, cert/SNI/ALPN rejection, cancellation, and shutdown [#184](protocol/TRANSPORTS.md) | Optional runtime feature (`FILE_TRANS_ENABLE_QUIC=OFF` by default; requires OpenSSL 3.5+); 0-RTT early data and connection migration remain separately qualified |
<!-- roadmap:end -->

The generated README tables use the same statuses, requirements and evidence.

## Acceptance boundaries

- Upload/download/list are real TCP operations. Tests wait for terminal outcomes
  and verify destination bytes and SHA-256; obtaining a handle is not completion.
  See [regression gates](validation/REGRESSION_GATES.md), including mutation proof.
- AES-256-GCM chunks use configured shared secrets, PBKDF2 for passwords and HKDF
  for per-transfer keys. This is not TLS 1.3, identity authentication or protection
  of every control message. See [encryption](protocol/ENCRYPTION.md), issue #183.
- Resume requires explicit checkpoint directories and resumable options; retained
  state has no automatic expiration. See [resume](protocol/RESUME.md), issue #186.
- Real S3 HTTP, multipart, ranges and presigned requests passed 34 local MinIO
  tests (#180/#181). AWS itself was not tested. GCS signed URL cryptography
  passed independent vectors (#182); live GCS is unavailable. Other GCS/Azure
  data operations retain unvalidated component/fallback paths; their example compilation
  is not cloud service validation.
- [Benchmarks](BENCHMARKS.md), [performance/BASELINE.md](performance/BASELINE.md),
  and [validation/PUBLIC_API_BENCHMARKS.md](validation/PUBLIC_API_BENCHMARKS.md)
  report loopback measurements with raw artifacts. Local component and loopback
  benchmarks do not prove dedicated physical-NIC LAN throughput (`>= 500 MB/s`),
  which remains an unmeasured target.
- GitHub Actions CI passes on `main` for Linux/macOS regression + MinIO tests
  (`ci.yml`), Linux sanitizers (`sanitizers.yml`), and the 80% line coverage gate
  (`coverage.yml`: `80.94%`, `16,556/20,455` executable lines on 2026-12-16).
  After upgrading `cmake/dependency-revisions.json` to the final Tier 0–4
  `origin/main` releases (`#207–#209`, `aa8d053`), macOS Debug TSan
  (`TSAN_OPTIONS=halt_on_error=1`) passed `1110/1110` unit tests, `171/171`
  integration tests, `ProcessRestartResume` (`exit_code: 0`), and x3 repeated
  `DownloadControlTest.*:ConcurrentConnectionTest.*:ConcurrentStressTest.*`
  runs with **0 ThreadSanitizer warnings** (historical 2026-10-15 errno
  reproducer preserved in
  [archive/validation/TSAN_ERRNO_REPRODUCER.md](archive/validation/TSAN_ERRNO_REPRODUCER.md)).
  ASan + UBSan (`detect_leaks=0`) and Release (`ENCRYPTION=ON/OFF`) suites also
  passed cleanly. When enabled with `-DFILE_TRANS_ENABLE_QUIC=ON` (OpenSSL 3.5+),
  public QUIC routing via `quic_facade` passes parameterized upload/list/download
  byte-parity, TLS/SNI/ALPN rejection, connect cancellation, and clean shutdown
  checks. Leak freedom, Windows, live cloud endpoints (AWS/GCS/Azure), QUIC 0-RTT
  / migration, and dedicated LAN remain unverified.
- [Quick Start sources](../examples/quick_start_client.cpp) compile with the
  public headers. Both READMEs are generated from these sources and this roadmap;
  CI checks synchronization, builds examples and executes a verified round trip.

## Scope of issues #175–#191 and #207–#209

Issues #175–#188 established scoped local validation; historical
point-in-time reports are archived at
[archive/validation/ISSUES_175_191.md](archive/validation/ISSUES_175_191.md),
[archive/validation/FOLLOWUP_176_190.md](archive/validation/FOLLOWUP_176_190.md),
and
[archive/validation/CONTINUATION_176_190.md](archive/validation/CONTINUATION_176_190.md).
#184 enables selectable public TCP/QUIC routing over OpenSSL 3.5+ `quic_facade` when built with `-DFILE_TRANS_ENABLE_QUIC=ON`. #189 supplies regression and quality
gates, and #190 supplies reproducible benchmarks. Issues #207–#209 added
sliding-window pipelining (`pipeline_window` default 16 `[1..64]`, `768 KiB`
wire cap, `kcenon::thread::thread_pool` workers), persistent
`detail::random_access_file` I/O with `.fts-staging-<id>` atomic commit and
streaming `sha256_hasher`, and zero-copy `decode_frame_view()` / context reuse
([performance/BASELINE.md](performance/BASELINE.md)).
