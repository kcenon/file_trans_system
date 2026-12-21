---
doc_id: "FTS-PERF-004"
doc_title: "File Transfer System 성능 기준선"
doc_version: "1.1.0"
doc_date: "2026-12-20"
doc_status: "Released"
project: "file_trans_system"
category: "PERF"
---

# File Transfer System 성능 기준선

이 문서는 `perf/tier5-file-trans-optimizations` 브랜치에서 이슈 #207, #208, #209를 위해 구현된 처리량, I/O 및 핫패스 최적화 전후의 `kcenon/file_trans_system` 루프백 성능 기준선을 기록합니다.

> **언어:** [English](BASELINE.md) | **한국어**

## 측정 환경 및 범위

`tools/run_transfer_benchmarks.py`의 `smoke` 프로파일(케이스당 워밍업 1회 및 측정 반복 2회)을 사용하여 루프백 TCP(`127.0.0.1`) 환경의 Release 트리 외부 빌드에서 측정치를 수집했습니다:

- 기준 커밋 (`main`): `33836d4e2ca343361ccc088dc70fd9379c39c97f`
- OS / 아키텍처: macOS 27.2.1 (`arm64`)
- CPU / 논리 CPU: Apple M1 (8 논리 CPU)
- 물리 메모리: 8,589,934,592 bytes (8 GiB)
- 컴파일러: Apple Clang 21.0.0 (`clang-2100.4.1.1`)
- 빌드 유형: `Release` (`-O3 -DNDEBUG`), LZ4 활성화, QUIC 비활성화, 256 KiB 청크 크기
- 전송 / 저장소: 루프백 평문 TCP, 로컬 임시 파일시스템

### 범위 참고

- 타이밍은 공개 API 호출(`upload_file` / `download_file`)부터 검증 완료 시점까지 측정하며, 연결 수립 및 외부 데이터셋 해싱은 전송 시간에서 제외됩니다.
- 처리량(`MB/s`)은 `aggregate_payload_MB_per_second` 기준 유효 페이로드의 십진 `1,000,000` bytes/s로 보고됩니다.
- 지연시간(`ms`)과 서버 피크 RSS(`MB`, `1,000,000` bytes)는 `.github/workflows/performance-regression.yml`에 따라 변환된 중앙값(`p50`)입니다.
- 전용 LAN 목표(1 GB 파일 기준 NFR-01 / NFR-02 / PERF-001 / PERF-002 >= 500 MB/s)는 전용 물리 NIC 호스트가 필요하며 루프백에서는 미측정 상태입니다.

## 최적화 전 vs. 최적화 후 결과 (Smoke 프로파일)

전체 27회 벤치마크 실행(9개 케이스 * (워밍업 1회 + 측정 2회))이 기준(`main`) 및 최적화(`perf/tier5-file-trans-optimizations`) 빌드 모두에서 독립적인 대상 바이트 크기 및 SHA-256 검증을 통과했으며, 모든 워크로드에서 회귀 0건을 기록했습니다.

### 지연시간 및 처리량 비교 (p50 / 평균)

| 벤치마크 케이스 | 기준 p50 지연 (ms) | 최적화 p50 지연 (ms) | 지연시간 배율 | 기준 p50 처리량 (MB/s) | 최적화 p50 처리량 (MB/s) | p50 처리량 배율 | 평균 처리량 (기준 -> Head MB/s) |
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

### 피크 메모리 사용량 (서버 RSS p50 및 클라이언트 유휴 RSS)

NFR-04 예산은 서버 피크 RSS `100,000,000 + 1,000,000 * 클라이언트 수` bytes이며, NFR-05 예산은 단일 클라이언트 유휴 RSS `50,000,000` bytes입니다.

