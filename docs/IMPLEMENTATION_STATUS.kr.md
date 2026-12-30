---
doc_id: "FTS-QUAL-002"
doc_title: "구현 및 검증 현황"
doc_version: "1.1.0"
doc_date: "2026-12-21"
doc_status: "Released"
project: "file_trans_system"
category: "QUAL"
---

# 구현 및 검증 현황

**언어:** [English](IMPLEMENTATION_STATUS.md) | **한국어**

이 문서는 감사 이슈 #175–#191 및 후속 처리량/동시성 최적화(#207–#209), 그리고 업그레이드된 Tier 0–4 의존성(`cmake/dependency-revisions.json`) 기준의 구현 및 검증 현황을 기록합니다. 원 이슈의 종료 자체가 인수 증거가 아니며, 검증된 로컬 및 CI 실행 결과는 아래 및 [performance/BASELINE.kr.md](performance/BASELINE.kr.md)에 기록되어 있습니다.

PRD의 7개 단계는 영문/국문 README가 공유하는 로드맵입니다. **Planned**는 요구사항 정의 단계, **Component**는 격리된 코드/테스트 수준, **Integrated**는 공개 API를 통한 기능 실행 수준, **Validated (scoped)**는 명시된 워크로드 통과를 의미하며 해당 단계의 모든 요구사항 인증을 뜻하지는 않습니다.

## PRD 단계별 구현 현황

