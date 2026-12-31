# Account and host sessions

## Asynchronous Helper lifecycle

`Helper::startAsync()` accepts a start request on the owning event-loop thread;
`startFinished(bool)` reports whether observation was established. Presence and
delivery storage setup run off that thread. `stopAsync()` invalidates pending
work and returns before storage cleanup; `stopFinished()` is the completion
barrier before reusing the Helper or handing a dependent lease to another
owner. A pending start can be cancelled by stopping. The synchronous `start()`
and `stop()` APIs remain available for callers requiring immediate completion.
Applications using asynchronous final shutdown must disconnect the Helper's
default synchronous `aboutToQuit` handler and arrange their own stop ordering.

기기간 동기화 상태는 `Client::synchronizationStatus()`의 독립 스냅샷과 수신
실행기 구독으로 조회한다. 누락 복구·수명 및 기존 API의 이전 방법은
[스냅샷과 상태 계약](Sync/Snapshots.md)을 따른다.

## Container objects and direct host access

The consolidated 0.9.0 SDK preserves `Client::connectHost()` for authenticated access without a local
replica. `container()` exposes `iiSocietyContainer::Container` and `hostSections()`
exposes all nine sections. Asynchronous list/stat/read/write/mkdir operations use
the live host drive and existing account-scoped LAN TLS or relay session.
Reads are version-pinned and chunked; atomic creation preserves existing files.
Apps on the registered host use the selected, identity-checked native drive
without a self peer or another indexer. Other devices retain pinned LAN TLS or
account relay access.
See [HostDrive.md](HostDrive.md) for API, lifecycle, paging and size limits.

`tests/consumer` verifies the installed public API and repeats native LAN TLS and
account-relay access against installed packages, independently of source targets.

### 독립 Client의 관리형 중계 범위

2026-12-16 소스의 독립 `Client`는 계정에 등록된 호스트와 컨테이너가 있고
자동 페어링이 켜져 있으면 LAN을 우선 사용한다. LAN이 준비되지 않았을 때는
현재 계정의 유효한 페어링 응답에서 관리형 중계 주소를 찾아 접속한다.
사용자가 주소나 별도 코드를 입력할 필요는 없다. 주소는 계정 서비스와 같은
HTTPS 출처 또는 허용된 하위 도메인의 WSS 경로로 제한하며, 인증된 기기 ID와
등록 ID가 일치하는 기기 바인딩을 요구한다. 합성 시험의 loopback만 예외적으로
암호화되지 않은 로컬 주소를 사용한다.

독립 직접 접근과 로컬 복제는 LAN에서 서로 구분되는 피어 ID를 사용할 수
있지만, 관리형 중계에서는 계정이 인증한 실제 기기 ID를 사용한다. 여러 앱의
비호스트 연결을 동시에 사용하려면 같은 ID의 요청을 각 소켓으로 구분하는
갱신된 중계 서버가 필요하다. 계정 전용의 기존 수동 서버 설정은 별도 호환
경로로 유지한다. 중계 탐색은 공유 계정 객체에서 사용 중인 각 Client의 수명을
따르며, 한 Client가 종료되어도 다른 소유자의 탐색을 중단하지 않는다.

LAN과 중계 사이의 전환은 이전 전송의 요청과 동기화 세대를 종료한다. 결과를
확인하기 전에 연결이 바뀐 쓰기는 `host_disconnected`로 반환하며 새 경로에서
자동 재실행하지 않는다. 이 경우 다시 쓰기 전에 호스트의 현재 상태를 확인해야
한다. 요청 실패 콜백에서 Client가 소멸해도 전환 코드는 해당 객체를 다시
접근하지 않는다.

macOS의 합성 계정·루프백 회귀는 두 독립 직접 Client와 한 복제 Client의
동시 연결, 복제 파일 업로드, LAN·중계 양방향 전환, 쓰기 재전송 방지 및
소유자 종료를 확인했다. 이 계정 수명 후속 수정 전의 관련 CTest 10개와 기존 LAN
파일 전송 사례가 통과했다. 당시 iOS와 Windows용 Helper도 교차 빌드했지만 실제
기기에서 실행하지 않았다.
Windows 빌드는 기존 Windows Container 산출물을 사용하므로 최신 Container의
Windows 실기기 검증을 뜻하지 않는다. 이 변경은 운영 중계나 설치된 앱에 아직
반영하지 않았다. [회귀 로그](../build/managed-direct-clients-lifetime-regression-20261216.log)를
보존한다. Society 제품의 `NetworkDriveController`는 별도의 제품 경로이다.

### 계정 객체 수명 종료 계약

주입받은 `AccountSession`과 이를 빌려 쓰는 Client는 같은 Qt 소유 스레드에서
사용한다. 계정 객체가 먼저 소멸하면 Client는 이전 계정의 LAN·중계 연결과
복제 작업을 정지하고, 대기 중인 호스트 파일 요청을 `host_disconnected`로
완료하며 이전 호스트의 목록을 비운다. 그 요청은 다시 보내지 않는다. 복제
디렉터리의 로컬 파일은 유지하고 Client가 소유했던 동기화 잠금은 해제한다.

요청 실패 알림 중 Client가 소멸하거나 그 알림에서 계정 객체가 소멸해도 다른
Client의 정리가 계속되고 중단된 연결을 다시 열지 않는다. 같은 스레드의 합성
계정·루프백 시험은 직접 Client 두 개와 복제 Client의 정리, 미전송 로컬 파일
보존, 잠금 재획득, 중계 소켓과 LAN 페어링 연결의 해제 및 두 재진입 경우를
확인했다. 수정 전에는 대기 요청이 즉시 취소되지 않는 실패가 재현되었다.

macOS에서 기존 세션 전체와 관련 자동 검사 14개가 통과했고, 이후 복제 파일·
잠금과 LAN 연결 해제 검사를 포함한 선택 시험 3개도 같은 Helper 코드로
통과했다. iOS·Windows
Helper는 교차 빌드했으며 Windows는 기존 Container 의존성을 사용했다. 기존
제품 시험 실행 파일이 새 Helper를 로드한 세 데스크톱·관리형 중계 회귀도
통과했다. 이 결과는 앱 설치, 운영 배포 또는 실제 기기 시험이 아니다.
[빌드·시험 증거](../build/account-lifetime-final-evidence-20261216.json)를 보존한다.

