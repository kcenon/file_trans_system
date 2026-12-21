---
doc_id: "FTS-PERF-003"
doc_title: "File Transfer System 성능 벤치마크"
doc_version: "1.1.0"
doc_date: "2026-12-21"
doc_status: "Released"
project: "file_trans_system"
category: "PERF"
---

# File Transfer System 성능 벤치마크

> **SSOT**: 이 문서는 `kcenon/file_trans_system`의 루프백 성능 벤치마크 요약을 제공합니다. 전체 환경 매니페스트, 케이스별 상세 표 및 재현 명령어는 [performance/BASELINE.kr.md](performance/BASELINE.kr.md) 및 [validation/PUBLIC_API_BENCHMARKS.md](validation/PUBLIC_API_BENCHMARKS.md)에 기록되어 있습니다.

**버전**: 1.1.0
**최종 업데이트**: 2026-12-21
**언어**: [English](BENCHMARKS.md) | **한국어**

---

## 요약

`tools/run_transfer_benchmarks.py`(`smoke` 프로파일: 케이스당 워밍업 1회 + 측정 2회, Release `-O3 -DNDEBUG`)를 사용하여 Apple M1(8 논리 CPU, 8 GiB RAM, macOS 27.2.1 `arm64`, Apple Clang 21.0.0) 루프백 TCP 환경에서 이슈 `#207`, `#208`, `#209` 최적화 및 Tier 0–4 `origin/main` 최종 의존성(`cmake/dependency-revisions.json`: `thread_system` P0–P3 + `logger_system` v1.0.0 + `network_system` `6cfb13a4`) 업그레이드 후 성능을 측정했습니다.

최적화 전 기준선(`33836d4e`) 대비 Tier 0–4 업그레이드 후 주요 결과:

- **16 MB 업로드 (`BM_upload_16MB_1c_none`)**: p50 **278.24 MB/s** (평균 **284.96 MB/s**, p50 지연 `57.52 ms`, 기준선 `859.20 ms` / `18.00 MB/s` 대비 지연시간 **14.94배** 단축)
- **16 MB 다운로드 (`BM_download_16MB_1c_none`)**: p50 **289.27 MB/s** (평균 **304.97 MB/s**, p50 지연 `52.32 ms`, 기준선 `499.77 ms` / `32.94 MB/s` 대비 지연시간 **9.55배** 단축)
- **8 MB 적응형 압축 업로드 (`BM_upload_8MB_1c_adaptive`)**: p50 **239.39 MB/s** (평균 **267.42 MB/s**, p50 지연 `28.39 ms`, 기준선 `442.06 ms` / `18.59 MB/s` 대비 **15.57배** 단축)
- **8 MB 적응형 압축 다운로드 (`BM_download_8MB_1c_adaptive`)**: p50 **322.13 MB/s** (평균 **323.72 MB/s**, p50 지연 `25.79 ms`, 기준선 `165.59 ms` / `39.89 MB/s` 대비 **6.42배** 단축)
- **검증 및 새니타이저**: 유닛 테스트 `1110/1110`, 통합 테스트 `171/171`, `ProcessRestartResume`, 및 macOS Debug ThreadSanitizer 전체 스위트에서 **경고 0건**으로 통과했습니다.

---

## Smoke 프로파일 비교 (Tier 0–4 업그레이드 후 vs. 최적화 전 기준선)

| 벤치마크 케이스 | 기준선 p50 지연 (ms) | Tier 0–4 후 p50 지연 (ms) | 지연시간 배율 | Tier 0–4 후 p50 처리량 (MB/s) | Tier 0–4 후 평균 처리량 (MB/s) | 서버 RSS p50 (MB) | 클라이언트 유휴 최대 RSS (MB) |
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

모든 27회 smoke 실행(9개 케이스 x (워밍업 1회 + 측정 2회))이 독립적인 대상 파일 바이트 크기 및 SHA-256 해시 검증을 통과했습니다. 처리량은 공개 API 호출부터 최종 검증 완료까지 십진 MB/s(`1,000,000` bytes/s) 단위로 보고됩니다.

---

## 구현된 최적화 요약 (#207–#209)