| 벤치마크 케이스 | 기준 서버 RSS p50 (MB) | 최적화 서버 RSS p50 (MB) | 최적화 클라이언트 유휴 최대 (MB) | NFR-04 / NFR-05 관측 결과 |
| --- | ---: | ---: | ---: | --- |
| `BM_upload_1MB_1c_none` | 10.22 | 11.01 | 7.06 | 수치 예산 이내 |
| `BM_download_1MB_1c_none` | 11.16 | 11.27 | 7.06 | 수치 예산 이내 |
| `BM_upload_16MB_1c_none` | 10.37 | 11.78 | 7.03 | 수치 예산 이내 |
| `BM_download_16MB_1c_none` | 11.47 | 12.03 | 7.06 | 수치 예산 이내 |
| `BM_upload_1MB_4c_none` | 11.89 | 14.96 | 7.37 | NFR-04 예산 이내 (4-클라이언트 집합 드라이버) |
| `BM_download_1MB_4c_none` | 10.99 | 12.44 | 7.36 | NFR-04 예산 이내 (4-클라이언트 집합 드라이버) |
| `BM_download_4MB_4c_none_limit1MBps` | 13.83 | 14.73 | 7.34 | NFR-04 예산 이내 (4-클라이언트 집합 드라이버) |
| `BM_upload_8MB_1c_adaptive` | 9.62 | 11.26 | 7.05 | 수치 예산 이내 |
| `BM_download_8MB_1c_adaptive` | 9.67 | 11.34 | 7.05 | 수치 예산 이내 |

## 구현된 최적화 요약