## Saved host reconnection

`FileDownload`는 `FileHost` 전송 인터페이스를 받을 수 있다. 기존 `Client*`
생성자는 호환 어댑터를 사용하며, 주입된 구현은 연결 상태·계정/호스트/컨테이너
바인딩과 비동기 stat/read 응답을 제공한다. 다운로드는 기존의 바인딩·버전·해시
검증과 취소 처리를 유지한다. 이 인터페이스만으로 Society 프로세스 경유가
구현된 것은 아니다.

`LocalService`는 Society가 소유한 계정과 `Client`를 사용하며 `LocalClient`에
파일 stat/read, 동기화와 원격 생성 요청을 제공한다. 소켓과 디렉터리의 소유자·권한과
동일 사용자 피어를 확인하고 연결한 계정 바인딩 및 호출자가 주입한 제품 권한 검사를
요청마다 다시 확인한다. 4바이트 길이와 최대 512 KiB JSON 객체 프레임을 사용하며
잘못된 입력, 권한 변경, 연결 종료 시 세션을 닫는다. 이 SDK 경계만으로 제품 앱과
Society의 실제 실행 경로가 자동 연결되거나 라이선스가 검증되는 것은 아니다.
제품은 별도로 서명을 검증한 라이선스의 계정 주체를 `LocalClient`에 설정해야 한다.
서버 주체와 다르거나 주체가 비워지면 연결을 닫아 계정 전환 간 세션 혼합을 막는다.
`observe()`는 저장소를 열지 않고 계정 연결만 유지하며 연결 종료를 알린다.
발견 서비스와 바인딩 주소는 주입할 수 있다. 기본 주소는 일반 네트워크용이며,
격리된 루프백 테스트는 `QHostAddress::LocalHost`를 명시한다.

Linux DNS-SD는 Avahi 호환 API를 사용하며 실패 시 오류 코드를 포함한 일반 발견
오류를 전달한다. Apple의 로컬 네트워크 정책 거부 코드는 해당 플랫폼에서만
별도 권한 안내로 표시한다. 발견 수명 검사는 실제 네트워크에 등록하기 전에 크기
제한을 넘는 TXT 값을 전달하여 오류 신호를 확인한다.

페어링 증명의 서버 요청은 `AccountManager::postAuthenticated()`를 통해 처리한다.
이 경로는 현재 로그인 바인딩과 서버 origin을 확인하고 쿠키·리디렉션 정책을
계정 모듈에서 관리한다. 기존 `AccountSession`의 직접 로그인 복원과 릴레이 연결은
그대로이며, 이 변경만으로 제품 프로세스의 서버 접속이 제거되지는 않는다.
계정 작업 또는 저장된 페어링 상태의 비동기 복원 중 들어온 페어링 요청은 기억했다가
작업이 끝나면 현재 로그인과 바인딩을 다시 확인하고 처리한다. 로그아웃하면 대기 요청은 폐기한다.

The encrypted group-session record retains the current registered host/container
binding and up to eight private LAN address/UDP-port hints. `savedHostConnection()`
returns nothing after account, host or container changes or logout. Routes are
not authentication and are never exposed as credentials through QML.

On restart, `NearbyDevices::resumeHost()` immediately sends an account-signed
five-second discovery challenge to saved routes, alongside ordinary Bonjour/BLE
discovery. The registered host returns its fresh signed discovery record and the
challenge. The caller validates account scope, host identity, source address,
challenge, lifetime and record signature before feeding normal automatic TLS
pairing. The host validates the client's current signed record first. No old QR,
TLS socket, proof or execution nonce is restored; TLS pinning and fresh mutual
account authentication remain mandatory. Probes retry at five-second intervals
and stop when connected, paused or inactive. Old hosts ignore the additional
message and ordinary discovery remains the fallback for changed addresses.
When a verified device returns with a fresh process nonce, stale discovery
routes and any invitation for its old process are retired immediately rather
than waiting for the automatic pairing attempt's 20-second timeout.
Nonces retired by a fresh authenticated resume exchange are ignored in delayed
Bonjour callbacks for 70 seconds (bounded to 128 entries). A fresh resume proof
can reactivate that process; signed but stale discovery alone cannot roll it back.

Tests cover restart persistence, wrong-host rejection, logout, recovery without
Bonjour announcements, and rejection of a saved route with a wrong account key.

This is the authentication, search, and select download session shared by Society and the consumer app. Society UI process interruption still allows the app to use the Society container and authentication session within the same App Group. It maintains the host's verified namespace and existing TLS / HMAC pairing.

`Client::start(container)` opens the existing Society replica and synchronizes metadata and local submissions. `StorageMap::request(keys)` leaves a fixed-version download request on the disk. Processing is facilitated by `Client::synchronizeNow()` and files are used only after `StorageMap::requestState(id)` is ready. Unverified partial files do not appear in the public path upon cancellation or failure.

Model generation on the host sends a `society.generation` request via `requestHost` and receives `hostResponse`. The caller cannot specify address, credentials, or other hosts and uses only the authentication host connected to the current replica. Since model download and separate requests are handled separately, the host queue can be used before receiving the local model. Requests are not sent before connection or after logout. LAN validates both TLS and account relay in session tests.

The app completes the generation result with an atomic rename/commit inside Society and then calls synchronizeNow. If the network is interrupted, the original file and submission journal remain, and it retries on the next connection. Account and pairing ciphertext is stored by GroupSessionStore inside the selected `.societycontainer/.society-runtime/state`; only the wrapping key remains in the platform credential store.

Implementation of AccountSession, NearbyDevices, AutomaticPairing, and GroupSessionStore was migrated from the Society app to this SDK. Society's QML AccountController is a thin registration wrapper. The consumer app is responsible for app lifecycle, background execution permission, and status display policy.

자동 페어링은 발견·연결 상태 변경에 반응하며, 실제 연결 만료 또는 재시도
기한이 있는 경우에만 단발 타이머를 사용한다. 인증되지 않았거나 대기 중인 기한이
없는 유휴 상태에서는 페어링 검사 타이머를 실행하지 않는다.


