# Implementation and validation status

This implementation series follows audit issues #175–#191. The repository
was subsequently unarchived with owner authorization (do not infer a long-term
maintenance commitment beyond the current active repository state). Original
issue closure is not acceptance evidence.

The PRD's seven phases are the shared roadmap for both READMEs. **Planned** means
requirements only; **Component** means isolated code/tests; **Integrated** means
the public API executes the feature; **Validated (scoped)** means the stated
workload passed. A validated workload does not certify every requirement in its
phase. No whole phase is marked complete.

<!-- roadmap:start -->
| PRD phase | Requirements | Current status and evidence | Remaining acceptance |
|---|---|---|---|
| 1. Core infrastructure | FR-08, FR-11, FR-14, FR-17/18 | Validated (scoped): codec, CRC/SHA, LZ4 and bounded pipeline [#175–#178, #188](protocol/PIPELINE_CAPACITY.md) | NFR-03/07/08 absolute performance unmeasured [#190](https://github.com/kcenon/file_trans_system/issues/190) |
| 2. Server foundation | FR-01/03/05/07/16 | Validated (scoped): real storage, requests, listing, quotas [#175–#179](validation/REGRESSION_GATES.md) | Broad platform/service qualification; retention policies have component evidence only |
| 3. Client foundation | FR-02/03/05/07, NFR-13 | Validated (scoped): TCP transfers, failure handling and reconnect [#176–#179, #185](protocol/RECONNECTION.md) | Optional authentication and TLS 1.3 NFR-16/17 remain open; reconnect does not imply resume |
| 4. Compression and resume | FR-09/11/14/15 | Validated (scoped): plain/encrypted process crash recovery and compression [#183, #186](protocol/RESUME.md) | Subsecond recovery only measured on a small loopback fixture; large-prefix validation remains linear |
| 5. Advanced features | FR-04/06/10/12/13/16/18 | Validated (scoped): batch, progress, throttling, quotas and admission [#187–#188](protocol/BATCH_TRANSFERS.md) | “Without degradation” and 5% bandwidth tolerance need qualification; 100-client uploads and downloads now all pass [#190](validation/PUBLIC_API_BENCHMARKS.md) |
| 6. Integration and polish | PRD §10, NFR-01–10/22 | Validated (scoped): public monitoring/quota, logger, cloud/hybrid persistence and compiled examples [#189–#191](validation/CONTINUATION_176_190.md) | Line coverage gate passes in CI (80.94%, 16556/20455 lines on 2026-12-16; PR #192 at 80.11%); full macOS TSAN fails on reproduced errno runtime reports; leak freedom, Windows, live cloud endpoints, and dedicated LAN remain unverified |
| 7. QUIC (optional) | PRD §9 phase 7, NFR-16 | Component: public transport selection and repaired QUIC timeout cleanup [#184](protocol/TRANSPORTS.md) | QUIC handshake/key installation and certificate/UDP routing remain blocked in pinned dependency; 0-RTT/migration unvalidated |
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
- [Benchmarks](validation/PUBLIC_API_BENCHMARKS.md) report loopback measurements
  with raw artifacts. Local component benchmarks do not prove LAN throughput.
  The original 500 MB/s requirement remains a target, not a certified capability.
- GitHub Actions CI passes on `main` (`2e6462a`, 2026-12-16) for Linux/macOS
  regression + MinIO tests (`ci.yml` run `49727893289`), Linux sanitizers
  (`sanitizers.yml` run `49727893301`), and the 80% line coverage gate
  (`coverage.yml` run `49727893380`: 16,556/20,455 executable lines, 80.94%;
  PR #192 commit `14e384c` also passed at 80.11%). Full macOS/Darwin TSAN still
  fails on reproduced `errno` runtime reports (`validation/TSAN_ERRNO_REPRODUCER.md`),
  and leak freedom, Windows, live cloud endpoints (AWS/GCS/Azure), QUIC
  handshake/routing, and dedicated LAN remain unverified.
- [Quick Start sources](../examples/quick_start_client.cpp) compile with the
  public headers. Both READMEs are generated from these sources and this roadmap;
  CI checks synchronization, builds examples and executes a verified round trip.

## Scope of issues #175–#191

Issues #175–#183 and #185–#188 have implemented behavior with scoped local
validation; follow-up details are in the [2026-10-15 report](validation/FOLLOWUP_176_190.md)
and the [additional policy/cache/HTTP validation](validation/CONTINUATION_176_190.md).
#184 retains a QUIC dependency blocker. #189 supplies real regression
and quality gates but does not yet meet coverage/TSAN acceptance. #190 supplies
reproducible measurements; dedicated LAN and stable dedicated-host regression
baselines remain unavailable. #191 corrects examples and records these gaps
without declaring the entire original plan complete.