1. **슬라이딩 윈도우 파이프라이닝 및 병렬 서버 실행 (#207)**:
   - `file_transfer_client`와 `file_transfer_server`에 설정 가능한 `pipeline_window`(기본값 `16`, 허용 범위 `[1, 64]`), 연결당 `768 KiB` 인플라이트 와이어 바이트 예산, `8 MiB` 서버 수신 수락 예산을 적용했습니다.
   - 단일 워커 `server_pipeline` / promise 직렬화를 다중 워커 `kcenon::thread::thread_pool`(4..16 워커) 및 유계 `detail::pipeline_admission`(`64` 청크, 전역 `64 MiB`, 전송당 `32 MiB`)으로 대체했습니다.
2. **영속 파일 핸들, 동일 위치 스테이징 및 스트리밍 해싱 (#208)**:
   - 청크별 open/seek/write/close 반복을 전송당 영속 `detail::random_access_file` 핸들로 대체했습니다.
   - 업로드 청크를 동일 파일시스템 내 `.fts-staging-<id>` 디렉터리에 스테이징하고 `commit_file()`(`EXDEV` 크로스 디바이스 폴백 포함 원자적 `rename()`)로 확정합니다.
   - 증분형 `sha256_hasher`(`EVP_sha256` 대용량 버퍼 읽기) 및 POSIX `stat` 키 기반 서버 메타데이터 해시 캐시를 추가했습니다.
3. **제로 카피 코덱, 컨텍스트 재사용 및 인터럽트 가능 스로틀링 (#209)**:
   - 사전 예약된 코덱 버퍼와 `decode_frame_view()`로 프레임당 임시 버퍼 복사를 제거했습니다.
   - 워커 로컬 `compression_engine`과 키 확장된 OpenSSL `EVP_CIPHER_CTX` 풀을 재사용하되 청크별 고유 랜덤 IV 생성을 엄격히 유지합니다.
   - `bandwidth_limiter`의 2 ms 고정 슬립 폴링을 `std::stop_token`으로 즉시 중단 가능한 `calculate_wait_time()` 대기로 교체했습니다.

---

## 메모리 사용량 및 미검증 범위

- **NFR-04 / NFR-05 예산**: 모든 smoke 워크로드에서 서버 피크 RSS는 `10.58–14.96 MB`(예산 `100 MB + 1 MB * 클라이언트 수` 이내), 단일 클라이언트 유휴 RSS는 `7.06–7.09 MB`(예산 `50 MB` 이내)를 유지했습니다.
- **Full 프로파일 이력 실행 (2026-10-15)**: Apple M4 Max 루프백에서 1 GB 왕복 및 100 동시 클라이언트 포함 `44/44` 실행(`848` 영속 파일)이 모두 통과했습니다(`#207–#209` 이전 업로드 `19.45 +/- 0.25 MB/s`, 다운로드 `75.01 +/- 0.34 MB/s`; [validation/PUBLIC_API_BENCHMARKS.md](validation/PUBLIC_API_BENCHMARKS.md) 참조).
- **미측정 항목**: 전용 물리 NIC LAN 처리량(1 GB 파일 `>= 500 MB/s`), NFR-03 청크 처리 지연시간, NFR-06 코어당 CPU 효율, 독립 NFR-07/08 코덱 목표, NFR-09 텍스트 압축률, NFR-10 10K 파일 목록 조회 지연시간, Windows 검증 및 라이브 클라우드 엔드포인트는 아직 측정되지 않았습니다.

---

## 재현 방법

```sh
python3 tools/bootstrap_dependencies.py --build-directory build-release --build-type Release --jobs 6
python3 tools/build_transfer_benchmarks.py --build build-release --dependency-build build-release
python3 tools/run_transfer_benchmarks.py --build build-release --profile smoke \
  --warmups 1 --repeats 2 --artifacts artifacts/smoke
```

## 참고 문서

- [성능 기준선](performance/BASELINE.kr.md) — 최적화 전후 및 Tier 0–4 재측정 상세 표
- [공개 API 벤치마크](validation/PUBLIC_API_BENCHMARKS.md) — 측정 방법론 및 2026-10-15 100 클라이언트 프로파일
- [파이프라인 아키텍처](reference/pipeline-architecture.kr.md) — `thread_pool`, `pipeline_window` 및 수락 제어 경계