Synchronization is included in Helper Core. Dependencies include iiSocietyContainer
0.16.1, iiWebServer 0.6.0, iiAccountManager 0.2.8, iiSharedCanvas Core 0.31.4,
iiFileProvider and the existing Qt adapters. Desktop state encryption uses OpenSSL Crypto and iOS uses CryptoKit. The consolidated SDK does not depend on higher-level Product sources. See Migration.md for the single Helper package and dependency direction. Headers are installed via the `iiSocietyHelper/Client.h` path. The consumer app calls start when creating the repository object, explicitly downloads/file publishes after synchronizeNow, and calls stop on background transition/termination.

`AccountSession::storageScope()` is calculated using the authentication service origin and account sub, and LAN proof and server replication use the same namespace. Replicas of other accounts are not opened. If the initial Society configuration is not complete, a new host is not arbitrarily selected. `client-session.lock` occupancy failure is retried after waiting, and connections from other processes are not forcibly terminated.

`iiSocietyHelper.session` uses an isolated account service and repository, along with actual TLS or loopback relay. Without the Society app process, it checks model request, completion, local result upload, and logout cancellation from the missing original list. Delivery of search records is via injected DiscoveryService and is not an actual Bluetooth radio performance check. Testing disables real-use account restoration.

SDK's installer automatically discovers the CMake project and dependencies in this directory. The installation order of Container, ServerHost, Sync, and Account can be verified with `SDK/install.sh --dry-run --only iiSocietyHelper`. This validation targets macOS and iOS arm64, and does not substitute for Android ·Windows packaging or device execution.

## Source layout

Implementation files and their headers live together under `src/`. Existing feature and platform subdirectories retain their responsibilities. Build configuration, tests, documentation, resources, and maintenance scripts remain at the project root. Configure and build using the repository-local `build/` directory.

`AccountSession` also enables the account SDK's private Society drive-location synchronization:
after sign-in and every 30 seconds, the current account receives `societyContainerDrive` (disk ID,
host device ID, image path and revision). Other devices retain their local replica/mount paths.
A location refresh does not request pairing keys or emit account changes when the value is unchanged.
The account API and SDK contract are documented in `iiAccountManager/docs/ACCOUNT_CONTRACT.md`.

<a id="계정-graphql-호환성"></a>

## Account GraphQL compatibility

iiAccountManager 0.2.8 or higher is required. Login and container location synchronization use the `POST /Account/GraphQL` `appSession` mutation of the corresponding SDK. Pairing also sends `variables.input = {intent: "pairing", device: ...}` to the same endpoint. Storage occurs only after `data.appSession.pairing` is verified, and session expiration for HTTP 200 GraphQL errors is also passed to AccountManager. Cookie scope, account/device binding, key verification, and secure storage contract are maintained. Operational GraphQL server deployment must occur before new client deployment, and REST retry is not performed.

<a id="macos-개발-빌드의-로그인-저장소"></a>

## Container-owned account state

`GroupSessionStore::defaultDirectory()` resolves the selected valid `.societycontainer` without creating a directory. GUI, daemon and SDK consumers use `.society-runtime/state` inside that same package, regardless of the executable name or signing team. No selected package means no fallback directory and no filesystem writes. A created store follows subsequent package selections before writing.

AES-256-GCM ciphertext, 0700/0600 permissions, revocation generations and ciphertext verification remain in use. The wrapping key remains in the platform credential store. Apple production and development signatures retain their distinct Keychain services; changing file placement does not bypass access controls or copy keys between signatures. iOS file protection remains applied to container-owned ciphertext.

Removal first commits the revocation generation and a tombstone. Failure to
commit either is reported as unavailable; an asynchronous legacy Keychain
removal failure is also returned to the caller. A successful revocation marker
prevents restoration of an older ciphertext, but does not establish that the
legacy Keychain entry was removed if the process exits before its callback.
`iiSocietyHelper.session` covers failure of both the tombstone and legacy
removal using isolated fixture stores.

On the first read of a missing record, an existing previous OS Society state location is read only. Only the requested encrypted `.state` record and its revocation marker are copied byte for byte into the current package. Existing destination records or revocations take precedence, so logging out cannot resurrect an old session. Source records, locks and unrelated files are preserved. This transition does not restore or mount legacy disk images.

`iiSocietyHelper.apple_state` checks that an actual ad-hoc app and daemon resolve the same selected package and that resolving paths creates no state. Society.GroupState covers preserved ciphertext migration, restart and revocation races.

`ResidentClient` is a local, event-driven application client for the Society
daemon's shared iisaccson model. Explicit connection subscribes to actual
residency changes; each text request owns its request ID and receives only its
own stream and terminal result. The caller supplies its own conversation and
generation options. Cancel and disconnect never unload the daemon's model.
The client authenticates the local operating-system user, limits frames and
does not automatically reconnect or retry an uncertain request. Model files,
weights, tools, and the Society workspace conversation are not transferred.
The Python `resident_client.ResidentClient` uses the same bounded local protocol;
the caller explicitly receives events and owns its connection and cancellation.

Applications link `iiSocietyHelper::iiSocietyHelper` and include
`<iiSocietyHelper/ResidentClient.h>`. Connect the `residentChanged` and
`generationEvent` signals before calling `connectToDaemon()`. Once the status is
`ready`, call `generate()` with the application's own list of `role`/`content`
messages and optional iiLocalLLM generation parameters. The returned ID scopes
the response and can be passed to `cancel()`. On failure or disconnect, callers
decide whether to retry. Each existing application must adopt this API in its
own agent or view model; installing the SDK does not rewrite existing binaries.
The installed Python module is in `share/iiSocietyHelper/python`; use it as a
context manager, call `generate()`, then consume `receive()` events. The native
client uses Unix-domain sockets or Windows named pipes and verifies the peer's
OS user. Mobile device-to-desktop transport is outside this local broker.