1. **슬라이딩 윈도우 파이프라이닝 및 병렬 서버 파이프라인 (#207)**:
   - `file_transfer_client`와 `file_transfer_server` 양쪽에 설정 가능한 `pipeline_window`(기본값 16, 유효 범위 `[1, 64]`)를 추가했습니다.
   - `receive_budget` 및 `receive_slots`를 유지하면서 `network_system` 1 MiB 전송 `send_queue` 상한과 호환되도록 업로드 및 다운로드 경로에 연결당 인플라이트 와이어 바이트 예산(`768 KiB`)을 적용했습니다.
   - 단일 워커 `server_pipeline` / promise 직렬화를 유계 다중 워커 `thread::thread_pool`(4..16 워커)과 비차단 전송별 청크 완료 디스패치로 교체했습니다.

2. **파일 I/O, 스테이징 및 스트리밍 해싱 (#208)**:
   - 청크별 open/seek/write/close 주기를 활성 전송당 영속 열림 파일 핸들(`detail::random_access_file`)로 교체하고, 검증/이름 변경/정리 전에 모든 핸들을 닫습니다.
   - 업로드 청크를 동일 위치의 `.fts-staging-<id>` 디렉터리 내부에 스테이징하고 `EXDEV` 복사 폴백이 포함된 `commit_file()` 원자적 `rename()`으로 최종 확정합니다.
   - `sha256_hasher` 증분 SHA-256(OpenSSL 사용 가능 시 대용량 버퍼 읽기를 지원하는 `EVP_sha256`, 그 외 이식 가능한 폴백)을 추가하고, `list()` / `begin_upload()`의 중복 CRC32 및 동기식 `sha256_file()` 호출을 제거했으며, 서버에 POSIX `stat` 키 기반 메타데이터 해시 캐싱을 추가하고, 로컬 다운로드 청크를 열림 핸들에서 직접 스트리밍했습니다.

3. **제로 카피 코덱, 컨텍스트 재사용 및 스로틀링 (#209)**:
   - 사전 예약된 코덱 버퍼, `decode_frame_view()`, `pipeline_chunk` 및 `receive_bytes` 스팬의 이동 시맨틱을 통해 프레임별 임시 버퍼 복사와 `decode_frame()` 페이로드 중복을 제거했습니다.
   - 청크별 고유 랜덤 IV 생성을 엄격히 유지하면서 워커 로컬 `compression_engine` 인스턴스와 키 확장된 OpenSSL `EVP_CIPHER_CTX` 풀을 재사용했습니다.
   - 대역폭 스로틀링의 고정 2 ms 슬립 폴링을 `bandwidth_limiter::calculate_wait_time()` 및 `std::stop_token` / 전송 종료 웨이크업 기반의 인터럽트 가능한 정확한 대기 계산으로 교체했습니다.

## Tier 4 이후 의존성 업그레이드(`thread_system` P0–P3 + 최종 Tier 0–4 `main`) 재측정

`cmake/dependency-revisions.json`을 최종 Tier 0–4 `origin/main` 릴리스(`common_system` `31978e90`, `thread_system` `1e025c97`, `logger_system` `aa67751e`, `container_system` `6d315e3e`, `network_system` `6cfb13a4`)로 업그레이드하고, `cmake/patches/logger-system-console-formatting.patch`를 갱신하며 `logging.h` / `logger_adapter.cpp`를 `logger_system v1.0.0` API로 마이그레이션한 뒤, 동일한 Apple M1 Release 환경에서 전체 27회 smoke 벤치마크가 검증을 통과했습니다. 최적화 전 `origin/main`(`33836d4e`)은 `aa67751e`에서 제거된 deprecated `logger_system` API를 참조하므로 아래 기준선 비교는 동일 호스트의 최적화 전 `33836d4e` smoke 측정값을 사용합니다.

### Tier 4 이후 Smoke 결과 vs. 최적화 전 기준선

| 벤치마크 케이스 | 기준선 p50 지연 (ms) | Tier 4 후 p50 지연 (ms) | 기준 대비 지연 배율 | Tier 4 후 p50 처리량 (MB/s) | Tier 4 후 평균 처리량 (MB/s) | 서버 RSS p50 (MB) | 클라이언트 유휴 최대 (MB) |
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

## 검증 상태

업그레이드된 Tier 0–4 의존성 기준으로 최종 코드 편집 후 모든 자동화된 유닛, 통합, quick-start, 프로세스 재시작 이어받기 및 새니타이저 스위트가 통과했습니다:

- **Release (`FILE_TRANS_ENABLE_ENCRYPTION=ON`, 예제 활성화)**: 유닛 테스트 1110/1110, 통합 테스트 171/171, `ProcessRestartResume` (`exit_code: 0`) 및 `tools/check_quick_start.py` 검증 통과 (`exit_code: 0`).
- **Release (`FILE_TRANS_ENABLE_ENCRYPTION=OFF`)**: 유닛 테스트 864/864, 통합 테스트 149/149 및 `ProcessRestartResume` 통과 (`exit_code: 0`).
- **ASan + UBSan (`Debug`, `ASAN_OPTIONS=detect_leaks=0:halt_on_error=1`, `UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1`)**: 유닛 테스트 1110/1110, 통합 테스트 171/171 및 `ProcessRestartResume` 통과 (`exit_code: 0`).
- **TSan (`Debug`, `TSAN_OPTIONS=halt_on_error=1`)**: 유닛 테스트 1110/1110, 통합 테스트 171/171, `ProcessRestartResume` (`exit_code: 0`) 및 `DownloadControlTest.*:ConcurrentConnectionTest.*:ConcurrentStressTest.*` 3회 반복이 ThreadSanitizer 경고 0건으로 통과했습니다.

## 재현 방법

```sh
python3 tools/bootstrap_dependencies.py --build-directory build-release --build-type Release --jobs 6
python3 tools/build_transfer_benchmarks.py --build build-release --dependency-build build-release
python3 tools/run_transfer_benchmarks.py --build build-release --profile smoke \
  --warmups 1 --repeats 2 --artifacts artifacts/smoke
```

## 변경 이력

| 버전 | 날짜 | 요약 |
| --- | --- | --- |
| 1.0.0 | 2026-12-20 | 이슈 #207, #208, #209를 다루는 초기 루프백 기준선 |
| 1.1.0 | 2026-12-20 | Tier 4 이후 의존성 업그레이드 재측정 및 검증 (`thread_system` P0–P3 + 최종 Tier 0–4 `main` 고정 리비전) |
