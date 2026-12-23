# Container objects and direct host drive access

iiSocietyHelper 0.9.0 exposes the registered host's container object and live
filesystem through its existing authenticated LAN TLS or account relay session.
The host links iiSocietyHelper 0.10.2 Core, which includes the Sync implementation. Client uses the public Container
SDK 0.16.0 interface; Container remains independent of Client and higher layers.

## Connection and container object

`Client::connectHost()` requires a signed-in AccountSession and an account with a
registered host/container. It does not open, create, lock or hydrate a local
replica. Account credential persistence retains its existing container-owned
state policy. `Client::start(localReplica)` remains available for synchronization
and durable selective downloads; both modes expose direct host access.

독립 Client의 원격 `connectHost()`는 등록된 계정 호스트에 대해 LAN을
우선하고 필요한 경우 계정이 안내한 기기 바인딩 관리형 중계를 사용한다.
같은 기기의 여러 비호스트 연결에는 갱신된 중계 서버가 필요하다. 구현과
자동 시험은 [Client 관리형 중계 범위](Client.md#독립-client의-관리형-중계-범위)를
따르며, 이 수정의 운영 배포나 실기기 실행을 뜻하지 않는다.

Client가 빌린 계정 객체가 먼저 소멸하면 해당 호스트의 대기 파일 요청은
`host_disconnected`로 끝나고 연결과 이전 목록은 정리된다. 같은 소유 스레드와
복제 파일 보존을 포함한 계약은 [계정 객체 수명 종료](Client.md#계정-객체-수명-종료-계약)를 따른다.

On the registered host device, the account device ID equals the host ID. Client
opens the selected native container after verifying its UUID, account scope and
primary-host binding. It uses `Controller::openHostAccess()` on the storage worker
without creating a self peer, listener or second indexer. The same drive methods
work for apps on the host computer and for apps on other devices. An unavailable
or mismatched local selection fails without registering another peer with the
host's ID. `requestHost(society.generation)` retains its network-host-only behavior;
the local direct session exposes drive operations.

`container()` returns a borrowed `iiSocietyContainer::Container*` owned by Client
with a stable address. It provides `containerId`, `aliases`, `alias(key)`, recent
file filters and `refresh()`. `hostSections()` returns all nine section keys/names.
These properties can be bound through the app's existing GUI adapter.

Aliases contain files and their verified native modification times when the host
projection still matches the indexed version. Directories are navigated through
`listHostDirectory`; they do not appear in the Container's recent-file filters.

Connection and metadata readiness are distinct: `connected()` may be true while
`container()->available()` is false. Refresh negotiates drive protocol 1, reads
revision-bound catalog pages and publishes one complete snapshot atomically.
Revision changes, malformed responses or more than 100,000 catalog entries fail the
refresh. Call `refreshContainer()` or `container()->refresh()` to retry. Connection
and replica synchronization completion also trigger refreshes.
Catalog cursors follow UTF-8 binary ordering and must be preserved as opaque values.

The catalog is committed metadata and can lag external edits while indexing runs.
Direct list/stat/read operations access the live filesystem independently of it.
Host-view Aliases use `exists=true`, `available=false` and empty local source/preview
URLs. A `society://host/<hostId>/<containerId>` root identifies the host container; it is not a
native file path or OS mount. Use direct reads for bytes, or StorageMap selective
downloads for a local file. Native stat/read versions differ from catalog hashes.

## Public operations

Methods return a request ID. An empty ID means local rejection because of
disconnection, invalid input or the limit of 16 pending requests. Accepted calls
finish asynchronously with `hostDriveResponse(id, reply)`. Always check `ok` and
`error`. Callers cannot select another host, URL or credential.

- Method: `listHostDirectory(path, cursor, version)`; Contract: Empty path lists nine sections. Other directories return at most 128 entries and 240 KiB of metadata, `nextCursor` and `version`. Pass both cursor and version to continue; a changed directory fails.
- Method: `statHostEntry(path)`; Contract: Live `path`, `kind`, decimal-string `size` and native `version`, for section directories or entries.
- Method: `inspectHostFile(path)`; Contract: Assembles a bounded `iiFileProvider.FileInformation` document containing available presentation, classification and managed information without downloading the original file. Its chunks are pinned to both the file and information versions; an inconsistent document is rejected.
- Method: `readHostFile(path, offset, version)`; Contract: At most 256 KiB, base64 `data`, decimal-string `offset`/`size`, `version` and `eof`. First read may omit version; pin the returned version for subsequent chunks.
- Method: `writeHostFile(path, bytes)`; Contract: Atomic create-only publication of at most 256 KiB in an existing directory. Existing targets are preserved. Larger uploads use the existing replica submission path.
- Method: `createHostDirectory(path)`; Contract: Creates one immediate child in an existing directory, preserving existing entries and section roots.

Paths are logical section keys such as `files/Documents/note.txt`,
`models/model.safetensors`, `photos/image.jpg` and `generation-history/output.png`.
Preserve returned native Unicode spelling. Access is confined to the selected
container's nine public sections, including its configured Files volume.
Absolute paths, traversal, backslashes, private state, lease sentinels and
symlink/junction escapes are rejected. Host OS paths and credentials are never
returned as usable file paths.

`inspectHostFile`의 상세 정보는 호스트의 `SharedStorage::fileInformation`을
그대로 전달한다. 따라서 해당 분류 문서의 호스트 `nativeIdentity`나 이전
관리 이력에 기록된 작업 문서·리소스 위치 등 임의 문자열이 포함될 수 있다.
응답의 `path`가 논리 경로라는 제한은 상세 정보 전체에서 로컬 주소가
제거된다는 보장이 아니다. 수신자는 호스트 기기의 식별자와 위치를 자신의
파일 식별자나 로컬 접근 경로로 취급하지 않는다. 이 설명은 소스 분석이며
실제 사용자 컨테이너의 내용이나 특정 값이 전송되었다는 관찰은 아니다.
원본 전체를 클라이언트에 내려받지 않아도 조회할 수 있지만, 호스트의
미리보기와 버전 확인 과정에서 원본 일부를 읽을 수 있다.

```cpp
#include <iiSocietyHelper/Client.h>
iiSocietyHelper::Client client(account, discovery); // Existing signed-in account.
QObject::connect(&client, &iiSocietyHelper::Client::hostDriveResponse,
                 &app, [](const QString &id, const QJsonObject &reply) {
    if (!reply.value("ok").toBool()) return; // Surface reply["error"].
    if (reply.contains("data")) {
        const auto bytes = QByteArray::fromBase64(reply.value("data").toString().toLatin1());
        // Continue at offset + bytes.size(), pinning reply["version"].
    }
});
QString request;
QObject::connect(&client, &iiSocietyHelper::Client::changed, &app, [&] {
    if (client.connected() && request.isEmpty())
        request = client.readHostFile("models/model.safetensors", 0);
});
client.connectHost();
```

## Authorization, lifecycle and verification

The `drive.*` messages travel inside `society.sync` protocol 2 / namespace version
1. Controller verifies authorized peer, account scope, container UUID and exact
request token, then performs I/O on its replica worker. A mirror cannot be the
primary host. Existing Society dispatch through `Controller::handle()` works when
the host links the updated Helper Core; there is no additional listener or weaker
pairing mode. Pending polls reuse the exact envelope/token.

`sync_store_busy`와 `sync_endpoint_busy`는 파일 작업 전에 거부되므로 새 토큰으로
재시도한다. 커서와 버전이 모두 없는 첫 `drive.list` 요청이
`drive_directory_changed`로 거부되면 같은 요청을 최대 네 번 추가로 시도한다.
각 시도는 같은 계정 범위·호스트·컨테이너·요청 내용을 유지하고 토큰만 교체한다.
호출자가 버전을 지정했거나 이어보기 커서가 있으면 해당 오류를 그대로 반환한다.
공개 요청 ID와 최초 30초 기한은 모든 재시도에 걸쳐 그대로 유지된다. 대기 중인
작업의 폴링은 기존 토큰을 사용하며, 전송 실패 후에는 자동으로 재실행하지 않는다.

각 요청에는 30초 클라이언트 기한이 있다. 시간 초과 또는 연결 해제가 호스트의
확정 뒤에 발생했다면 생성 작업의 결과를 단정할 수 없다. 다시 연결해 대상 상태를
확인한 뒤 재시도한다. 정지, 로그아웃, 계정·호스트·컨테이너 변경이나 연결 해제는
미러를 무효화하고 대기 중인 공개 요청을 `host_disconnected`로 완료한다.

Tests cover native loopback LAN TLS and account relay without a Society app
process or client replica, multi-chunk reads, creation, metadata refresh,
cancellation, confinement, paging, changed versions, unauthorized peers/scopes
and exact-token retries. These tests do not establish production-host, physical
mobile-device or non-macOS execution.

Direct writes use the existing leased `.society-write-*` staging convention.
Container Maintenance can remove staging abandoned by an interrupted process;
active writes and successfully published files remain protected. The host-drive
tests cover orphan reclamation and preservation of the published file.

The combined client integration suite allows 120 seconds for direct and replica
sessions over both LAN and relay. This aggregate runner limit does not extend
the 30-second SDK request deadline or individual transfer/test assertions.


## Read-only canvas images and stateless export (0.10.1)

`FileSystem::readCanvas` reads native legacy snapshots and SQLite working files
through iiSharedCanvas 0.31.3 `DocumentFile::readSnapshot`. It returns detached
native document data without keeping an authoring binding or configuring the
original journal. Open authoring owners and read-only files remain usable;
committed WAL reads are part of the frozen lower SDK snapshot contract.

The free `exportMedia` GUI adapter accepts native IISC as an image source. It
exports frame zero at the complete `documentViewRegion` extent as PNG, preserving
alpha and nonempty available PNG text: original generation parameters, ComfyUI
prompt/workflow/extensions and imported text entries. Other file formats retain
their original byte-copy path. A PNG image is flattened; the native input and all
of its editable data remain unchanged. Native image export requires a PNG local
destination (Android system document URIs use the PNG picker contract); `.iisc`
destinations still require native canvas saving. Video export does not accept a
canvas image. Media limits reject oversized input/output rather than rescaling.

The caller schedules the synchronous operation. The adapter never constructs a
FileSystem, selects a drive, starts its observer or refreshes a mirror. Local
encoding borrows the one rendered tile and writes directly into the provider's
atomic stream, avoiding another complete pixel copy or encoded byte buffer. An
Android picker URI uses a private provider-owned PNG until its URI copy ends.
Malformed native input, unsupported destinations and codec failures preserve an
existing output. The existing FileSystem-owned export method deliberately keeps
its explicit owning synchronization behavior.

Native export tests include 5,001-pixel legacy/current snapshots, working,
read-only and live-authoring sources, frame-zero composition, alpha, PNG text,
unchanged source bytes/time/revision, rejected native/video/unsupported output,
and a selected-drive manifest unaffected by stateless export. The complete
installed filesystem consumer runs the same cases against the installed SDK.

---
수정: Codex (GPT-6) · 2026-12-16 08:37 KST · 독립 Helper Client와 Society 제품의 관리형 중계 지원 범위 구분

## 작성·변경 기록

- 변경: Codex | 2026-12-16T08:37:09+09:00 | 독립 Helper Client와 Society 제품의 관리형 중계 지원 범위 구분.

---
수정: Codex (GPT-6) · 2026-12-16 09:52 KST · 독립 Client의 관리형 중계 지원과 배포 범위 갱신

## 작성·변경 기록

- 변경: Codex | 2026-12-16T09:52:18+09:00 | 독립 Client의 관리형 중계 지원과 배포 범위 갱신.

---
수정: Codex (GPT-6) · 2026-12-16 10:27 KST · 계정 수명 종료 시 직접 호스트 요청의 정리 계약 연결

## 작성·변경 기록

- 변경: Codex | 2026-12-16T10:27:59+09:00 | 계정 수명 종료 시 직접 호스트 요청의 정리 계약 연결.

## 2026-12-17 직접 폴더 목록의 응답 계약

`listHostDirectory`는 요청한 폴더의 직계 자식, 디렉터리 버전, 이름 순서와
다음 커서를 확인한 뒤 성공 응답을 전달한다. 최상위 영역은 중복 없이 9개여야
한다. 유효하지 않은 성공 응답은 `host_drive_response_mismatch`로 전달한다.
호스트가 일관된 마지막 페이지에서 항목을 생략한 경우까지 증명하는 계약은
아니다. 상세 경계와 합성 LAN·중계 시험의 성공 및 실패 범위는
[Client 정합성 기록](Client.md#2026-12-17-직접-폴더-목록-응답-검증)을 따른다.

---
수정: Codex (GPT-6) · 2026-12-17 08:11 KST · 직접 폴더 목록의 응답 검증 계약을 기록한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-17T08:11:16+09:00 | 목록 응답·커서 검증과 한계를 기록한다.

---
수정: Codex (GPT-6) · 2026-12-18 12:28 KST · 직접 상세 조회와 호스트 관찰값의 전달 범위를 명시한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-18T12:28:15+09:00 | 상세 정보의 논리 경로, 호스트 식별자와 임의 위치 문자열을 구분한다.

## 2026-12-18 표현할 수 없는 직접 목록 항목

직접 폴더 목록은 공개 대상의 직계 항목이 동기화 주소 규칙을 벗어나면
항목을 조용히 생략한 성공 페이지 대신 `unsupported_or_unavailable_entry`를
반환한다. 이 응답에는 불완전한 `entries`를 넣지 않는다. 내부 제어 파일은
계속 공개 목록에서 제외한다. 이 변경은 제한을 넘는 경로를 동기화하거나
조회할 수 있게 만들지 않는다.

격리된 macOS 파일 트리에서 3,500 UTF-16 코드 단위 경계의 항목과 제한을
넘는 내부 제어 항목을 먼저 확인한 다음, 제한을 넘는 일반 항목을 추가했다.
[수정 전 시험](../build/overlong-list-red-ctest-20261218.log)은 일반 항목을
생략하고 성공을 반환하는 문제를 재현했다. 수정 후에는 일반 항목에 대해
오류를 반환하고 항목 제거 후 다시 정상 목록을 돌려주었다. 전체 호스트 드라이브,
직접 LAN·중계 목록, 긴 이름과 업로드를 포함한 [macOS 선택 회귀](../build/overlong-list-green-regression-macos-20261218.log)는
8건 모두 통과했다.

같은 Helper 구현의 [iOS](../build/iiSDKBuilder/overlong-list-ios-20261218/report.json)와
[Windows](../build/iiSDKBuilder/overlong-list-windows-20261218/report.json) 대상
라이브러리 빌드도 성공했다. Windows는 교차 빌드이며 두 플랫폼에서 해당 시험을
실행하거나 앱을 갱신한 결과는 아니다.

이 검사는 경로 한도를 넘는 공개 항목의 누락을 다루며, 다른 파일 접근 오류나
호스트의 모든 가능한 항목 누락을 독립적으로 증명하지 않는다. 실제 기기와
운영 서비스에 적용하거나 검증한 결과도 아니다.

---
수정: Codex (GPT-6) · 2026-12-18 13:32 KST · 직접 목록의 경로 한도 초과 항목과 회귀 결과를 기록한다.
수정: Codex (GPT-6) · 2026-12-18 13:37 KST · iOS·Windows 대상 빌드 결과와 실행 범위를 구분한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-18T13:32:56+09:00 | 표현할 수 없는 공개 항목의 실패 응답과 시험 범위를 기록한다.
- 변경: Codex | 2026-12-18T13:37:16+09:00 | iOS와 Windows 대상 라이브러리 빌드 결과를 추가한다.

## 2026-12-18 직접 요청의 기기 권한 제거

호스트가 인증된 기기 목록에서 접근자를 제거하면 그 접근자의 아직 실행되지 않은
직접 요청과 잠금 대기 후 재시도는 취소된다. 재인증으로 그 요청이 되살아나지는
않는다. 이미 실행 중인 요청은 완료될 수 있으며, 다른 기기와 완료된 요청 결과의
기존 캐시를 보존한다. 목록 갱신 책임과 시험 범위는
[동기화 권한 기록](Sync/README.md#2026-12-18-대기-중인-기기-요청과-권한-제거)을 따른다.

---
수정: Codex (GPT-6) · 2026-12-18 13:51 KST · 직접 요청의 기기별 권한 제거 경계를 기록한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-18T13:51:05+09:00 | 직접 접근 시 대기·실행 중 요청과 다른 기기의 범위를 구분한다.


## 2026-12-18 독립 클라이언트의 첫 목록 재시도

첫 페이지의 명시적인 디렉터리 변경 오류만 제한적으로 다시 조회한다. 고정된
페이지나 전달이 불확실한 요청을 다른 상태와 섞지 않는다. 합성 계정의 LAN·중계
시험과 SDK 플랫폼 빌드의 범위는 [클라이언트 검증 기록](Client.md#2026-12-18-독립-클라이언트의-첫-목록-재시도)을 따른다.

---
수정: Codex (GPT-6) · 2026-12-18 16:04 KST · 독립 클라이언트의 첫 목록 재시도와 고정 버전 경계를 기록한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-18T16:04:30+09:00 | 직접 목록의 재시도 조건, 요청 기한과 오류 보존을 명시한다.