Qt-free C++23 applications can instead link
`iiSocietyHelperNative::ResidentClient` from the separate
`iiSocietyHelperNative` CMake package. `ResidentNative` exposes explicit connect,
subscribe, generate, cancel and framed JSON send/receive operations without an
SDK or GUI dependency. Applications include `<iiSocietyHelper>`. The 0.12.1
transport adds `ResidentWait` to connect, send and receive. One absolute
steady-clock deadline covers a whole exchange, including a partially delivered
frame. The optional cancellation predicate is checked on the caller's worker.
A canceled or timed-out transfer closes that connection. The existing blocking
operations remain available. The client accepts replies up to 1 MiB and sends
requests up to 512 KiB. Callers own typed reply handling and run exchanges on a
worker. Close interrupts outstanding read operations, and callers join those
operations before reconnecting or destroying the client.

LAN clients require server-issued account pairing proofs. Both LAN and relay select the host and container in the authenticated account `societyContainerDrive`; missing registration or another host grants no synchronization. The registered replacement host adopts a fresh mirror while retaining previous files in recovery.

Apple keychain reads, writes and duplicate-item checks execute on worker threads. Completion returns to the session store thread and is cancelled when its QObject is destroyed. Keychain access prompts therefore cannot block the Society or consumer application event loop; existing access controls and encrypted state are preserved.

`GroupSessionStore::recordRevision(key)`는 선택된 컨테이너의 해당 암호화 세션
레코드와 철회 세대를 읽어 자격 증명을 노출하지 않는 지문을 반환한다. 값이 없거나
저장소 선택이 바뀌고 레코드가 훼손·변경되면 빈 값 또는 새 지문을 반환한다.
이는 명시적 조회이며 복호화·키체인 접근이나 전체 디렉터리 순회를 수행하지 않는다.

## Windows 네이티브 파이프의 공유 수명

`ResidentNative`의 Windows 명명된 파이프는 순차 일관 원자 연산으로 연결을
게시하고 스냅샷을 읽으며 종료할 때 연결 슬롯을 비운다. 읽기·쓰기 작업이 이미
획득한 공유 소유권은 종료 요청 뒤에도 해당 파이프 객체를 보존한다. 종료는
슬롯을 비운 뒤 보유한 파이프의 요청을 취소한다. 슬롯에 대한 동시 접근은 모두
같은 원자 연산을 거쳐야 하며, 슬롯과 작업 스레드의 수명은 호출자가 관리한다.

C++23 공유 포인터의 원자 자유 함수를 사용하여 `atomic<shared_ptr>` 특수화가
없는 표준 라이브러리에서도 같은 소유권 계약을 유지한다. macOS의
`iiSocietyHelper.AtomicLease`는 진행 중 스냅샷과 종료, 연결 교체, 동시 읽기의
자원 수명을 검사했다. 기존 `iiSocietyHelper.resident_native`는 Unix 로컬
소켓의 실제 취소와 경계 조건을 검사했다. Windows 대상 Helper 네이티브 구성과
새 테스트 실행 파일은 LLVM-MinGW 23으로 컴파일·링크했지만 Windows에서
실행하지 않았다. 이 결과는 Windows 명명된 파이프의 동작이나 로그인 충돌의
원인을 확인한 것이 아니다.

---
수정: Codex (GPT-6) · 2026-12-14 14:23 KST · Windows 로컬 파이프의 원자적 공유 수명과 검증 범위 기록

## 작성·변경 기록

- 변경: Codex | 2026-12-14T14:23:43+09:00 | Windows 파이프 연결의 공유 수명 계약과 macOS 회귀 및 Windows 교차 빌드 한계를 기록.

---
수정: Codex (GPT-6) · 2026-12-16 08:37 KST · 독립 Helper Client와 Society 제품의 관리형 중계 지원 범위 구분

## 작성·변경 기록

- 변경: Codex | 2026-12-16T08:37:09+09:00 | 독립 Helper Client와 Society 제품의 관리형 중계 지원 범위 구분.

---
수정: Codex (GPT-6) · 2026-12-16 09:52 KST · 독립 Client의 계정 기반 중계와 경로 전환 검증 기록

## 작성·변경 기록

- 변경: Codex | 2026-12-16T09:52:18+09:00 | 독립 Client의 계정 기반 중계와 경로 전환 검증 기록.

---
수정: Codex (GPT-6) · 2026-12-16 10:09 KST · 빌려 쓰는 계정 객체의 수명 종료 계약 정의

## 작성·변경 기록

- 변경: Codex | 2026-12-16T10:09:28+09:00 | 빌려 쓰는 계정 객체의 수명 종료 계약 정의.

---
수정: Codex (GPT-6) · 2026-12-16 10:27 KST · 계정 객체 소멸 시 연결 정리와 복제 파일 보존 검증 기록

## 작성·변경 기록

- 변경: Codex | 2026-12-16T10:27:59+09:00 | 계정 객체 소멸 시 연결 정리와 복제 파일 보존 검증 기록.

---
수정: Codex (GPT-6) · 2026-12-16 10:33 KST · 계정 수명 종료 시 LAN 연결 해제 회귀 기록

## 작성·변경 기록

- 변경: Codex | 2026-12-16T10:33:20+09:00 | 계정 수명 종료 시 LAN 연결 해제 회귀 기록.


## 2026-12-16 발견 객체의 계정 수명과 ABI

발견 객체의 종료 신호 처리 중 같은 객체에 더 최신 계정을 설정할 수 있다. 이때 기존 정리 작업은 새 계정의 발견·인증 상태와 초대를 정리하지 않는다. 계정 종료와 설정은 객체의 소유 스레드에서 수행하며 서로 다른 스레드의 동시 호출을 허용하는 계약은 추가하지 않았다. 동작과 시험 범위는 [로컬 발견 문서](Sync/NearbySync.md)의 2026-12-16 기록을 따른다.

앞선 0.12.1 후보의 `NearbyDevices` 내부 상태 추가는 공개 C++ 클래스의 배치를 바꿨으나 당시 이전 빌드와 같은 macOS 설치 이름을 사용했다. 이후 아래 0.13 기록에서 이름을 분리했다. 당시 해당 후보는 소비 앱과 Helper를 함께 다시 빌드해야 했고, 공유 SDK의 독립 갱신 전 ABI 분리가 필요했다. 이 기록은 전역 SDK 설치나 제품 배포가 완료되었다는 뜻이 아니다.