| PRD 단계 | 요구사항 | 현재 상태 및 근거 | 잔여 인수 항목 |
|---|---|---|---|
| 1. 코어 인프라 | FR-08, FR-11, FR-14, FR-17/18 | Validated (scoped): 코덱, CRC/SHA, LZ4 및 유계 `thread_pool` 파이프라인 [#175–#178, #188, #207–#209](protocol/PIPELINE_CAPACITY.md) | NFR-03/07/08 절대 성능 수치 미측정 [#190](https://github.com/kcenon/file_trans_system/issues/190) |
| 2. 서버 기반 | FR-01/03/05/07/16 | Validated (scoped): 실제 저장소, `.fts-staging-<id>` 원자적 커밋, 목록 조회, 쿼터 [#175–#179, #208](validation/REGRESSION_GATES.md) | 광범위 플랫폼/서비스 자격 검증; 보존 정책은 컴포넌트 검증만 존재 |
| 3. 클라이언트 기반 | FR-02/03/05/07, NFR-13 | Validated (scoped): TCP 전송, 슬라이딩 윈도우 파이프라이닝, 오류 처리 및 재연결 [#176–#179, #185, #207](protocol/RECONNECTION.md) | 선택적 인증 및 TLS 1.3 NFR-16/17 미해결; 재연결이 자동 이어받기를 의미하지 않음 |
| 4. 압축 및 이어받기 | FR-09/11/14/15 | Validated (scoped): 평문/암호화 프로세스 충돌 복구, 워커 로컬 LZ4 및 스트리밍 SHA-256 [#183, #186, #208–#209](protocol/RESUME.md) | 1초 미만 복구는 소규모 루프백 픽스처에서만 측정됨; 대용량 프리픽스 검증은 선형 |
| 5. 고급 기능 | FR-04/06/10/12/13/16/18 | Validated (scoped): 배치, 진행률, 인터럽트 가능 스로틀링, 쿼터 및 수락 제어 [#187–#188, #209](protocol/BATCH_TRANSFERS.md) | "성능 저하 없음" 및 대역폭 제한기 허용 오차 검증 필요; 다중 클라이언트 동시 실행은 로컬 통과 [#190](validation/PUBLIC_API_BENCHMARKS.md) |
| 6. 통합 및 마감 | PRD §10, NFR-01–10/22 | Validated (scoped): 공개 모니터링/쿼터, logger v1.0.0, 클라우드/하이브리드 영속화, 컴파일 예제 [#189–#191](validation/REGRESSION_GATES.md) | CI 라인 커버리지 게이트 통과; macOS Debug TSan 전체 유닛/통합/스트레스 스위트 경고 0건 통과; 누수 부재, Windows, 라이브 클라우드, 전용 LAN 미검증 |
| 7. QUIC (선택) | PRD §9 단계 7, NFR-16 | Validated (scoped): `quic_facade` 및 `tls_strict` 기반 공개 API TCP/QUIC 선택 라우팅, 인증서/SNI/ALPN 검증, 취소 및 정상 종료 검증 [#184](protocol/TRANSPORTS.md) | 선택 기능(`FILE_TRANS_ENABLE_QUIC=OFF` 기본값, OpenSSL 3.5+ 필요); 0-RTT 조기 데이터 및 연결 마이그레이션은 별도 검증 대상 |

## 인수 경계 및 제한사항

- 업로드/다운로드/목록 조회는 실제 TCP 연산입니다. 테스트는 종료 상태를 대기하고 대상 바이트 및 SHA-256을 검증하며, 핸들 획득만으로는 완료로 간주하지 않습니다([regression gates](validation/REGRESSION_GATES.md) 참조).
- AES-256-GCM 청크는 설정된 사전 공유 키, 비밀번호용 PBKDF2, 전송별 키용 HKDF를 사용합니다. 이는 TLS 1.3, 신원 인증 또는 모든 제어 메시지의 보호를 대체하지 않습니다([encryption](protocol/ENCRYPTION.md), 이슈 #183).
- 이어받기는 명시적 체크포인트 디렉터리와 재개 옵션을 필요로 하며, 저장된 상태의 자동 만료는 없습니다([resume](protocol/RESUME.md), 이슈 #186).
- S3 HTTP, 멀티파트, 범위 요청 및 서명된 요청은 로컬 MinIO 34개 테스트를 통과했습니다(#180/#181). AWS 라이브 환경은 테스트되지 않았습니다. GCS 서명 URL 암호화는 독립 벡터를 통과했으며(#182), 라이브 GCS/Azure 엔드포인트는 미검증 상태입니다.
- [BENCHMARKS.kr.md](BENCHMARKS.kr.md), [performance/BASELINE.kr.md](performance/BASELINE.kr.md) 및 [validation/PUBLIC_API_BENCHMARKS.md](validation/PUBLIC_API_BENCHMARKS.md)는 원시 아티팩트가 포함된 루프백 측정치를 보고합니다. 로컬 루프백 벤치마크는 전용 물리 NIC LAN 처리량(`>= 500 MB/s`)을 증명하지 않으며, 해당 목표는 미측정 상태로 남아 있습니다.
- GitHub Actions CI는 `main`에서 Linux/macOS 회귀 + MinIO 테스트(`ci.yml`), Linux 새니타이저(`sanitizers.yml`), 80% 라인 커버리지 게이트(`coverage.yml`: `80.94%`, 2026-12-16 기준 `16,556/20,455` 실행 라인)를 통과했습니다. `cmake/dependency-revisions.json`을 최종 Tier 0–4 `origin/main` 릴리스(`#207–#209`, `aa8d053`)로 업그레이드한 이후, macOS Debug TSan(`TSAN_OPTIONS=halt_on_error=1`)은 `1110/1110` 유닛 테스트, `171/171` 통합 테스트, `ProcessRestartResume`(`exit_code: 0`) 및 `DownloadControlTest.*:ConcurrentConnectionTest.*:ConcurrentStressTest.*` 3회 반복 실행을 **ThreadSanitizer 경고 0건**으로 통과했습니다(이전 2026-10-15 errno 재현 보고서는 [archive/validation/TSAN_ERRNO_REPRODUCER.md](archive/validation/TSAN_ERRNO_REPRODUCER.md)에 보존됨). ASan + UBSan(`detect_leaks=0`) 및 Release(`ENCRYPTION=ON/OFF`) 스위트 역시 모두 통과했습니다. OpenSSL 3.5+ 환경에서 `-DFILE_TRANS_ENABLE_QUIC=ON`으로 빌드하면 `quic_facade` 기반 공개 QUIC 라우팅의 업로드/목록/다운로드 바이트 동등성, TLS/SNI/ALPN 거부, 연결 취소 및 정상 종료가 검증됩니다. 누수 부재 증명, Windows, 라이브 클라우드(AWS/GCS/Azure), QUIC 0-RTT/마이그레이션 및 전용 LAN은 미검증입니다.
- [Quick Start 예제](../examples/quick_start_client.cpp)는 공개 헤더로 컴파일되며, CI가 동기화, 예제 빌드 및 검증된 왕복 전송을 실행합니다.

## 이슈 #175–#191 및 #207–#209 범위

이슈 #175–#188은 범위 지정된 로컬 검증을 확립했으며, 시점 보고서는 [archive/validation/ISSUES_175_191.md](archive/validation/ISSUES_175_191.md), [archive/validation/FOLLOWUP_176_190.md](archive/validation/FOLLOWUP_176_190.md), [archive/validation/CONTINUATION_176_190.md](archive/validation/CONTINUATION_176_190.md)에 아카이브되었습니다. #184는 `-DFILE_TRANS_ENABLE_QUIC=ON` 빌드 시 OpenSSL 3.5+ `quic_facade` 기반 공개 TCP/QUIC 선택 라우팅을 활성화하며, #189는 회귀/품질 게이트를, #190은 재현 가능한 벤치마크를 제공합니다. 이슈 #207–#209는 슬라이딩 윈도우 파이프라이닝(`pipeline_window` 기본 16 `[1..64]`, `768 KiB` 와이어 상한, `kcenon::thread::thread_pool` 워커), `detail::random_access_file` + `.fts-staging-<id>` 원자적 커밋 + 증분 `sha256_hasher`, 제로 카피 `decode_frame_view()` 및 컨텍스트 풀 재사용을 구현했습니다([performance/BASELINE.kr.md](performance/BASELINE.kr.md)).