---
수정: Codex (GPT-6) · 2026-12-16 13:27 KST · 발견 객체의 계정 수명과 소비자 ABI 호환성 기록

## 작성·변경 기록

- 변경: Codex | 2026-12-16T13:27:40+09:00 | 발견 객체의 계정 수명과 소비자 ABI 호환성 기록.


## 2026-12-16 Helper 0.13 소비자 계약

공개 `NearbyDevices`의 0.13 배치에 맞춰 macOS Core 설치 이름과 Windows Core DLL 이름을 0.12와 구분했다. 새 프로그램은 0.13 헤더와 라이브러리로 빌드하며, 기존 프로그램이 요구하는 0.12 파일은 새 Core 파일과 같은 이름을 공유하지 않는다. 임시 설치 경로에서 이전 파일이 새 설치 후에도 바뀌지 않는 것은 확인했으나 이전·신규 코드의 동일 프로세스 동시 로드나 실제 사용자 설치는 검증하지 않았다. 독립 ResidentClient 패키지는 자체 0.12.1 계약을 유지한다.

계정 기기 정보의 `appVersion`은 호출자가 공급한 앱 버전을 보존하고, 입력이 비어 있으면 `unknown`으로 기록한다. Helper의 ABI 버전을 앱 버전으로 보고하지 않는다. 실제 앱에서 버전을 제공하는지와 기기에서의 계정 등록은 각 소비자의 책임이다.

## 2026-12-16 Client 시작과 중단 알림의 순서

`Client::start()`와 `connectHost()`는 기존 연결을 정리한 뒤 새 시작을
진행한다. 같은 소유 스레드의 직접 `changed` 수신자가 그 알림 안에서 시작을
취소하거나 다른 시작을 요청하면, 이전 시작은 더 이상 컨테이너나 상태를
덮어쓰지 않고 `false`를 반환한다. 전송 정리의 콜백 안에서 시작을 시도한
경우에도 `false`를 반환하므로, 호출자는 정리가 끝난 뒤 다시 시도할 수 있다.
중단 알림에서 반복해서 중단해도 알림이 무한 재귀하지 않으며, 그 알림 중
새로 시작된 활성 작업을 다른 수신자가 중단하면 해당 작업은 정리한다.
계정 인증, 호스트 선택, 프로토콜과 저장 형식은 변경하지 않는다.

임시 컨테이너를 사용하는 수명 검사 6개와 관련 CTest 6개가 통과했다. 같은
검사 실행 파일이 이전 Helper를 실제로 불러왔을 때 기존 다섯 사례는 모두
실패했고, 새 Helper에서는 여섯 사례가 통과했다. 여섯 번째 사례의 최초
입력은 초기 동기화가 끝나지 않은 복제본이어서 저장소를 열지 못했다. 정상
초기화된 복제본을 사용하여 새 활성 작업의 중단을 검증했다.

첫 전체 세션 실행은 Client 시작 전에 수행하는 초기 복제 준비가 5초 제한을
넘어 34개 사례 중 한 사례가 실패했다. 이때 새 수명 사례가 기존 세션 목록에
들어가 별도 목록 계약 검사도 실패했으므로, 기존 목록을 변경하지 않고 새
수명 사례를 독립 CTest 대상으로 분리했다. 문제 사례는 단독 재실행에서
통과했고, 원래 세션 29개 사례의 전체 재검사도 통과했다. 다만 전체 재검사는
300초 제한 중 약 276초가 걸렸으며 초기 시간 초과의 원인은 확인되지 않았다.

macOS arm64, iOS arm64와 Windows x64의 Helper 빌드는 모두 별도 경로에서
통과했다. macOS 시험 라이브러리와 격리 설치 라이브러리의 실행 코드가 같고,
이전과 새 라이브러리의 공개 심볼 이름 690개도 같았다. 이는 모든 ABI 조합의
실행을 보증하지 않는다. [소스·시험·빌드 증거](../build/client-start-reentrancy-evidence-20261216.json)를
보존한다. 운영 중계, 설치 앱과 실제 기기에 이 수정을 적용하거나 실행하지 않았다.

---
수정: Codex (GPT-6) · 2026-12-16 14:03 KST · Helper 0.13 소비자 ABI와 앱 버전 전달 계약 기록
수정: Codex (GPT-6) · 2026-12-16 16:50 KST · Client 시작·중단 재진입 계약과 격리 검증 기록

## 작성·변경 기록

- 변경: Codex | 2026-12-16T14:03:56+09:00 | Helper 0.13 소비자 ABI와 앱 버전 전달 계약 기록.
- 변경: Codex | 2026-12-16T16:50:51+09:00 | Client 시작 취소·대체와 정리 중 재진입을 제한하고 플랫폼 빌드 및 시험 범위 기록.

## 2026-12-17 직접 호스트 응답의 정합성

`Client`의 직접 파일 읽기는 성공 응답을 전달하기 전에 요청한 경로와 읽기 위치,
파일 종류, 크기, 버전, 데이터 및 파일 끝 표시를 확인한다. 요청에 버전이 있으면
응답도 같은 버전이어야 한다. 조각은 최대 256 KiB이며 정규 Base64로 표시되어야
한다. 파일 끝 이전의 빈 조각이나 크기·끝 표시가 맞지 않는 응답은
`host_drive_response_mismatch`로 거부한다. 빈 파일, 파일 끝에서의 빈 응답과
파일 끝 이전의 짧은 비어 있지 않은 조각은 허용한다. 버전을 지정하지 않은
호출에는 호스트가 응답한 비어 있지 않은 버전이 전달된다. 이는 응답 형식과
요청의 일치 여부를 확인하는 것으로, 파일 내용의 해시나 종단 간 무결성을
증명하지는 않는다. `FileDownload`는 별도로 내용 해시를 검사한다.

컨테이너의 직접 조회 별칭을 만드는 `drive.catalog`은 각 페이지의 경로가 이전
커서 다음부터 UTF-8 이진 순서로 엄격하게 증가해야 한다. 이어지는 페이지가
있으면 다음 커서는 바로 앞 페이지의 마지막 경로와 같아야 한다. 이를 어기면
`invalid_host_catalog`로 거부하고 불완전한 별칭 목록을 공개하지 않는다. 이
규칙은 호스트가 일관된 마지막 페이지를 보내면서 항목을 빠뜨린 경우까지
독립적으로 증명하지는 못하며, 별도 디렉터리 조회인 `drive.list`의 완전성에
대한 보장도 아니다.

합성 계정과 격리 저장소를 사용하는 선택 회귀에서는 LAN과 중계의 잘못된 읽기
응답 11가지, 정상 재시도와 빈 파일을 확인했다. 카탈로그 시험은 잘못된 커서와
순서의 거부, 정상적인 짧은 페이지의 이어 읽기 및 서로 다른 유니코드 경로의
순서를 확인했다. 이 세 시험과 세션 목록 계약 시험은
[선택 회귀](../build/direct-host-response-compact-ctest-20261217.log)에서 통과했다.
초기 격리 시험의 일부 실행은 응답 검증에 도달하기 전 저장소 준비 제한에 걸렸고,
별도 재실행에서는 수정 전 결함을 확인했다. 해당 결과는
[읽기 최초 시험](../build/direct-host-read-validation-red-20261217.log),
[읽기 결함 재현](../build/direct-host-read-validation-red-retry-20261217.log)과
[카탈로그 결함 재현](../build/direct-host-catalog-validation-red-isolated-20261217.log)에
보존한다. 이 시험은 실제 계정이나 기기의 파일 전송을 뜻하지 않는다.

최종 macOS 빌드의 [관련 회귀](../build/direct-host-response-final-ctest-20261217.log)는
12개 중 11개가 통과했다. 기존 전체 세션 29개 사례와 Synchronizer 47개 사례,
새 직접 조회 시험은 통과했다. `Sync.HostDrive`는 8개 사례 중 목록의 첫 항목과
카탈로그의 마지막 페이지 크기를 검사하는 두 사례가 실패했다. 이전에도 같은 두
사례가 실패했으며, 당시에는 새 컨테이너의 기본 Models 디렉터리 23개와 빈
디렉터리를 가정한 시험의 차이가 진단되었다. 자세한 이전 진단은
[동기화 기록](Sync/README.md#2026-12-16-원격-목록-재시도)을 따른다. 기본
디렉터리와 기존 시험을 변경하지 않았고 이 회귀를 통과한 것으로 간주하지 않는다.
시험 실행 기록에서 최종 격리 빌드의 Helper 라이브러리가 로드된 것도 확인했다.

수정된 Helper는 iiSDKBuilder로 macOS arm64, iOS arm64와 Windows x64에서
빌드했다. [macOS 보고서](../build/iiSDKBuilder/direct-host-response-macos-20261217/report.json),
[iOS 보고서](../build/iiSDKBuilder/direct-host-response-ios-20261217/report.json),
[Windows 보고서](../build/iiSDKBuilder/direct-host-response-windows-20261217/report.json)를
보존한다. 이는 Helper의 빌드이며 제품 재빌드, 설치, 실행 또는 배포가 아니다.

---
수정: Codex (GPT-6) · 2026-12-17 07:08 KST · 직접 호스트 읽기와 카탈로그 응답의 정합성 계약을 기록한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-17T07:08:42+09:00 | 직접 읽기·카탈로그 검증과 격리 시험의 범위를 기록한다.

## 2026-12-17 직접 폴더 목록 응답 검증

`Client::listHostDirectory`는 성공 응답을 전달하기 전에 목록, 커서와 디렉터리
버전의 형식을 확인한다. 최상위 목록은 현재 컨테이너를 가리키는 버전과 중복 없는
9개 영역을 가져야 한다. 하위 목록의 항목은 요청한 디렉터리의 직계 자식이어야
하며, 이름·경로·종류·크기·파일시스템 버전이 유효해야 한다. 항목 이름은
요청 커서 다음부터 엄격하게 증가해야 하고, 다음 커서가 있으면 반환한 마지막
이름과 같아야 한다. 이어 읽기에 지정한 디렉터리 버전과 다른 응답은 거부한다.
빈 디렉터리와 올바른 짧은 페이지는 허용한다. 폴더 목록은 호스트의 `QString`
이름 순서를 사용하며 위 카탈로그의 UTF-8 이진 경로 순서와 구분한다. 위반 시
`host_drive_response_mismatch`를 반환한다.

이 검증은 한 페이지의 요청·응답 관계와 이어 읽기의 구조를 확인한다. 호스트가
자기 일관적인 마지막 페이지를 보내면서 항목을 생략한 경우까지 독립적으로
증명하지는 못한다. 데이터 본문의 종단 간 암호화나 해시 검증도 추가하지 않는다.

합성 계정·격리 저장소·루프백의 LAN과 중계 시험은 잘못된 폴더 항목 15가지,
잘못된 최상위 목록 4가지, 이전 커서의 재등장과 정상 이어 읽기·빈 폴더를
검사한다. 수정 전에는 LAN과 중계 모두 잘못된 응답을 성공으로 전달해
[결함 재현](../build/direct-host-list-red-ctest-20261217.log)이 실패했다.
수정 후 두 시험은 [최종 관련 회귀](../build/direct-host-list-final-regression-ctest-20261217.log)에서
각각 통과했다. 앞선 [첫 실행](../build/direct-host-list-green-ctest-20261217.log)은
연결 준비 단계에서 두 시험이 실패했고, [재실행](../build/direct-host-list-green-retry-ctest-20261217.log)은
LAN이 통과했으나 중계가 주입한 응답을 받기 전 실패했다. 중계는 별도의
[재실행](../build/direct-host-list-relay-retry-ctest-20261217.log)에서도 통과했으며,
앞선 실패 원인을 확정하지 않는다.

최종 관련 회귀는 11개 중 10개가 통과했다. 기존 전체 세션은 29개 사례 중 4개가
직접 목록 요청 전에 수행하는 초기 복제 준비를 5초 안에 끝내지 못했다. 같은
`saved-server` 사례를 [새 라이브러리](../build/direct-host-list-session-saved-retry-20261217.log)와
[직전 라이브러리](../build/direct-host-list-session-saved-prior-library-20261217.log)로
각각 단독 재실행했을 때도 같은 준비 단계가 시간 초과되었다. 이는 실패 원인을
확정하거나 전체 세션의 통과를 뜻하지 않는다. 시험 기준 시간과 기존 검사는
변경하지 않았다.

별도의 [동기화 회귀](../build/direct-host-list-sync-regression-ctest-20261217.log)는
6개 중 4개가 통과했다. `OnDemand` 전체는 11개 사례 중 2개가 완료 신호를
기다리다 실패했고, 그중 한 사례의 독립 오프라인 시험은 통과했다.
`Synchronizer` 전체는 47개 사례 중 다중 manifest 페이지 완료를 기다리는
1개가 실패했으며 두 오프라인 사례와 각 CTest 등록 계약 시험은 통과했다. 이 실패들의
원인을 확정하지 않았고 동기화 전체 회귀를 통과한 것으로 간주하지 않는다.
다중 manifest 사례를 같은 시험 실행 파일과 격리 자원으로 단독 대조했을 때,
[직전 라이브러리](../build/direct-host-list-manifest-prior-20261217.log)와
[현재 라이브러리](../build/direct-host-list-manifest-current-20261217.log) 모두
선행 동기화의 완료 신호를 기다리다 실패했다. 이 대조는 목록 수정만의 원인인지
판단하는 자료이며 시간 초과의 근본 원인을 증명하지 않는다.

같은 소스의 Helper를 iiSDKBuilder로 [macOS](../build/iiSDKBuilder/direct-host-list-macos-20261217/report.json),
[iOS](../build/iiSDKBuilder/direct-host-list-ios-20261217/report.json),
[Windows](../build/iiSDKBuilder/direct-host-list-windows-20261217/report.json)에서
빌드했다. 제품 후보의 재빌드·배포, iOS 스토어 배포 및 실제 Windows 실행은 이
결과에 포함되지 않는다.

---
수정: Codex (GPT-6) · 2026-12-17 08:19 KST · 직접 폴더 목록의 응답 계약과 격리 회귀를 기록한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-17T08:19:58+09:00 | 폴더 목록 응답과 페이지 경계를 검증하고 빌드·실패 사례의 범위를 기록한다.

## 2026-12-18 직접 목록 실패 진단

직접 목록의 기존 합성 LAN·중계 시험에서 응답 변형이 주입되지 못하면,
시험은 요청 식별자 발급 여부와 수신된 합성 응답을 기록한다. 호스트가
변형 전에 거절한 응답도 별도로 기록한다. 기존 오류 검증 기준과 사용자
데이터는 변경하지 않는다.

새 진단을 추가한 첫 실행은 목록 요청 전에 서로 다른 버전의 파일 공급자
라이브러리가 선택되어 두 사례가 시작하지 못했다. 해당 [실패 기록](../build/direct-list-diagnostic-macos-ctest-20261218.log)을
유지하고, 의도한 빌드의 라이브러리 경로를 지정한 [재실행](../build/direct-list-diagnostic-macos-ctest-library-path-20261218.log)에서는
두 사례가 통과했다. 이후 호스트 변경을 포함한 macOS 선택 회귀에서도 두
사례가 통과했다. 앞서 발생한 간헐적 실패 당시의 응답은 확보하지 못했으므로
그 실패의 근본 원인이 해결되었다고 판단하지 않는다.

또한 경로 한도 초과 항목에 대한 호스트의 오류 응답을 합성 LAN과 중계 연결에
주입하여 클라이언트가 같은 오류를 전달하고 빈 성공 페이지로 바꾸지 않는지
확인했다. [최종 선택 검사](../build/overlong-list-final-transport-ctest-20261218.log)는
두 전송 사례와 호스트 경계·CTest 계약을 포함해 4건 모두 통과했다. 이 검사는
실제 긴 경로를 두 물리 기기 사이에서 전송한 결과가 아니다.

이후 기기 권한 변경의 [최종 선택 검사](../build/peer-revocation-final-macos-ctest-20261218.log)에서는
LAN과 중계의 목록 사례가 다시 실패했다. 이번에는 잘못된 응답을 주입하기 전에
호스트가 각각 `drive_directory_changed`를 반환한 사실을 포착했다. 호스트의
고정 버전 거절 자체를 약화하지 않았으며, 당시 변경된 항목이나 변경 주체는
확인하지 못했다. 합성 디렉터리의 전후 이름을 실패 시 기록하도록 진단을 보완한
[재실행](../build/peer-revocation-directory-diagnostic-ctest-20261218.log)에서는
두 사례가 통과해 추가 변화는 포착되지 않았다. 이전 실패들이 모두 같은 원인인지도
확정하지 않는다.

---
수정: Codex (GPT-6) · 2026-12-18 13:32 KST · 직접 목록 시험의 진단과 실행 범위를 기록한다.
수정: Codex (GPT-6) · 2026-12-18 13:38 KST · 호스트 오류의 합성 LAN·중계 전달 검사를 기록한다.
수정: Codex (GPT-6) · 2026-12-18 13:55 KST · 재발 시 호스트 응답과 후속 진단 결과를 보존한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-18T13:32:56+09:00 | 합성 시험의 응답 진단, 라이브러리 충돌 및 미확정 원인을 기록한다.
- 변경: Codex | 2026-12-18T13:38:54+09:00 | 한도 초과 오류의 두 전송 경로 전달과 실기기 검증의 차이를 기록한다.
- 변경: Codex | 2026-12-18T13:55:36+09:00 | 직접 목록 실패 시 관찰한 디렉터리 변경 오류와 미확정 원인을 기록한다.


## 2026-12-18 독립 클라이언트의 첫 목록 재시도

`Client::listHostDirectory`가 커서와 버전 없이 요청한 첫 페이지에서 호스트가
`drive_directory_changed`를 반환하면, 최초 공개 요청 ID와 30초 기한을 유지하며
최대 네 번 추가로 요청한다. 거부 결과가 호스트에 캐시되므로 재시도마다 내부
토큰을 바꾸되 계정 범위, 호스트, 컨테이너와 요청 내용은 유지한다. 호출자가
버전을 고정했거나 커서를 제공한 경우에는 오류를 그대로 전달한다. 전송 결과가
불확실한 요청을 자동 재실행하는 기능은 추가하지 않았다.

수정 전 합성 [LAN·중계 시험](../build/client-first-page-red-ctest-20261218.log)은
첫 변경 오류가 바로 반환되어 두 사례 모두 실패했다. 수정 후 같은
[두 전송 시험](../build/client-first-page-green-ctest-20261218.log)에서 일시 오류의
회복, 토큰과 계정 범위, 단일 완료, 고정 버전·커서의 오류 보존 및 네 번의 추가
시도 상한을 확인했다. 관련 [선택 회귀](../build/client-first-page-green-regression-20261218.log)
9건과 [전체 세션](../build/client-first-page-green-full-session-details-20261218.log)
29개 사례도 통과했다. 시험은 합성 계정과 격리된 저장소를 사용했다.

같은 소스의 iiSDKBuilder 라이브러리 빌드는
[macOS](../build/iiSDKBuilder/client-first-page-macos-20261218/report.json),
[iOS](../build/iiSDKBuilder/client-first-page-ios-20261218/report.json),
[Windows](../build/iiSDKBuilder/client-first-page-windows-20261218/report.json)에서
성공했다. [검증 기록](../build/client-first-page-validation-20261218.json)은 입력
해시와 수정 전후 시험을 구분한다. 이는 실제 계정, 물리 기기 또는 운영 배포를
검증한 결과가 아니다. 앞서 고정 버전을 사용한 시험에서 관찰된 디렉터리 변경의
원인은 이 첫 페이지 재시도만으로 해결되었다고 판단하지 않는다.

## 앱에서 Society 데몬을 필요할 때 시작하기

앱에서 기본 백엔드에 연결하려면 네이티브 C++의 `ResidentNative::connect()`, 이벤트 기반
`ResidentClient::connectToDaemon()`, Python의 `ResidentClient().connect()`를 사용한다.
기존 연결 호출에 별도의 사전 기동 단계가 필요하지 않다. 네이티브와 Python의 동기
호출은 작업 스레드에서 수행한다. Qt 클라이언트는 소유 스레드에서 타이머로 기다린다.

- 같은 사용자 데몬이 응답하면 그 연결을 사용한다. 소켓이 없거나 연결이 거부된 경우에만
  한 번의 연결 요청에서 최대 한 번 데몬을 실행한다. Windows에서는 해당 사용자 파이프를 찾을 수 없는 경우에 시도한다.
  여러 앱이 동시에 기동하면 최종 소유권은 Society의 기존 브로커 잠금 정책으로 결정된다.
- 데몬을 시작한 뒤 최대 5초 동안 연결을 재시도한다. 네이티브 `ResidentWait`의 더 이른
  기한과 취소를 유지한다. Qt의 `disconnectFromDaemon()`은 대기를 중단한다.
  Python의 `timeout`은 초 단위로 0보다 크고 5 이하이다.
- 사설 디렉터리와 소켓의 소유권·권한, 연결 상대의 사용자 신원을 검증한다.
  손상된 경로나 권한 오류를 자동 복구하지 않는다. 프로세스 생성만으로 연결이나
  계정·제품 권한을 인정하지 않는다. 기존 요청과 생성 작업은 자동 재전송하지 않는다.
- macOS와 Linux는 `--license-broker`, Windows는 `--sync`로 창 없이 시작한다.
  macOS는 사용자와 시스템 Applications 순으로 Society 제품 폴더 및 단독 앱의
  `iisacc Society.app` 또는 `Society.app` 안에 있는 `Contents/MacOS/SocietyDaemon`을 찾는다.
  Linux는 `/usr/local/bin/SocietyDaemon`, `/usr/bin/SocietyDaemon`,
  `/opt/iisacc/Society/Daemon/bin/Daemon`을 확인한다. Windows는 Program Files 아래
  `iisacc/Society`의 `Society.exe/bin/SocietyDaemon.exe`, `Daemon.exe/bin/Daemon.exe`,
  `SocietyDaemon.exe` 순으로 확인한다.
- 별도 설치 위치는 앱이 신뢰하는 실행 파일의 절대 경로를 `SOCIETY_DAEMON_EXECUTABLE`에 지정한다.
  잘못된 경로가 지정되면 다른 후보를 실행하지 않는다. 로그인 항목 등록이나 Society 창 실행은 하지 않는다.
  모바일과 웹에서는 데스크톱 데몬을 기동하지 않는다.
- 브로커 디렉터리를 인자로 지정하거나 `SOCIETY_LOCAL_BROKER_DIR`를 설정하면 설치본을 자동 실행하지 않는다.
  앱에서 직접 기동을 제어할 때는 `connectOnDemand(directory, wait, startDaemon)`,
  `connectToDaemonOnDemand(startDaemon)`, Python `connect(start_daemon=callable)`을 사용한다.
  호출 스레드에서 즉시 반환하는 기동 함수를 전달한다. C++은 `std::expected<void, std::string>`으로
  결과를 반환하고 Python은 실패 시 예외를 발생시킨다. 기동 없이 연결만 시험할 때는 C++에서 빈 함수
  `{}`를 전달하거나 Python에서 `start_daemon=False`를 지정한다.
- 대기열 저장, 로컬 파일 조회, 창에서 제공하는 별도 `helper.sock` 연결은 이 기동 조건에 포함되지 않는다.
  클라이언트를 종료해도 공유 데몬은 종료하지 않는다. 변경된 SDK를 사용하는 앱에 적용된다.

---
수정: Codex (GPT-6) · 2026-12-18 16:04 KST · 독립 클라이언트의 첫 목록 재시도와 자동 검증을 기록한다.
수정: Codex (GPT-6) · 2026-12-31 10:15 KST · 기본 백엔드의 주문형 기동과 앱별 기동 제어를 설명한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-18T16:04:30+09:00 | 같은 계정의 첫 페이지 재시도, 고정 버전 보호와 SDK 검증 범위를 명시한다.
- 변경: Codex | 2026-12-31T10:15:43+09:00 | 네이티브·Qt·Python 클라이언트의 기동 조건, 신원 검증, 연결 대기와 별도 경로 계약을 기록한다.
