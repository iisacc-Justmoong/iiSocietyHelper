# Society synchronization in iiSocietyHelper 0.10.0

기기별 로컬 타임스탬프·호스트 차이 분석·안전 병합과 정수 상태 쿼리의 현재 계약은
[스냅샷과 안전 동기화](Snapshots.md)에 정의한다.

Sync is included in the default Helper Core target. Include
`<iiSocietyHelper/Sync/Replica.h>` and use `iiSocietyHelper::Sync`.
Build from the iiSocietyHelper repository root; see [component usage](../Consolidation.md).

[Windows build and execution](WindowsBuildAndRun.md)

The bounded host-drive paging regression establishes a stable fixture with
iiFileProvider's presentation lifecycle barrier before pinning a directory
page. Preview-companion publication legitimately changes native directory
metadata; production requests continue to reject mixed directory snapshots.
Rich information and asynchronous intake remain covered by separate tests.
Scans revalidate the visible child names when only a directory's native metadata
changes during preview publication. Real new/deleted names and changed file
payloads still reject the snapshot. Confined deletion drains that file's preview
job and removes only a verified provider presentation through the pinned parent
descriptor/handle, allowing an emptied directory to be removed without following
links or deleting unrelated companions.
An otherwise empty folder containing only the provider's persistent lease file
is moved under private recovery while its lease is locked exclusively. The
stable lock inode is retained, rather than unlinked beneath waiting writers.

Historical standalone package release: **0.8.4** (2026-10-19). This patch packages the current
source snapshot; build, test and installation evidence is recorded in the SDK
patch-release report. Earlier versioned feature notes remain historical.


Targeted in-process downloads can include `expectedVersion` in local
`Replica::handle` begin/chunk/commit calls. The replica checks the selected
revision under its operation lock before accepting bytes or publishing a file.
Changing metadata or a local edit invalidates the old download; the existing
size/SHA-256 verification and atomic publication remain authoritative.

## File presentation and classification

`iiFileProvider` presentation documents contain local file identities and native
change tokens. Live replica scanning excludes `.iisacc-preview` companions,
provider publication stages, private catalog directories and lock files. Each
verified Society drive regenerates these derived previews after receiving the
original asset. An adjacent `.iisacc.json` in a scanned public section is
eligible for replication. The `presentationsAreRegeneratedWhileUserClassificationStillReplicates`
regression checks that one such synthetic file is indexed and provider state is
excluded; it does not verify receipt or reconstruction of the receiving device's
classification index and native file identity. `FileCatalog` classification
documents stored under `.society-runtime/classifications` are outside the replica
scan. Explicit object archives can still include portable preview companions
through iiFileProvider packaging.
Direct host `drive.stat` finishes provider enrichment before issuing its native
version, so adding preview attributes cannot invalidate the following chunked
read. This work stays on the existing storage worker; source changes still fail
the confined file version checks.
Confined hashing/chunk reads normalize only the provider's own native attribute
change-time using the already pinned file identity. This performs no additional
path resolution and still detects external edits that restore modification time.
Public host listings/catalogs and direct file reads hide provider control paths;
the lower replication protocol can carry eligible adjacent documents. That does
not establish that received classification is usable on another device.

## Direct container drive protocol

Version 0.8.1 adds `drive.describe/catalog/list/stat/read/write/mkdir` inside the
existing authenticated `society.sync` envelope. Controller retains authorized
peer, scope, container UUID and exact-token checks and performs I/O on its storage
worker. Mirrors cannot act as the primary host. No extra listener is required.

`Controller::openHostAccess()` serves only the direct `drive.*` endpoint, without
replication, filesystem watchers or another background indexer. iiSocietyClient
uses it for apps on the registered host device; the existing host owns indexing
and committed catalog metadata.

Catalog pages pin one namespace revision. Live list/stat/read operations use the
confined native filesystem independently of indexing. Pages contain at most 128
entries and 240 KiB of metadata. Native-version-pinned reads and atomic create-only
writes are limited to 256 KiB per call. Directory creation requires an existing
parent. Section roots, existing targets, private state and redirect boundaries
remain protected. `iiSocietyHelper.Sync.HostDrive` covers these contracts.

Version-pinned payload reads do not acquire the cross-process mutation lock for
each chunk. They validate the authority and selected drive before and after reading, verify
the file identity and change token on the opened native handle, and recheck the
path before returning bytes. A changed file, replaced path or changed drive is
reported as an error instead of returning the collected bytes. Unpinned reads,
create, update, index and other mutation-sensitive operations retain their existing lock; a busy
writer cannot be mistaken for permission to mutate. This avoids a durable lock
file write per read chunk without disabling version or confinement checks.

Regression fixtures create valid `.societycontainer` directory packages. The
ConfinedFiles public/private recovery test exercises the current directory drive
layout and root replacement; it no longer creates a rejected legacy disk image.

Applications consume the protocol through iiSocietyClient 0.2.0; its
`docs/HostDrive.md` documents public methods, lifecycle and error handling.

<a id="메타데이터-우선과-선택-다운로드"></a>

## Metadata priority and selective download

The host's initial indexing runs in a separate thread and SQLite connection from replication-request handling. After examining directory listings, it finalizes SHA-256 starting with small files and thumbnails, saving in short transactions after at most 64 items or approximately 50ms. The preceding batch is committed before reading files larger than 1MiB. File hashing does not hold the replication-work lock; `changes` responses from `Controller` provide already committed lists. Small-file listings and transfers can proceed before hashing of a new large model completes.

The index is maintained even if the index is cancelled or the next file fails. Upon restart, items with the same file identifier, size, and timestamp are not re-read. The deletion decision is performed after reconfirming the absence of the current path after the entire traversal and file inspection. The file identification status is re-inspected even after the hash to avoid confirming stale hashes from concurrent modifications. `iiSocietyHelper.Sync.Indexing` checks for false deletions caused by large hash metadata responses, early confirmation of small items, reuse after cancellation, and concurrent file regeneration.

Using `Replica::handle(peer, request)` directly maintains the existing synchronous indexing behavior. Consumers with a separate index manager can query only the list confirmed by the third argument `refreshIndex=false`. The operation to open a separate SQLite connection waits up to 2 seconds when competing with short index transactions. Host termination and container replacement cancel and clean up the index thread, while asynchronous app termination does not block the calling thread. The initial SHA-256 calculation itself and the filesystem I/O time for individual large files are still required.

Idle hosts do not re-index the entire tree every second. File monitoring events request an index after the existing 75ms debounce, and manual synchronization also requests it immediately. Monitoring is limited to a maximum of 8,192 files, and in POSIX, to 1/8, iOS of the process file handle soft limit, while in Android, it is additionally limited to a maximum of 128 files. kqueue monitoring ensures that it does not exhaust the handles required by TLS, SQLite, or the original file. Changes outside this limit or missed events are supplemented by a full traversal every 30 seconds. Replication requests and client synchronization timers continue to operate at 1 second intervals. If a new local file is created during an ongoing index, it is checked in the next index cycle, and received pushes use their own verification and revision confirmation path without waiting for index completion.

`SOCIETY_SYNC_TRACE=1` displays only the monitoring count limit applied during initialization in the diagnostic log. The `Indexing` check verifies whether file reading, TCP socket opening, and manual re-indexing can continue after a process that lowered the file handle limit to 256 has listed 300 files. The reproduction and disappearance of real-device kqueue errors due to the difference between the macOS and iOS monitoring backends are verified via separate device logs.

`Controller` first replicates the host's revisions and lists using the default `MetadataFirst` policy. Existing consumers using `Synchronizer` directly retain the default `FullReplica` and select it through `setContentPolicy`. An entry without an original in `StorageMap` is not interpreted as a local-file deletion. When a host change reaches a verified cache, the previous bytes are invalidated. Local changes not yet approved follow the existing conflict-preservation path.

`StorageMap::request(keys)` fixes the selected version. After completion, SHA-256 ·size is verified and atomically published, and host version changes cause the request to fail, requiring reselection. Cancel stops additional downloads after the in-progress chunk bundle and does not publish the unfinished original. Partial files are continued from the next explicit request. Files completed locally are submitted to the host via the same protocol and receive a confirmed revision.

Even when many previous uncommitted changes remain on the client, metadata for remote-only files is applied and published first. After preserving the structural order of directories and deletions, processing proceeds through metadata, host confirmation of held bytes, explicitly selected originals, and the remaining identifying data and conflict reconciliation. A selected original completes its request immediately after its own file validation and atomic commit, without waiting for other files' uploads or conflict reconciliation. Existing local changes continue to use the conflict-preservation path and are neither deleted nor forcibly approved.

New local files not yet in the host journal are submitted after selective download and before adjusting the original of irrelevant conflict files. Maintain the entire submission manifest validation and parent directory order, prioritizing recent local changes among new files. At this time, do not advance the cursor by passing unprocessed items. After upload, re-fetch the host journal and first reflect the confirmed revision of that file. `OnDemand` Regression checks verify whether list posting, selective download completion, new file upload, and host confirmation proceed even when the response of irrelevant conflict files is stopped.

Installs consumers' `installed_on_demand` same priority·cancel·select source checks are executed against the deployed SDK.

In asynchronous index recursion, the first namespace change signal is not considered as the completion of indexing for all files. Offline file publishing and slow provider concurrent local commits verify that the target path appears in the actual repository map.

Photo aliases and previews, each no larger than 512 KiB, and the model's `model_index.json`, no larger than 1 MiB, are received first as identifying data. Ordinary image previews are generated on the host as 256 px JPEGs. Decoding input is limited to 32 MiB and 64 MP, and responses to 512 KiB. An unsupported preview does not hide the original list. Originals are transferred only on selected requests. After provider I/O, journal re-entry waits for the lock for up to 2 seconds, so temporary contention with list publication does not report an already successful save as a failure.

At most 16 previews are processed per round. The next round handles new model requests and generated-result uploads before all previews for a large gallery are received. `iiSocietyHelper.Sync.OnDemand` checks this processing order, initial lists and previews without original transfers, downloading only selected models, generated-result uploads, preventing false deletions after restart, rejecting changed versions, and cancellation and resumption during transfer.

`BleDiscovery`/`NearbyBootstrap` exchange small connection information with nearby devices. Authenticated Wi-Fi/LAN file transfers process at most 4 chunks concurrently and use binary-body negotiation from iiWebServer 0.6. Refer to [connection flow, API, platform support, and verification scope](NearbySync.md). Host permissions, committed revisions, and provider separation follow the [Namespace contract](Namespace.md). Resumption and SHA-256 verification are retained.

It uses `iiSocietyContainer` 0.14.0 and above. Files have no default directory. Documents, Audios, 3D objects are also regular user items and are treated identically for remote deletion, file replacement, and retransmission. Unsynchronized content in non-empty local directories follows existing conflict preservation rules. Initial host adoption preserves the entire existing user folder as a recovery area and leaves no empty default folder in Files. `Replica` and `Controller` tests validate this contract. The top-level `Photos/` is an independent `photos` section.

C++23/Qt SDK synchronizes Society container data running on different devices. It accepts authenticated Society connections from the same account to perform change detection, bidirectional transfer, resume recovery, and conflict preservation. `helloWorld()` is maintained for existing consumer compatibility.

<a id="책임과-의존-방향"></a>

## Responsibilities and dependency direction

- Components: Helper Core; Tasks performed: Same-device IPC, account/client access, storage and synchronization; Dependency boundaries: Uses Container, Account, ServerHost and native Monitoring.
- Components: `iiSocietyHelper::Sync`; Tasks performed: Container replication and authenticated host file access; Dependency boundaries: Implementation within Helper Core; no separate SDK package.
- Components: iiSocietyContainer; Tasks performed: Container UUID, 9 areas, and local shared OS provider; Dependency boundaries: Does not know the synchronization protocol.
- Components: iiWebServer; Tasks performed: Authenticated general request/response, LAN TLS legacy relay, limited file service; Dependency boundaries: Society  does not know change history and conflict policy.
- Components: `iiSocietyHelper::Client`; Tasks performed: Account discovery, pairing and host access; Dependency boundaries: Uses Core Sync and Account; never references Product sources.
- Components: Society  app; Tasks performed: First login/host selection, app lifecycle/screen; Dependency boundaries: Connects Client's shared authentication configuration and Sync and manages host roles.

Reuses the existing Qt 6.8.3 Core/Gui/Network/Sql, SQLite, and TLS from iiWebServer 0.6.0. No new external library, server, or paid service is added. Hashing uses Qt's [QCryptographicHash](https://doc.qt.io/qt-6.8/qcryptographichash.html), inter-process work exclusion uses [QLockFile](https://doc.qt.io/qt-6.8/qlockfile.html), and the replica journal uses SQLite rollback journaling in DELETE mode with synchronous=EXTRA. Maintenance and licensing follow the terms of the existing Qt/SQLite/SDK configuration. Only the version and conflict policies specific to Society are implemented in this SDK.

<a id="공개-api"></a>

## Public API

- `Controller` : dedicated work thread, container open/close, authenticated device set, sequential synchronization, remote request handling.
- `Replica` : Namespace permissions/revision graph of a single thread, SQLite  change journal and local projection. `scan`, `changes`, `record`, `handle`, per-device cursor persistence.
- `ObjectProvider` : host's content hash-based byte placement/recovery. Executes `DirectoryObjectProvider` and `RemoteObjectProvider` to `Controller::placeObject` / `restoreObject`.
- `Synchronizer` : bidirectional transfer of one remote Society and one session. Separates transfer implementation with `requestReady` and `receive`.
- `RemoteFiles`, `filesHandler`: Remote Files browsing, atomic download, and Files-only services. Full container replication is a separate authenticated `society.sync` protocol.
- `RemoteUpload`, `uploadingFilesHandler` (added 2026-12-09): device-targeted upload into another device's Files. See "Device-targeted upload".

Windows `filesHandler` provides Files listing, metadata, read, and new file/directory creation using Sync's native file access. Uploads publish as public hard links after completing private temporary files without overwriting. If the same name already exists, it preserves the existing file and rejects. Universal iiWebServer POSIX FileShare is called from Windows or ServerHost does not back-reference Sync. This Files projection does not open other areas such as Models, and full container changes are handled via the Replica protocol.

```cpp
#include <iiSocietyHelper/Sync/Sync.h>

// transport is a Society transport object that has already verified account credentials and TLS.
iiSocietyHelper::Sync::Controller sync([&](const QString &peer, const QJsonObject &request) {
    return transport.request(peer, request);
});
sync.open(containerRoot, verifiedAccountScope); // 64-character lowercase SHA-256 scope
sync.setPeers(authorizedPeerIds, remoteHostIds);
// transport request handler: sync.handle(authenticatedPeerId, envelope)
// transport completion callback: sync.receive(transportRequestId, response)
// Logout, container change, or OS background execution time expiry: sync.close()
```

`Controller` and its transfer callback are used in the app thread. `open()` is asynchronous and checks the result via `available()` after `changed()`. File hash, SQL, and actual application are performed in a dedicated thread. `synchronized(peer)` means reapplying the host commit result of the submitted change in that session and that the cursor was saved, but it does not mean the entire initial indexing still in progress on the host is finished. It records local changes even if there is no connected peer. The remote host list is deduplicated and sorted for sequential processing, local file changes are detected via QFileSystemWatcher, merged during 75ms, and synchronization is immediately scheduled. Changes that arrive while in progress are reprocessed immediately upon completion. Replication and client rechecks occur every 1 seconds, and missing events and monitoring limit exceeded paths for idle hosts are supplemented by full indexing every 30 seconds. OS monitoring paths are up to 8,192 in number. Mobile Society performs both download and upload via client request without creating a host listener.

`Replica::handle()` is an internal work API that has completed authentication. It must not be exposed directly to the network. `Controller::handle()` checks the currently authenticated peer set, scope, protocol, and request size. Merely knowing the public scope does not grant access rights. The SDK receives a password, cookie, or daily seed, or does not send a iisacc HTTP request. Account switching and logout in the app cancel previous responses and in-progress file operations by changing the work generation number.

<a id="호스트의-동일-드라이브를-미러링하는-절차"></a>

## Procedure for mirroring the host's same drive

Authentication verifies the logical UUID and device replica UUID of the authenticated host via protocol 2 + `namespaceVersion: 1`'s `describe` response. The previous independent drive merge protocol 1 is rejected. The first connection pins the host to `bindHost` and preserves the contents of the existing 9 client areas to `.society-sync/detached/<old-id>-<migration-id>/`. Since the move plan is committed to SQLite first and the area root is maintained, recovery occurs at `open()` even if UUID changes or some moves are interrupted immediately after.

`SocietyDrive::adoptReplicaIdentity` adopts the host UUID and transitions the native public status to `replicaReady: false`. After receiving and catching up with host metadata and additional changes during transfer, it publishes to `completeReplica` and starts bidirectional synchronization. Files exclusive to the previous client are not uploaded. To add existing files to the new drive, they are explicitly retrieved from the preserved recovery area. Offline editing, creation, and deletion after initial mirror completion are propagated to another client via the host on the next connection.

`binding(path)` reads the primary, logical UUID, completion status, and recovery path of the local mirror. `mirrorChanged` is the event when the product reopens the drive object and screen. The device local ownership record of `claimPrimaryHost` / `primaryHost` prevents a new desktop with a smaller ID from replacing the existing host. The mirror does not automatically become the host.

<a id="저장과-전송"></a>

## Save and Transfer

Synchronizes the relative paths of 9 areas. Ordinary files, directories, and deletion records are the targets. The root's `.society-drive.json`, `.society-sync/`, login and pairing group status, and Helper messages are not transferred. The logical container UUIDs of the host and all clients are identical. The replica UUID and OS provider's internal registration ID are maintained per device. Finder, Files, and public `filesHandler` continue to expose only `Files/`.

iiSocietyContainer also synchronizes empty folders by type created in `Models/` of the new container as ordinary directory items. Therefore, the number of file changes and page boundary tests compare after the cursor of the container's initial scan. The manifest format of the initial folder is also checked, and the first mirror recovery test jointly verifies the private preservation of previous files and the restoration of the host's empty model folder structure.

`.society-sync/journal.sqlite` is device-local metadata and is bound to the account scope and container UUID. It stores per-file SHA-256, vector clock, version, increasing cursor, deletion tombstone, and the relative device's replica/container ID and bidirectional cursor. If the device and file ID, size, and modification/change time of the actual file remain unchanged, the hash is not recalculated. The change list reads up to a fixed upper-limit cursor of 128 items, approximately 256 KiB at a time. Changes after that are sent in the next session. Sessions with no changes do not send file bytes.

`describe.manifestVersion = 1` relative peers complete bidirectional identifier exchange before file bytes. The host collects all `changes` pages, and the client also sends the relative path, type, size, SHA-256, vector clock, version, and sequence number first to `manifest` pages. Each manifest has a maximum of 250,000 items and is sent in units of 128 items, 256 KiB. The full identifier is the value where the compact JSON of each item and the newline are placed in order at SHA-256. The receiver validates the page order, cursor, replica ID, and full hash, then ACKs the last page. If the ACK is out of sync, file bytes are not transmitted. Manifest reception does not modify files or temporary chunks, and the client validates and stores the host revision in a separate journal page before applying the file. Independent files of the first mirror are excluded with an empty manifest, and newly created changes or conflict copies during download are all re-announced before upload. The transmission request is bound to the confirmed manifest ID. Older hosts that do not advertise Namespace support reject the connection and return an update error.

Large files re-check the manifest at chunk boundaries after processing approximately 1 seconds of payload. Since processing occurs in directory preparation, deletion from deep paths, and small files, new small changes do not wait for the entire large file to complete. Partial files and incomplete cursors are held and resume from `begin.offset` without resending the completion chunk. Manifest ACKs are re-verified each time they are updated. This time is a reservation baseline and is not the completion upper bound including request delay, hashing, and file application time. Download and upload new modifications/deletions with priority and verify chunk offset continuity via delayed response regression.

The file is written to 256 KiB chunks in `.society-sync/transfers/`. Retransmission of the same chunk is not applied redundantly. After verifying the completed size and SHA-256, it is installed via atomic relative rename within the directory. Damaged completed temporary files are removed to receive again in the next attempt while keeping the existing destination. A retained partial file resumes from already verified bytes; after a replica closes, housekeeping may remove abandoned bytes immediately and the next attempt restarts from offset zero. If the in-progress source changes, the corresponding transfer is failed and the new version is processed in the next round.

Managed temporary writers use the Qt-free `iiFileProvider::TemporaryLease` primitive. A receiver retains a shared lease on `.society-sync/transfers/` from an accepted file `begin` across separate `chunk` and `commit` requests until completion or `Replica::close()`. An idle replica holds no transfer lease. Provider restoration holds a shared lease for the entire `provider-<UUID>.part` lifetime, including remote I/O while `operation.lock` is released. Windows Files uploads retain an uploads-directory lease through publication and temporary removal, and Windows filesystem capability probes retain a `.society-sync/` lease until both `capability-<UUID>` and its `.link` hard link are removed. macOS cross-volume installation retains a destination-parent lease around `.society-install-<UUID>` staging. Remote provider object, verification, and download staging also holds its private runtime-directory lease. Failure to acquire a safe lease returns the existing operation error without creating temporary bytes.

`StorageMaintenance::runOnce()` can remove recognized abandoned parts and staging files only after an exclusive parent-directory lease succeeds. The shared lease protects all active writes in that parent directory; it does not turn a partial transfer into durable user data. The durable `.iisacc-temporary.lock` sentinel is excluded from replicated records and Windows Files requests. Private recovery files, journal databases and WAL/SHM files remain outside this temporary-cleanup policy. The `iiSocietyHelper.Sync.Replica` regression runs housekeeping between transfer requests, after completion while the replica remains open, after closing an incomplete transfer, and during provider I/O with the journal lock released; it also rejects sentinel replication.

The vector clock is used for tracking causal relationships of submissions, and the confirmed order is determined by the host's revision journal. The client submits the base revision and receives the host's decision. Editing files of an old base preserves the host state and keeps other content `.sync-conflict-<version>`. In structural conflicts, the directory is maintained to avoid losing child files, and files are left as conflict copies. Filename length and existing conflict names are checked, and case-insensitive Unicode normalization conflicts are returned as errors. It follows detailed decision rules [](Namespace.md).

On POSIX, an existing regular file selected for replacement or removal is moved without replacement to same-volume recovery after a pending record has been written and flushed. The receiver checks the observed file state and, when supplied, its content hash; removal also verifies the captured bytes. Recovery metadata is stored under `.society-sync/recovery/`, while a separate Files volume may retain the file under that section's `.society-recovery/`. Windows removal creates its recovery hard link from the already-open delete handle; existing-file replacement still archives by path and can race. Native Windows execution of the new removal cases remains outstanding. Recovery data is not synchronized or automatically deleted, and another process writing an old open handle may still change retained bytes. See [the recovery and verification boundaries](Snapshots.md#2026-12-18-일반-파일-삭제-중-외부-편집-보존).

<a id="경계와-운용-제약"></a>

## Device-targeted upload

`RemoteUpload` sends one regular local file to an authorized device's Files through the same authenticated request transport as `RemoteFiles` (`RequestSender`; Society uses the paired TLS peer). Hashing and chunk reads run on a worker thread; requests and signals stay on the owner's thread. The remote path is relative to Files and must not exist. `upload()` returns false without a request when busy or for an invalid path. Signals are `stateChanged`, `uploadFinished` and `uploadFailed`.

The host wraps its Files handler with `uploadingFilesHandler(container, filesHandler(container))`. It handles `uploadBegin {path, size, sha256}`, sequential `uploadChunk {upload, offset, data}` (Base64, at most `FileShare::ChunkBytes` = 256 KiB decoded), `uploadCommit` and `uploadAbort`, and forwards every other operation unchanged. Safety checks on POSIX hosts:

- The Files root is pinned by device and inode. Each folder component is opened with `O_NOFOLLOW|O_DIRECTORY`, so symbolic links are rejected.
- Paths reject empty, `.`, `..`, absolute, `\`, `:`, NUL, control files, `.iiwebserver-` and `.society-` names, and components over 255 bytes. New Files destinations must also fit the 3,500 UTF-16 code unit logical path limit including the section key and separator.
- The target must not exist. Size is at most 8 GiB and must fit the free space. There are at most four concurrent sessions per handler. A session belongs to the peer that began it and expires after 120 seconds idle.
- Data goes to a hidden `.iiwebserver-upload-<uuid>` file in the target folder, created with `O_EXCL`. Commit verifies size and SHA-256, calls `fsync`, publishes with a no-replace `linkat`, removes the temporary name, queues presentation and records the file in the container index. Failure removes the temporary file; if indexing fails after publication, the published file remains.

Windows hosts also receive these uploads. The receiver keeps the opened parent-directory chain and an exclusive temporary file handle throughout the session, rejects reparse traversal, flushes verified bytes and publishes a no-replace hard link relative to the retained parent handle. Once publication succeeds, private-name cleanup is retried on destruction if its first attempt fails. Other unsupported platforms answer `upload_unsupported_platform`. `tests/sync/remote_upload.cpp` (`iiSocietyHelper.Sync.RemoteUpload`) covers chunked upload, atomic publication, existing names, symbolic links, peer binding, offsets, checksums, oversized chunks, session limits, cancellation and empty files.

## Boundary and operational constraints

- macOS / iOS / Android /Linux uses POSIX file access, while Windows uses native NT file handles. Windows local volumes must support file IDs and hard links. Since opening checks for actual recovery link creation, reading, and cleanup in the private area, it is not judged solely by support flags. Volumes that do not support recovery hard links, such as UNC /network drives and FAT, are rejected. Windows cross-build and actual Windows /Wine execution results are recorded separately.
- The journal and file projections for consumer apps reside on device-local disks. Object storage on NAS/S3 uses ObjectProvider. Known network file systems such as SMB/NFS, symbolic links and special files, container replacement, and journal-bypass paths are rejected. POSIX restricts paths through `openat`/`O_NOFOLLOW` and root-inode checks. Windows uses `RootDirectory`-relative opens through [NtCreateFile](https://learn.microsoft.com/en-us/windows/win32/api/winternl/nf-winternl-ntcreatefile), rejects reparse points, and verifies the volume and 128-bit file ID. All parent-directory handles are retained throughout the operation to prevent path replacement. Concurrent writes to files being read or hashed are rejected; sharing violations are retried during the next synchronization.
- Reserved device names in Windows, ADS separators, trailing dots and spaces, and names that cannot be represented in Win32 are rejected without modification. Names are not automatically normalized or changed to other names.
- Component names are UTF-8 255 bytes or less, and ordinary logical paths are 3,500 UTF-16 code units or less. A name ending in `.iisacc.json` may extend an otherwise valid path by the suffix length; the suffix alone does not establish ownership. The OS's shorter path limit also applies. A single container check allows a maximum of 250,000 items, and a single vector clock allows a maximum of 64 replicas.
- The initially authenticated primary host ID is fixed. If the same host selects a different drive, existing mirrors and untransmitted changes are preserved in the recovery area, and a new initial mirror is started. Arbitrary automatic switchover to another primary is rejected. Journal recovery for the same logical host rechecks by resetting the cursor.
- Deletion records and recovery data are not automatically garbage collected. The possibility of returning permanently offline devices is maintained, and disk usage is cumulative. Transmission stops when storage space is insufficient.
- Windows chunk data is recorded with write-through and `FlushFileBuffers`, and replacement, hard link, and recovery moves are performed as open directory relative NT operations. Process interruption recovery and power-off durability are distinguished, and Windows power-off testing is separate.
- Atomicity is at the file level. It does not snapshot multiple files or the database in use as a single transaction. The consuming app must store a synchronizable completion state via database backup/close and consistent file export.
- Requests to `Controller` wait up to 120 seconds and recheck pending responses at 1 ~ 100ms intervals. The hash does not block UI threads and checks cancellation between each block. After termination, callbacks on the send object must also be released.

<a id="빌드설치검증"></a>

## Build, install, and verify

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="/Volumes/Storage/Qt/6.8.3/macos;$HOME/.local/SDK"
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure
cmake --install build
cmake -S tests/consumer -B build/consumer/build \
  -DCMAKE_PREFIX_PATH="/Volumes/Storage/Qt/6.8.3/macos;$HOME/.local/SDK" \
  -DiiSocietyHelper_DIR="$HOME/.local/SDK/iiSocietyHelper/lib/cmake/iiSocietyHelper"
cmake --build build/consumer/build --parallel 4
ctest --test-dir build/consumer/build --output-on-failure
```

Public headers are installed in `include/`; source headers reside beside their implementations. iOS uses a static library, while desktop and Android use shared libraries. Install `iiFileProviderTemporary` (target `iiFileProvider::Temporary`), iiSocietyContainer 0.15.0 or later with its `Maintenance` target, and iiWebServer 0.6.0 for each ABI first. The standalone temporary package has no Qt dependency and does not require the higher-level iiFileProvider GUI or provider targets.

File access contract checks verify chunk retransmission, hash and partial read, original preservation, actual symbolic link bypass rejection, recovery move retry, and root replacement. Windows generates a reparse fixture with `CreateSymbolicLinkW`, so Developer Mode or symbolic link creation permission is required. The `QFile::link` Windows shortcut is not used for fallback verification. For cross-execution, specify `IISOCIETYHELPER_SYNC_TEST_DIRECTORY` as the path visible to the target runtime `build/`.

The checks cover 9 areas excluding private roots, page cursors, actual bidirectional files/directories/deletions, receiving past deletion history on new devices, concurrent modify/delete/type conflicts, abort/lost ACK/retry, hash errors/path bypass/filename conflicts, authentication revocation/token reuse rejection, and handling the mobile client role of actual loopback TLS. Installing consumers run the same feature checks without referencing headers/libraries from the source tree and also verify that retired package targets are not imported. Wi-Fi and OS background verification between physical devices are distinguished from these checks.

The real loopback TLS test allows up to five seconds for the initial client upload and a host filesystem edit to reach their destinations, retaining bounded convergence checks under concurrent disk and indexing load; this test budget is not a product latency guarantee.

`./install.sh` performs the same configuration/build/check/install and the installation consumer checks of `build/consumer/build/`. Paths can be changed to `QT_PREFIX_PATH`, `INSTALL_PREFIX`, `CMAKE_PREFIX_PATH`, and the default SDK search path includes `$HOME/.local/SDK`.

## License

SPDX-License-Identifier: MIT

The self-written code and documentation of iiSocietyHelper::Sync are under the MIT License. The full terms follow [preserved Sync license](../../licenses/Sync.LICENSE). Licenses for Qt and other external components are maintained separately.

Regression checks verify if 0.4.0 multi-manifest ACKs precede the first byte, if byte transmission from incorrect ACKs occurs 140 times, if actual TLS propagation of creation/modification/host changes without manual calls happens 0 times, and if it ends within the 1.8 second inspection limit. Period and inspection limits are not completion times guaranteed by the network or OS.

Apple platform large files SHA-256 use OS default CommonCrypto. Deployment Qt 6.8.3 software SHA-256 bottlenecks are reduced while maintaining hash format, file handle/modification checks, and per-block cancellation contracts. System libraries from macOS / iOS SDKs are used without additional packages or server dependencies, and other platforms maintain existing Qt paths. Empty files, SHA padding boundaries, 1MiB read boundaries, and binary inputs are compared against Qt's independent results. API rationale is [Apple CommonCrypto   CommonDigest](https://developer.apple.com/library/archive/documentation/System/Conceptual/ManPages_iPhoneOS/man3/CC_SHA512_Update.3cc.html) documentation.

When returning desktop process ownership, complete the cancellation of the previous task and the termination of file/DB handles before passing the lock to Controller::closeAndWait(). A regular close() maintains the existing asynchronous cancellation. The controller check verifies whether the next Replica can acquire the lock immediately upon return during an actual large-scale file scan.


<a id="모바일-비동기-실행-050"></a>

## Mobile asynchronous execution ( 0.5.0 )

`Controller::inspectContainer(path, scope)` reads from existing replica work thread in container UUID ·mirror binding·primary host and passes to `containerInspected` . No need to call `Replica::binding` / `primaryHost` directly from UI. Query does not create database or replica directory and discards old results when new query arrives. Signals and `RequestSender` are processed in Controller-owned thread and file system work is executed serially in work thread.

`open` 's initial preparation, SQLite , monitoring registration, hash, manifest, and chunk processing are asynchronous. After initial open failure, it can retry by `open` with same path and account. In-progress or prepared same container is not re-initialized redundantly. `close` requests cancellation and returns immediately. When discarding mobile object, calling `shutdownAsync()` causes work thread to clean up resources and terminate itself. Subsequently, that Controller cannot be opened again. Desktop execution right handover maintains `closeAndWait()` . Default destructor waits for work cleanup for desktop compatibility.

`RemoteFiles` 's destination open, Base64 chunk check, write, and final `QSaveFile::commit()` are also performed in separate work thread. While saving, it maintains `busy()` and passes `downloadFinished` only after commit completion. Cancellation and object destruction do not wait for work and invalidate late callbacks. Failed transfer preserves existing destination file. Already running OS file operation checks cancellation upon return.

0.5.0 changes the ownership implementation and destruction boundary of RemoteFiles, so consumers must rebuild. The dynamic library's ABI name is separated as `0.5`; the existing `0` library is not replaced with the new implementation. Synchronization protocol 2 and the disk format are retained. It reuses [worker objects and queued connections](https://doc.qt.io/qt-6/qthread.html)from the existing Qt Core, with no new external dependencies.

`iiSocietyHelper.Sync.Controller` performs asynchronous lookup, discards stale results, retries after initial failure, checks 1 GiB during asynchronous termination, hands over desktop execution rights, preserves successful downloads and incomplete files, and checks actual local TLS bidirectional synchronization.

Photos is the top-level section of Container 0.13.0. It is automatically enumerated from `allStoreSections()` to apply normal section transfer and host adoption rules. Existing path migration is performed by the Container, and all synchronized participating devices must use the new layout. Society. Photos' TLS integration test checks `Photos/`'s alias, preview, and original channel together.

<a id="무결성-검사-진행-보고"></a>

## Integrity check progress report

`Replica::setVerificationProgress` and `Controller::verificationProgress` deliver the actual bytes of SHA-256 processing. It starts from per-file 0, and progress events mean processed bytes. It does not stand in for hash success or transfer completion. The controller delivers up to approximately 10 Hz from its own thread, along with start and end chunks, and discards events from the previous container. Separated from the transfer progress signal, this allows observation of progress even while the mobile OS's persistent execution task is performing large model checks. OS execution permission is the responsibility of the consumer app. ConfinedFiles test checks accurate hash, per-chunk progress, and intermediate cancellation together.

## Provider file information on the host drive

`drive.describe` advertises `inspect` and `fileInformationSchema: 1`. File rows
from `drive.list`, `drive.catalog` and `drive.stat` carry an `information`
descriptor (`provider: iiFileProvider`, `action: drive.inspect`, `schema: 1`).
Listing remains metadata-only; neither indexing nor downloading a local replica
is required for direct host inspection.

Send `drive.inspect` with the pinned container identity, logical `path` such as
`files/brief.txt`, and optional decimal-string `offset` (default `0`). The host
uses `SharedStorage::fileInformation` and returns the provider's actual details,
preview and published classification as one JSON document split into at most
256-KiB decoded chunks. Each response includes `data` (base64), `offset`, `size`,
`eof`, the native source `version`, and an `informationVersion` SHA-256 of the
whole serialized document. The document is limited to 3 MiB.

Every continuation must carry both returned versions. `drive_file_changed` rejects
a changed original; `drive_information_changed` rejects an updated preview or
classification even when the original is unchanged. Offset, document bounds,
control names, container identity and ordinary confined-path checks apply before
data is returned. Private companions are never published as user files, and no
host-native address is added to the projection. The operation shares the existing
authenticated account/peer channel and permissions of direct file reads.

`iiSocietyHelper::Client::inspectHostFile` assembles these chunks asynchronously,
validates their sequence, bounds and document checksum, and emits one
`hostDriveResponse` containing `information`. It does not read/materialize the
original. Unknown formats retain a truthful information card. Missing or invalid
classification is explicit, independent of content-preview availability.

## Source layout

Implementation files and their headers live together under `src/`. Existing feature and platform subdirectories retain their responsibilities. Build configuration, tests, documentation, resources, and maintenance scripts remain at the project root. Configure and build using the repository-local `build/` directory.
# Native Files volume

On macOS, Society's public APFS volume contains only the Files namespace. `ConfinedFiles` resolves
the Files section through the container SDK's verified volume identity; other sections and recovery
metadata remain on the private data volume. Public-volume removal invalidates the open filesystem.
Transfers crossing these two volumes copy to a temporary destination before publishing the file, and
recovery copies preserve the previous bytes. Arbitrary symlinks remain rejected. Native integration
coverage lives in `tests/sync/confined_files.cpp`; test inputs and temporary fixtures are created below `resources/`.

`Controller::setPeers` accepts an authenticated account host and container expectation. A matching authority may replace the old mirror host; existing data and pending edits move to `.society-sync/detached/` before adoption. A mismatched host/container fails before any adoption or upload. Without an explicit expectation, the existing primary-host restriction remains.

### Local failure diagnostics

Set `SOCIETY_SYNC_TRACE=1` when launching a development build to log changed synchronization error messages. It is disabled by default and does not print account credentials, proof keys or protocol payloads. The UI retry state alone does not establish a successful host connection.

Initial `MetadataFirst` connection does not wait for the full download of photo identification files and previews. It first prepares the host's verified list and model index, and recovers up to 16 photo identification files in subsequent synchronizations. The missing list is retained on disk and continues after restart, and the original model is downloaded only if explicitly requested.

`hostValidated` is the point at which host/container match and prepared mirror are confirmed in the currently authenticated transfer. It occurs only after bootstrap completion in the first connection. The meaning of `synchronized`'s full round-trip completion is retained, and consumers can separate the photo upload queue and onboarding readiness status.


## 2026-12-13 원격 다운로드의 독점 게시

`RemoteFiles::downloadNew()`는 다운로드를 작업 스레드의 `iiFileProvider::native::AtomicSave`에 기록하고 완성 시 `commit(false)`로 게시한다. 대상 이름이 전송 중 생성된 경우 게시에 실패하며 기존 파일과 그 내용을 보존한다. 신호·상태·취소의 비동기 경계는 기존과 같고 `download()`는 기존의 원자적 교체 동작을 유지한다. 이 추가 API는 iiSocietyHelper 0.12.1부터 제공한다.

`iiSocietyHelper.Sync.Controller.ExclusiveDownload`는 대상 파일의 동시 생성과 기존 `download()`의 교체 호환성을 검사한다. 제품과 같은 의존성의 macOS arm64 전체 빌드, iiSDKBuilder 라이브러리 빌드, 독점 다운로드·오프라인 Controller·전송·경로 제한·CTest 계약 검사는 통과했다. 넓은 회귀 중 `Sync.HostDrive`는 현재 컨테이너의 기본 모델 폴더를 예상하지 못하는 두 사례가 실패했고, `Sync.Controller`의 외부 파일 인덱싱 한 사례는 시간 초과되었다. 두 실패 묶음은 변경 전 Helper 라이브러리에서도 재현되었다. 실제 기기와 Windows·Linux 실행은 검증하지 않았다.

## 복제 저널과 요청 단위 복구

- `.society-sync/journal.sqlite`를 열 때 일반 파일인지 확인하고 식별자를 보관한다. 데이터베이스 페이지 매핑은 `mmap_size=0`으로 끈다. 복제 작업 잠금 안에서 SQLite가 `journal_mode=DELETE`로 전환하고, 연결에 `synchronous=EXTRA`를 적용한다. 이 설정은 복제 저널에 한정된다.
- 기존 WAL의 체크포인트와 보조 파일 정리는 SQLite에 맡긴다. 다른 읽기 연결 등으로 전환하지 못하면 `sync_journal_mode_unavailable`을 반환한다. 이전 연결을 종료한 뒤 다시 열어야 한다. 운영자가 WAL이나 SHM을 직접 지우면 미반영 데이터가 손실될 수 있다.
- 연결한 파일이 사라지거나 교체되었음을 확인하면 `sync_journal_unavailable_or_replaced`로 중단한다. 초기화에 실패한 연결은 SQL 객체가 정리된 뒤 해제한다. 일시적인 접근 실패를 빈 저널이나 새 복제본으로 해석하지 않는다.
- 호스트가 확인한 연속 파일 중 로컬 제출 상태·리비전·내용·실제 파일 상태가 일치하는 항목만 잠금 안에서 다시 검사한다. 한 번에 최대 32개를 같은 트랜잭션에서 확정한다. 중간에 쓰기가 실패하면 묶음 전체를 되돌린다. 도중에 편집된 파일과 별도 처리가 필요한 항목은 일반 경로를 따른다.
- 호스트에 데이터를 반영하기 전에는 작업 잠금을 획득한 뒤에도 상대의 권한을 확인한다. 취소 판단이 예외로 실패하면 취소로 처리한다. 외부 저장소 어댑터의 오류는 해당 요청의 실패로 반환한다.
- `Replica`, `Controller`, `Synchronizer`의 `callbackFailureCount()`는 각 객체가 가둔 콜백 실패를 집계한다. 진행·상태·완료 통지가 실패하더라도 기존 확정 결과를 유지한다. 요청 전송 중 예외가 발생하면 아직 응답을 받지 않은 같은 요청만 `sync_request_callback_failed`로 종료한다. 동기 응답을 보낸 뒤 발생한 예외가 다음 요청을 실패시키지 않는다.
- `Sync.JournalIsolation`, `Sync.CallbackIsolation`, `Sync.ProviderIsolation`, `Sync.Synchronizer`, `Sync.Controller`가 열기 실패·재시도와 권한 변경, 구독자 재진입, 트랜잭션 복구를 검사한다.

---
수정: Codex (GPT-6) · 2026-12-13 14:53 KST · 0.12.1 독점 원격 다운로드 계약과 회귀 검증 기록

## 작성·변경 기록

- 변경: Codex | 2026-12-13T14:53:04+09:00 | 0.12.1 독점 원격 다운로드 계약과 회귀 검증 기록

## 2026-12-13 Windows 수신 경계

Windows 수신은 같은 인증 채널과 크기·청크·체크섬·동시 세션 제한을 사용한다. 대상이 전송 도중 생성되면 새 파일을 게시하지 않고 기존 대상을 보존한다. 실패한 청크나 완료 요청 뒤 클라이언트는 남은 세션에 중단 요청을 보내 임시 파일 정리를 시도한다. 플랫폼 전용 회귀에는 실제 reparse 심벌릭 링크와 열린 상위 디렉터리의 교체 제한이 포함되며 링크 생성 권한이 없으면 해당 사례를 건너뛴다.

macOS arm64 빌드와 전송·경로 제한 자동 검사를 실행했다. 이 검사는 동일한 빌드의 iiFileProvider와 iiSharedCanvas 런타임 경로를 우선해야 하며, 지정하지 않으면 다른 설치본이 선택되어 심볼 오류가 발생할 수 있다. Windows 관련 세 소스의 MinGW 문법 검사는 macOS Qt 헤더와 Windows 헤더를 사용한 제한적 교차 검사이다. Windows용 Qt 링크, 실제 Windows 호스트 수신 및 전원 차단 내구성은 확인하지 않았다.

Windows DNS-SD는 발견된 서비스의 인터페이스를 유지해 Bonjour의 `DNSServiceGetAddrInfo`로 IPv4 주소를 조회한다. 8초 동안 도착하는 주소를 각각 전달하고 로컬 네트워크 주소만 후보로 삼는다. 이 후보는 인증된 연결을 뜻하지 않으며 기존 계정 증명과 TLS 지문 검사를 거친다. 이 DNS-SD 경로에는 `DNSServiceGetAddrInfo`를 제공하는 Bonjour SDK와 실행 중인 해당 런타임 서비스가 필요하다. 최신 데스크톱 소스는 별도의 [LAN 멀티캐스트 발견 경로](NearbySync.md#2026-12-14-데스크톱-lan-보조-발견)도 제공한다. [Apple DNS-SD 주소 조회 계약](https://developer.apple.com/documentation/dnssd/dnsservicegetaddrinfo%28_%3A_%3A_%3A_%3A_%3A_%3A_%3A%29?changes=l_5)은 조회 인터페이스를 명시할 수 있다.

`iiSocietyHelper.NetworkDiscovery`는 `IISOCIETYHELPER_DISCOVERY_NETWORK_TEST=1`을 설정했을 때만 시험용 식별자 두 개를 시스템 DNS-SD에 등록하고 같은 Mac의 비루프백 IPv4 발견을 확인한다. 기본 실행은 네트워크를 건드리지 않고 건너뛴다. macOS에서 이 시험과 전송·경로 제한 회귀가 통과했으며, Windows 코드는 macOS Qt 헤더와 Windows 헤더를 조합한 문법 검사만 수행했다. 실제 Windows DNS-SD 실행과 두 물리 기기의 연결은 확인하지 않았다.

---
수정: Codex (GPT-6) · 2026-12-13 16:21 KST · Windows 다중 청크 수신 계약과 검증 범위 기록
수정: Codex (GPT-6) · 2026-12-13 17:05 KST · 시험 리소스 위치와 SDK 런타임 경로 조건 정정
수정: Codex (GPT-6) · 2026-12-13 17:47 KST · Windows Bonjour 주소 조회와 선택적 네트워크 검증 기록

## 작성·변경 기록

- 변경: Codex | 2026-12-13T16:21:01+09:00 | Windows 수신, 실패 후 중단과 교차 문법 검사 한계 기록
- 변경: Codex | 2026-12-13T17:05:36+09:00 | 시험 리소스 위치와 SDK 런타임 경로 조건 정정
- 변경: Codex | 2026-12-13T17:47:06+09:00 | Windows Bonjour 주소 조회와 선택적 네트워크 검증 기록

## 2026-12-14 Windows 수신 시험의 독립 결과

Windows에서 `iiSocietyHelper.Sync.RemoteUpload.WindowsPinnedParent`는 업로드 중 상위 폴더의 이름 변경이 거부되고 중단 후 임시 파일이 지워지며 이름 변경이 다시 가능해지는지 검사한다. 이 검사는 심벌릭 링크 생성 권한을 요구하지 않는다. `iiSocietyHelper.Sync.RemoteUpload.WindowsReparse`는 실제 reparse 링크 경유를 거부하는지 별도로 검사하며 링크를 만들 수 없는 계정에서는 CTest에 건너뜀으로 표시한다. 두 검사는 Windows용 `BUILD_TESTING` 구성에서 다음과 같이 선택한다.

```sh
ctest --test-dir build --output-on-failure -R '^iiSocietyHelper\.Sync\.RemoteUpload\.Windows(PinnedParent|Reparse)$'
```

macOS arm64의 전체 빌드와 iiSDKBuilder 라이브러리 빌드가 통과했다. 전송·경로 제한·독점 다운로드와 시험 작업공간 검사 네 건이 통과했고 기본 네트워크 발견 검사는 건너뛰었다. 수정한 시험 소스는 Windows 대상 컴파일러와 macOS Qt 헤더를 조합한 문법 검사를 통과했다. 별도의 합성 CTest 실행으로 두 시험이 독립적으로 통과와 건너뜀을 표시하는 등록은 확인했으나, Windows 파일 시스템 동작을 실행한 검사는 아니다. 실제 Windows 호스트 수신과 두 물리 기기 전송은 여전히 미검증이다.

---
수정: Codex (GPT-6) · 2026-12-14 09:28 KST · Windows 상위 폴더 고정과 reparse 링크 시험의 독립 결과 기록

## 작성·변경 기록

- 변경: Codex | 2026-12-14T09:28:00+09:00 | 권한이 없는 Windows 계정에서도 상위 폴더 고정 검사를 실행하고 링크 검사의 건너뜀을 별도로 표시하도록 검증 범위 기록.

## 2026-12-14 수신 후 메타데이터 등록 실패

업로드의 바이트 검증과 게시가 성공한 뒤 메타데이터 등록이 실패할 수 있다. 이때 호스트는 게시된 파일을 보존하고 `ok: false`, `error: received_but_index_failed`와 수신 경로를 응답한다. 클라이언트는 전송 완료로 표시하지 않고 파일이 도착했으나 등록되지 않았음을 알리며 재시도 전에 목적지를 확인하도록 안내한다. 등록 충돌이나 그 원인이 자동으로 해결된다는 보장은 없다. 이 구분은 갱신된 호스트와 클라이언트에 적용된다.

격리된 시험 컨테이너에서 소유자를 확인할 수 없는 메타데이터 문서로 등록 실패를 유발하여, 수신 파일과 기존 문서가 모두 보존되고 송신자에게 해당 상태가 전달되는지 확인했다. macOS arm64 전체 빌드와 iiSDKBuilder 라이브러리 빌드가 성공했으며 원격 업로드, 소켓 전송 및 독점 다운로드 회귀 세 건이 통과했다. 실제 Windows 호스트 수신과 두 물리 기기 간 전송은 이 검사에 포함되지 않는다.

---
수정: Codex (GPT-6) · 2026-12-14 10:02 KST · 수신 후 등록 실패의 응답과 검증 범위 기록

## 작성·변경 기록

- 변경: Codex | 2026-12-14T10:02:21+09:00 | 게시된 수신 파일의 보존과 메타데이터 등록 실패 구분을 기록.

## 2026-12-14 LAN 발견과 회귀 결과

계정으로 서명된 기존 발견 레코드를 데스크톱 LAN 멀티캐스트에서도 교환한다.
상세 계약과 opt-in 네트워크 검사는 [근거리 동기화 문서](NearbySync.md)를 따른다.
macOS에서 iiSDKBuilder 전체 빌드와 관련 검사 10건이 통과했다. 별도 넓은
회귀의 `Sync.HostDrive` 두 사례와 `Sync.Controller`의 외부 파일 인덱싱
사례는 위에 기록한 기존 실패와 같았다. `Sync.Synchronizer`의 초기 다운로드
중단 사례는 전체 실행과 단독 실행에서 시간 초과되었고 진단 출력을 켠
단독 재실행에서는 통과했다. 이 사례의 간헐적 실패 원인은 확인되지 않았다.
Windows 빌드·실행, 실제 기기 간 전송과 Windows 호스트 수신은 미검증이다.

외부 파일 인덱싱 사례는 현재 의존성을 사용한 격리 단독 재실행에서도
시간 초과되었다. 이 시험은 이후 `rawKey`와 `sessionKey`도 요구한다. 반면
현재 iiSocietyContainer의 `reconcileFiles()`는 새 컨테이너에 레거시 객체
데이터베이스를 만들지 않으며 디렉터리 메타데이터 방식은 RAW·세션 이력을
제공하지 않는다. 따라서 그 시험의 이력 기대값과 현재 저장소 계약은 서로
다르며, 이 사실만으로 앞선 `ready` 대기 시간 초과의 원인을 확정할 수는 없다.

소스 추적에서 새 컨테이너의 `reconcileFiles()`는 레거시 데이터베이스가
없으면 파일 이력을 생성하지 않고 반환하며, 별도의 복제 색인 검사는
`fileTracking()`의 메타데이터 문서를 만들지 않는다. 호스트의 직접 목록과
읽기는 이 이력과 별도로 네이티브 파일시스템에서 처리한다. 현재 의존성을
명시한 macOS 격리 시험에서 색인 전 호스트 파일의 버전 고정 읽기와
iiSocietyContainer의 새 컨테이너 메타데이터 정책 검사가 각각 통과했다.
초기 재실행은 다른 버전의 `iiSharedCanvasCore`가 먼저 로드되어 테스트
시작 전 동적 링크에 실패했으며, 올바른 런타임 경로를 지정한 뒤 통과했다.
이는 기존 전체 회귀의 실패나 실제 기기 간 전송을 해결한 결과가 아니다.

---
수정: Codex (GPT-6) · 2026-12-14 12:09 KST · LAN 발견 경로와 기존 및 간헐적 회귀 결과 기록
수정: Codex (GPT-6) · 2026-12-14 12:27 KST · 파일 이력 시험과 현재 저장소 계약의 차이 기록
수정: Codex (GPT-6) · 2026-12-14 12:41 KST · 외부 파일 이력과 직접 읽기 경로의 관계 및 격리 검증 기록

## 작성·변경 기록

- 변경: Codex | 2026-12-14T12:09:00+09:00 | LAN 발견 계약을 연결하고 회귀의 통과·실패 범위를 구분.
- 변경: Codex | 2026-12-14T12:27:11+09:00 | 외부 파일 이력 시험의 재실패와 현행 메타데이터 계약을 비교.
- 변경: Codex | 2026-12-14T12:41:00+09:00 | 새 컨테이너의 이력 정책과 색인 전 직접 읽기 검증을 기록.


## 2026-12-14 중단된 수신 세션의 자동 정리

인증된 송신자의 업로드가 중간에 끊기거나 시작 응답을 받기 전에 취소되면 중단 요청이 호스트에 도착하지 않을 수 있다. 수신 핸들러는 다음 요청을 기다리지 않고 각 세션의 마지막 활동으로부터 120초가 지난 뒤 임시 파일과 운영체제 핸들을 해제한다. 세션이 없을 때는 대기하고, 활동이나 가장 가까운 만료 시각에 깨어나므로 주기적인 폴링은 하지 않는다. 동일 핸들러의 요청과 만료 정리는 잠금으로 직렬화하며 마지막 핸들러가 해제될 때 정리 작업도 종료된다. 진행 중인 다른 세션은 그 세션의 마지막 활동을 기준으로 별도로 유지된다.

`iiSocietyHelper.Sync.RemoteUpload.IdleExpiry`는 운영 환경과 같은 120초 제한을 사용한다. 중단된 세션의 임시 파일이 추가 요청 없이 제거되고 갱신된 다른 세션이 유지되는지 검사하며, Windows에서 실행할 때는 만료 후 해당 상위 폴더의 이름 변경이 다시 가능한지도 검사한다. macOS에서 수정 전 Helper로 이 검사가 실패하고 수정 후 통과했으며, 일반 원격 업로드 검사도 통과했다. Society의 격리 계정 시험에서는 Mac 내 별도 프로세스의 호스트 발견과 TLS 인증, 각각 700,123바이트인 양방향 전송이 통과했다. 후보 데몬 시험은 병행 빌드 중 준비 시간 제한을 초과한 뒤 빌드 완료 후 재실행에서 통과했다.

macOS 및 Windows 대상 Helper와 Society의 iiSDKBuilder 빌드가 성공했다. Windows 대상 Qt 헤더로 업로드 시험 소스의 문법 검사가 통과했고 Windows 실행 파일의 선택된 내부 PE 심볼과 ordinal 검사에서 누락이 없었으나, 이름이 같은 DLL 후보 세 종류와 동적 로딩·실행 검증은 남아 있다. Windows 파일 시스템에서 만료와 상위 폴더 해제, 두 물리 기기 사이의 전송, Windows 호스트 수신 및 보고된 Windows 로그인 크래시는 실행하여 확인하지 않았다.

별도의 `iiSocietyHelper.Sync.HostDrive` 회귀 두 사례는 수정 전과 후 모두 실패했다. 진단용 새 컨테이너에 기본 Models 폴더 23개가 생성되었지만 해당 사례들은 목록의 첫 항목과 전체 페이지 수를 빈 Models 폴더 기준으로 기대했다. 이 기록은 목록 검사 전체의 통과를 뜻하지 않으며 기존 데이터를 제거하거나 검사 기대값을 바꾸지 않았다.

---
수정: Codex (GPT-6) · 2026-12-14 20:19 KST · 중단된 수신 세션의 독립 만료와 플랫폼별 검증 범위 기록

## 작성·변경 기록

- 변경: Codex | 2026-12-14T20:19:42+09:00 | 방치된 업로드의 임시 파일·핸들 정리 계약과 시험 결과를 기록.

## 2026-12-16 원격 목록 재시도

`RemoteFiles::browse()`는 요청 송신자가 식별자를 반환하지 않으면 실패 상태를
알리고 대기 상태를 해제한다. 같은 호스트·경로에서 마지막으로 받은 커서로 다음
페이지를 요청했을 때 송신이 거절되거나 응답이 실패하면 이미 받은 항목과 커서를
보존하여 재시도할 수 있다. 성공 응답을 받으면 새 커서로 교체한다. 다른 호스트,
경로 또는 커서로 목록을 시작하면 이전 목록을 비워 서로 다른 결과를 섞지 않는다.
이 변경은 인증·전송 프로토콜이나 공개 파일의 저장 방식을 바꾸지 않는다.

`iiSocietyHelper.Sync.Controller.RemoteBrowse`는 즉시 거절, 응답 실패, 같은 커서의
재시도, 다른 호스트 전환과 상태·목록 변경 신호를 검사한다. macOS의 Helper 전체
증분 빌드와 이 선택 시험, 기존 오프라인·배타 다운로드·CTest 계약 시험은 통과했다.
전체 Controller 시험은 13개 사례 중 기존 외부 파일의 레거시 이력 준비 대기 한
사례가 실패했다. `Sync.HostDrive`는 8개 사례 중 두 사례가 기본 모델 디렉터리
23개를 포함한 현재 저장소 구성과 시험의 빈 디렉터리 가정 차이로 실패했다.
`Sync.RemoteUpload`와 HostDrive CTest 계약 시험은 통과했다. [Controller 시험 기록](../../build/remote-browse-controller-final-20261216.log)과 [인접 시험 기록](../../build/remote-browse-adjacent-final-20261216.log)을 구분한다.

이번 빌드의 선택된 iiSharedCanvas는 0.35.39이지만 기본 시험 실행에서는 설치된
0.35.43이 먼저 로드되어 심볼 해석에 실패했다. 위 시험은 빌드가 선택한
iiSharedCanvas와 iiFileProvider 라이브러리 경로를 `DYLD_LIBRARY_PATH`에 명시한
결과이다. 기본 로더 경로의 차이는 해결된 것으로 취급하지 않으며, 설치된 앱과
운영 서비스 또는 iPad에는 이 변경을 적용하지 않았다.

같은 날 `aClientSynchronizesBothDirectionsOverRealLocalTls`에 호스트가 외부에서
만든 Files 항목의 내용과 이후 수정된 내용을 클라이언트가 읽는 검사를 추가했다.
기존 클라이언트 파일의 생성·수정 내용에 대한 호스트 확인도 유지한다. Helper
전체 증분 빌드와 이 선택 사례는 통과했다. 시험은 합성 인증, 동일 Mac의 루프백
TLS, 임시 컨테이너와 전체 복제 정책을 사용하며 실제 계정·두 기기·메타데이터
우선 정책의 검증을 대신하지 않는다. 선택된 iiSharedCanvas와 iiFileProvider의
라이브러리 경로를 명시했으며 시험 자원은 정리했다. [빌드 기록](../../build/host-file-content-sync-build-20261216.log)과
[내용 동기화 회귀](../../build/host-file-content-sync-regression-20261216.log)를 보존한다.
이 성공은 위의 레거시 이력 대기 실패를 해결한 결과가 아니다.

### 원격 목록의 출처 전환과 유효하지 않은 응답

`RemoteFiles::browse()`는 현재 목록의 호스트·경로와 마지막 커서가 모두
일치할 때만 커서를 전송하고 결과를 이어 붙인다. 다른 호스트·경로 또는
다른 커서로 요청하면 이전 항목을 비우고 커서 없이 첫 페이지를 요청한다.
성공으로 표시된 응답이어도 `entries`가 배열이 아니거나 제공된 `nextCursor`가
문자열이 아니면 실패로 표시하고 마지막 유효 페이지와 커서를 보존한다.
`nextCursor`가 없는 응답은 종전처럼 마지막 페이지로 취급한다.

macOS의 기존 `build/`를 재사용한 iiSDKBuilder 전체 라이브러리 빌드와 원격 목록,
오프라인, 배타 다운로드, 원격 업로드 및 CTest 계약의 선택 검사 5건이 통과했다.
전체 `Sync.Controller` 13개 사례에서는 기존 외부 파일의 레거시 이력 대기 한 건이
다시 실패했다. 이 시험은 현재 새 파일의 디렉터리 메타데이터 계약과 다른 RAW·세션
이력을 요구한다. 사용자 파일이나 이력은 시험에 사용하지 않았다.
[Builder 기록](../../build/cursor-context-helper-builder-20261216.log),
[선택 회귀](../../build/cursor-context-helper-focused-20261216.log),
[전체 Controller 결과](../../build/cursor-context-helper-full-20261216.log)를 보존한다.

### iOS 개발 빌드의 최신 Helper 결합

2026-12-16에는 인벤토리 SQLite 연결 소유권을 수정한 iOS용
iiSocietyContainer를 지정하여 Helper를 iiSDKBuilder로 다시 빌드했다. 구성 로그에
`CMake Error:`는 없고 배포와 실행은 요청하지 않았다. 원격 목록을 담당하는
`RemoteFiles.o`의 정적 라이브러리 내부 해시는 같은 빌드의 객체 파일과 일치한다.
[Helper 빌드 보고서](../../build/iiSDKBuilder/ios-sync-integrated-20261216/report.json)와
[제품 정적 대조](../../../../Product/Society/build/ios-sync-integrated-static-evidence-20261216.json)를 보존한다.

이후 iOS Society 개발 빌드의 주 실행 파일 링크 명령에 위 Helper 라이브러리가
포함되고 `RemoteFiles::browse()` 심볼이 정의된 것을 확인했다. 이는 정적 링크
증거이며 실제 기기의 로그인, 목록 전환 또는 파일 동기화 실행을 뜻하지 않는다.
앞서 기록한 전체 Controller 한 사례와 HostDrive 두 사례의 실패도 이 빌드로
해결된 것은 아니다.

### 2026-12-16 직접 쓰기의 수신 상태와 Windows 게시

인증을 완료한 호출자에게 제공하는 단일 `write`도 파일의 게시가 끝난 뒤
메타데이터 등록에 실패하면 분할 업로드와 같은 `received_but_index_failed`와
보존된 상대 경로를 반환한다. 요청자는 재시도 전에 목적지를 확인해야 한다.
분할 업로드 클라이언트의 안내와 단일 쓰기 프로토콜 응답은 구분한다.

Windows의 단일 쓰기는 분할 업로드에서 사용하는 고정된 상위 경로와
교체하지 않는 게시 핸들을 사용한다. 게시 뒤 임시 이름 정리가 실패하더라도
게시 자체를 실패로 돌리지 않으며 기존 핸들 소멸 시 정리를 재시도한다.
재시도까지 실패하면 임시 이름이 남을 수 있다. 이 실패 분기는 소스의 계약으로
확인했으며 Windows 실기기에서 재현하지 않았다.

격리된 시험은 정상 쓰기와 빈 파일, 기존 파일 보존, 등록 실패 시 수신 파일·
기존 메타데이터·응답 경로를 확인한다. 등록 실패 검사는 이전 Helper에서 실패하고
수정된 Helper에서 통과했다. 최종 macOS Helper의 원격 업로드·오프라인·독점
다운로드·원격 목록·CTest 계약 검사 5건이 통과했고 동적 로더 추적으로 선택한
Helper의 실제 로드를 확인했다. Windows 시험 소스는 교차 컴파일 문법 검사를
통과했으나 Windows의 정리 실패와 링크 거부 검사는 실행하지 않았다. macOS·iOS·
Windows Helper의 iiSDKBuilder 빌드는 성공했다. Windows 빌드는 기존 Windows용
컨테이너 의존성을 사용했다. 앞서 기록한 전체 Controller 한 사례와 HostDrive
두 사례의 실패는 이 선택 시험의 통과로 해결된 것이 아니다.
[최종 시험](../../build/direct-publication-final-ctest-20261216.log),
[실제 로드 추적](../../build/direct-publication-loader-20261216.log),
[수정 전 회귀](../../build/write-receipt-red-20261216.log)와
[플랫폼·제품 대조](../../../../Product/Society/build/direct-publication-verification-20261216.json)를 보존한다.

### 2026-12-16 루프백 전체 복제 재확인

최종 macOS Helper를 실제로 로드한 격리 시험에서 합성 인증 범위와 요청 토큰
변경 거부 사례는 통과했다. 같은 Helper의 루프백 TLS 전체 복제 사례는 첫
스냅샷 완료 뒤 호스트 파일이 클라이언트에 도착하기를 30초 기다리다 실패했다.
진단 추적을 켠 별도 재실행에서는 두 컨트롤러를 여는 데 각각 4,680ms와
5,371ms가 걸렸고 5초의 준비 대기 제한을 넘어 전송 단계에 도달하지 못했다.
관찰 당시 다른 프로젝트의 병렬 자동 시험도 같은 작업 공간에서 실행 중이었다.
이 관찰은 두 번째 준비 시간 초과를 설명하지만 첫 번째 전송 시간 초과의 원인을
확정하지 않는다. 앞서 통과한 사례나 이전 실제 기기 결과로 두 실패를 덮지 않는다.
[권한·복제 결과](../../build/final-isolated-sync-security-evidence-20261216.json)와
[시간 초과 진단](../../build/final-isolated-sync-timeout-evidence-20261216.json)을 보존한다.
시험은 합성 권한과 임시 컨테이너만 사용했으며 실제 계정 서비스·기기·인터넷
중계를 실행하지 않았다.

현재 보존된 이전 빌드와 최종 빌드에서 Controller·Replica·Synchronizer와
Controller 시험의 객체 네 개는 바이트 단위로 같다. 그러나 이전 성공 로그에는
실제 동적 라이브러리 로드 경로가 없고 이전 시험 객체는 성공 로그보다 나중에
갱신되었다. 각 빌드의 Container 패키지 선택 경로도 다르다. 따라서 이 대조는
이전 성공 당시의 실행 입력이나 최근 시간 초과의 원인을 증명하지 않는다.
[보존된 빌드의 출처 대조](../../build/loopback-provenance-observation-20261216.json)를
보존한다.

앞서 관찰된 다른 프로젝트의 시험 프로세스가 종료된 뒤 08:27 KST에 같은
루프백 양방향 복제 사례를 한 번 더 실행하여 통과했다. 최종 Helper와 수정된
Container가 실제 로드되었고, 두 Replica 초기화는 각각 10ms였다. 시험 실행과
정리에 걸린 전체 시간은 약 3.8초이다. 앞선 두 실패의 원인과 간헐적 재발
가능성은 이 한 번의 성공으로 확정하거나 해소할 수 없다. 이번에도 합성 권한과
임시 컨테이너를 사용했으며 실제 계정 서비스·기기·인터넷 중계는 검증하지 않았다.
[시험 증거](../../build/final-isolated-sync-after-other-suite-20261216.json)와
[동적 로더 및 시험 기록](../../build/final-isolated-sync-after-other-suite-20261216.log)을 보존한다.

### 2026-12-17 원격 다운로드 응답의 정합성

원격 다운로드는 각 응답의 `data`가 문자열이고 `eof`가 불리언인지 먼저 확인한다.
Base64 디코딩 전 인코딩된 조각의 길이도 제한하며, 유효하지 않은 응답은 실패로
처리하고 기존 목적지 파일을 교체하지 않는다. 정상적인 빈 파일과 최대 크기
조각 뒤에 이어지는 데이터는 계속 수신할 수 있다. 이 제한은 이미 수신하여 파싱한
JSON 응답의 전체 메모리 사용량을 제한한다는 뜻은 아니다.

합성 응답을 사용하는 macOS 격리 시험에서 누락·잘못된 형식의 필드, 잘못된
Base64, 크기 초과, 기존 파일 보존과 정상 빈 파일·큰 파일을 확인했다. 새로운
다운로드 검사 1건과 기존 비동기 다운로드·독점 다운로드·목록·업로드·CTest
계약 검사 5건이 통과했다. 첫 다운로드 실행은 상속된 라이브러리 경로가 이전
파일 제공 모듈을 선택해 시험에 도달하기 전에 실패했다. 선택된 의존성을 명시한
재실행의 로더 추적과 시험 결과를 따로 보존한다.
[첫 실행](../../build/download-integrity-targeted-test-20261217.log),
[재실행](../../build/download-integrity-targeted-test-selected-20261217.log),
[관련 회귀](../../build/download-integrity-regression-tests-20261217.log)를 참고한다.

수정된 Helper의 macOS, iOS와 Windows iiSDKBuilder 빌드는 성공했다. iOS와
Windows는 교차 빌드이며 해당 기기의 실행 결과가 아니다. 기존 호스트와 기기,
계정 서비스 및 운영 중계는 이번 확인에서 변경하거나 재실행하지 않았다. 기존
전체 Controller와 저장 이력 회귀의 미해결 사례는 이 선택 시험으로 해결된 것이
아니다.
[macOS 빌드](../../build/iiSDKBuilder/download-integrity-macos-20261217/report.json),
[iOS 빌드](../../build/iiSDKBuilder/download-integrity-ios-20261217/report.json),
[Windows 빌드](../../build/iiSDKBuilder/download-integrity-windows-final-20261217/report.json)를 보존한다.

---
수정: Codex (GPT-6) · 2026-12-16 01:28 KST · 원격 목록 실패·재시도 계약과 회귀 범위를 기록

## 작성·변경 기록

- 변경: Codex | 2026-12-16T01:28:31+09:00 | 원격 목록 커서 보존과 호스트 전환 시 목록 격리 및 시험 결과를 기록한다.

---
수정: Codex (GPT-6) · 2026-12-16 02:50 KST · 호스트의 외부 파일 내용과 수정 동기화 회귀를 기록한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-16T02:50:41+09:00 | 전체 복제 시험의 양방향 파일 내용 확인과 검증 한계를 명시한다.

---
수정: Codex (GPT-6) · 2026-12-16 04:31 KST · 원격 목록 커서 출처와 잘못된 응답의 재시도 계약 및 회귀 결과를 기록한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-16T04:31:25+09:00 | 원격 목록 커서 출처와 잘못된 응답의 재시도 계약 및 회귀 결과를 기록한다.

---
수정: Codex (GPT-6) · 2026-12-16 06:18 KST · 최신 iOS Helper 빌드와 제품 링크의 정적 검증 범위 기록

## 작성·변경 기록

- 변경: Codex | 2026-12-16T06:18:00+09:00 | 수정된 컨테이너에 결합한 iOS Helper와 제품 링크 증거 및 미검증 범위를 기록한다.

---
수정: Codex (GPT-6) · 2026-12-16 07:46 KST · 직접 쓰기의 수신 상태와 Windows 게시 및 회귀 범위 기록

## 작성·변경 기록

- 변경: Codex | 2026-12-16T07:46:14+09:00 | 직접 쓰기의 수신 상태와 Windows 게시 및 회귀 범위 기록.

---
수정: Codex (GPT-6) · 2026-12-16 08:01 KST · 격리된 호스트 권한 검사와 루프백 복제 시간 초과의 범위 기록

## 작성·변경 기록

- 변경: Codex | 2026-12-16T08:01:18+09:00 | 격리된 호스트 권한 검사와 루프백 복제 시간 초과의 범위 기록.

---
수정: Codex (GPT-6) · 2026-12-16 08:07 KST · 루프백 재검증의 기존 빌드 출처와 증거 한계 기록

## 작성·변경 기록

- 변경: Codex | 2026-12-16T08:07:28+09:00 | 보존된 객체와 컨테이너 패키지 선택의 차이 및 이전 실행 입력의 불확실성을 기록한다.

---
수정: Codex (GPT-6) · 2026-12-16 08:28 KST · 다른 시험 종료 뒤 격리 양방향 복제 재검증과 이전 시간 초과의 한계 기록

## 작성·변경 기록

- 변경: Codex | 2026-12-16T08:28:07+09:00 | 다른 시험 종료 뒤 격리 양방향 복제 재검증과 이전 시간 초과의 한계 기록.

---
수정: Codex (GPT-6) · 2026-12-17 02:50 KST · 다운로드 응답 검증, 격리 시험과 플랫폼 빌드 범위를 기록한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-17T02:50:33+09:00 | 다운로드 응답 검증, 격리 시험과 플랫폼 빌드 범위를 기록한다.

---
수정: Codex (GPT-6) · 2026-12-17 05:02 KST · 인접 문서와 비공개 분류의 복제 범위 및 시험 한계를 구분한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-17T05:02:00+09:00 | 분류 문서의 색인 대상과 수신 기기에서의 미검증 범위를 구분한다.

### 긴 파일 이름과 생성 경로의 동기화 계약

수정 전 동기화 대상의 일반 경로 구성 요소는 UTF-8 기준 220바이트로 제한되었지만,
파일 공급자는 이 길이의 파일에 12바이트 `.iisacc.json` 분류 문서를 붙일 수
있었다. 그 결과 정상적으로 생성된 분류 문서가 스캐너 제한을 넘어 전체 동기화를
중단할 수 있었다. 별도 Files 업로드는 255바이트까지 허용하므로 한 경로의 서로
다른 제한도 존재했다.

수정한 계약은 각 플랫폼이 실제로 수용하는 이름을 전제로 동기화와 직접 호스트
조회에서 구성 요소를 UTF-8 255바이트까지 허용하는 것이다. 파일의 논리 경로는
기존 3,500 UTF-16 코드 단위 제한을 유지하며, 이 제한 안의 파일에 연결된
`.iisacc.json` 문서는 접미사 길이만큼 더 긴 경로를 허용한다. 기존 내부 제어
파일 차단, 파일 신원·해시 검증 및 충돌 보존은 완화하지 않는다. 이전 버전이
새로 허용한 이름을 받아들이지 못할 수 있으므로 버전이 섞인 기기는 별도로
검증해야 한다.

기존 Files 전용 업로드는 상대 경로를 최대 4,096 코드 단위로 허용해 왔지만,
동기화는 `files/`를 포함한 논리 경로에 3,500 코드 단위 제한을 적용한다.
업로드 시작과 Files의 직접 파일·디렉터리 생성은 이 논리 경로 제한을 넘는
요청을 파일을 만들기 전에 거부해야 한다. 클라이언트와 호스트가 같은 경계를
사용하며, 한도를 초과한 서버 요청에는 `invalid_path`를 반환한다. 기존 파일의
조회와 내용은 이 생성 제한으로 변경하지 않는다. 이들 경로 밖에서 만들어진 더 긴 경로의
동기화는 여전히 별도 제약이다.

이는 파일 공급자의 분류 등록 한도를 확대한다는 뜻이 아니다. 현재 공급자는
분류 대상 경로의 각 구성 요소를 220바이트로 제한하며, 그보다 긴 구성 요소의
분류 등록·편집에는 별도 지원이 필요하다. 기존 사용자 데이터와 이력은 변경하지
않았다. 구현의 시험 범위와 남은 제한은 아래에서 구분한다.

수정 전 격리 시험은 220바이트 파일의 분류 문서와 255바이트 일반 파일이
기존 스캔 제한에 걸리는 문제, 긴 호스트 이름을 클라이언트가 거부하는 문제,
Files 생성 경로가 동기화 상한을 넘더라도 사전 검증을 통과하는 문제를 각각
재현했다. 수정 후 `iiSocietyHelper.Sync.LongNames`의 다섯 사례는 ASCII와
다중 바이트 이름, 두 복제본의 원본·분류 문서와 로컬 결합, 255바이트 이름의
충돌 보존, 생성 요청 경계를 검증했다. 최종 소스의 긴 이름, 호스트 드라이브,
업로드와 클라이언트 경계를 선택한 macOS CTest는 4건 모두 통과했다.
[수정 전 생성 경계 시험](../../build/long-path-red-uploadValidationSharesReplicaPathBound-20261218.log),
[최종 선택 회귀](../../build/long-path-final-helper-targeted-20261218.log)와
[다섯 사례의 상세 결과](../../build/long-path-final-helper-lasttest-20261218.log)를 보존한다.

기존 직접 목록 회귀는 최초 선택 실행에서 LAN 한 건이 실패했고, 후속 선택
실행에서는 LAN과 중계가 모두 `listFault`가 소모되지 않아 실패했다. 원본 시험의
재실행과 계측을 추가한 별도 시험에서는 통과했으나 실패 당시의 응답을 포착하지
못했으므로 원인은 미확정이다. 두 실패 기록을 성공 결과로 대체하지 않는다.
새 긴 이름 직결 시험은 직접 목록에 분류 문서가 표시된다고 잘못 가정해 중계
사례가 실패했다. 직접 파일 서비스는 분류 문서를 숨기는 기존 계약이므로,
목록의 비표시와 원본의 분류 정보 조회를 확인하는 시험 정정은 사용자 승인
대기 중이다. 같은 기대를 사용하는 LAN 사례를 통과한 것으로 계산하지 않는다.

분류 등록에 실패한 Files 업로드는 게시된 원본을 보존하고
`received_but_index_failed`를 반환할 수 있다. Files 전용 업로드의 8 GiB 상한도
유지된다. 서로 다른 버전 간 긴 경로 호환성은 검증하지 않았다. 일반 주소의
시멘틱 관계와 ObjectStore 이력은 이 파일 복제에 포함되지 않으며, 이번 변경을
컨테이너 전체의 이력 동기화로 해석하지 않는다.

최종 헬퍼의 macOS·iOS·Windows iiSDKBuilder 빌드와 macOS·iOS 제품 격리
빌드가 성공했다. Windows는 크로스 빌드이며 실제 Windows 실행은 검증하지
않았다. 이전 iPad Test 8의 실기기 결과는 이 후속 코드의 실행 결과가 아니다.
운영 배포 보류를 유지했고 사용자 앱과 실제 컨테이너를 변경하지 않았다.

---
수정: Codex (GPT-6) · 2026-12-18 03:20 KST · 긴 이름과 분류 문서의 동기화 계약을 구현 전 명시한다.
수정: Codex (GPT-6) · 2026-12-18 03:54 KST · Files 생성 요청의 동기화 경로 경계를 명시한다.
수정: Codex (GPT-6) · 2026-12-18 04:05 KST · 구현된 경로·이름 제한에 맞춰 기존 설명을 갱신한다.
수정: Codex (GPT-6) · 2026-12-18 04:55 KST · 긴 이름·경로 회귀와 미해결 직접 목록 시험의 범위를 기록한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-18T03:20:49+09:00 | 구성 요소 길이, 분류 문서 접미사와 미구현 분류 한도를 구분한다.
- 변경: Codex | 2026-12-18T03:54:00+09:00 | 업로드와 직접 생성에서 논리 경로 상한을 지키고 기존 조회를 보존하는 계약을 추가한다.
- 변경: Codex | 2026-12-18T04:05:00+09:00 | 동기화 구성 요소와 Files 업로드의 현재 제한을 기존 설명에 반영한다.
- 변경: Codex | 2026-12-18T04:55:11+09:00 | 플랫폼 빌드, 경계 시험, 실패 기록과 남은 분류·시멘틱 제한을 구분한다.

## 2026-12-18 대기 중인 기기 요청과 권한 제거

`Controller::setPeers`가 특정 기기를 인증된 기기 목록에서 제거하면 그 기기가
이전에 제출했지만 아직 작업자 실행을 시작하지 않았거나 잠금 때문에 재시도하는
요청은 다음 실행 시 `sync_peer_not_authorized`로 끝난다. 같은 기기가 다시
인증되어 목록에 추가되더라도 이전 대기 요청은 되살아나지 않는다. 다른 기기의
요청과 이미 완료된 요청의 기존 결과 캐시는 유지한다. 재연결한 기기는 새로운
요청 식별자로 작업을 다시 요청할 수 있다.

이 경계는 호출자가 제공하는 인증된 기기 목록을 기준으로 한다. 한 전송 경로가
끊겨도 다른 경로의 인증으로 기기가 목록에 남아 있다면 권한 제거로 취급하지
않는다. 이미 작업자 실행을 시작한 요청은 완료될 수 있으며, 이 변경은 진행 중인
파일 작업의 즉시 중단이나 되돌리기를 보장하지 않는다. 계정·컨테이너 교체에
대한 기존 세대 취소와 요청 토큰의 일치·캐시 정책도 그대로 적용된다.

격리된 컨테이너에서 잠금으로 두 기기의 파일 생성 요청을 대기시킨 뒤 한 기기를
제거하고 재연결했다. [수정 전 검사](../../build/peer-revocation-red-ctest-20261218.log)는
해당 기기의 이전 요청이 실행되어 실패했다. 수정 후에는 이전 요청을 거부하고,
다른 기기의 요청과 재연결 후의 새 요청은 정상 완료했으며 완료된 토큰의 결과는
재사용했다. [macOS 선택 회귀](../../build/peer-revocation-regression-macos-20261218.log)는
컨트롤러 전체, 호스트 목록, 분류 충돌·복구, 합성 LAN·중계 사례를 포함해 9건
모두 통과했다. 실제 계정의 기기 권한 제거, 운영 서비스와 실기기 동작은 이
시험 범위에 포함되지 않는다.

이후 최종 macOS 산출물의 관련 검사 4건 중 권한 제거와 컨트롤러 전체는
통과했지만 기존 직접 목록의 LAN·중계 두 사례는 `drive_directory_changed`로
실패했다. 해당 실패와 진단 보강 후 재실행은 [클라이언트 기록](../Client.md#2026-12-18-직접-목록-실패-진단)에
구분한다. 이 재실행의 성공은 최초 실패의 원인을 확정하거나 없애지 않는다.

---
수정: Codex (GPT-6) · 2026-12-18 13:51 KST · 대기 요청의 기기별 권한 제거와 회귀 검증을 기록한다.
수정: Codex (GPT-6) · 2026-12-18 13:55 KST · 최종 목록 회귀의 실패와 후속 진단을 구분한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-18T13:51:05+09:00 | 권한 제거·재연결 시 대기 요청, 이미 시작된 작업과 다른 기기의 경계를 구분한다.
- 변경: Codex | 2026-12-18T13:55:36+09:00 | 최종 산출물의 목록 회귀 실패와 미확정 원인을 남긴다.

## 2026-12-18 동기화 상태의 요청 출처

호스트의 수신 진행 상태는 기기뿐 아니라 해당 인증 기간과 스냅샷의 기술 정보에
연결한다. 같은 기기가 재연결한 뒤 새 스냅샷을 시작하거나 다른 스냅샷으로
넘어간 경우, 이전 요청이 늦게 끝나도 새 작업을 완료 또는 실패로 표시하지
않는다. 같은 기기의 별도 파일 요청 실패도 진행 중인 스냅샷의 실패로 바꾸지
않는다. 해당 스냅샷에 속하는 요청만 그 진행 기한을 갱신한다. 요청의 결과
자체와 기존 중복 토큰 검증은 유지한다.

새 합성 검사는 권한을 제거한 요청의 결과가 재연결 후의 스냅샷에 영향을 주는
문제, 별도 파일 요청의 실패가 스냅샷을 끝내는 문제, 이전 스냅샷의 늦은 완료
결과가 새 스냅샷을 끝내는 문제를 각각 수정 전 재현했다. 수정 후 [선택 검사](../../build/snapshot-status-focused-macos-ctest-20261218.log)에서
새 권한·상태 사례 4개와 기존 스냅샷 사례 10개가 모두 통과했다. 추가 시험의
첫 실행은 호스트 준비와 잠금 확보 단계에서 실패하여 상태 동작의 근거로 쓰지
않았고, [준비 후 수정 전 재현](../../build/snapshot-status-red-ready-ctest-20261218.log)은
각각 상태 검증에 도달해 실패했다. 새 시험의 준비 단계 대기 시간을 명시적으로
확보했으며 상태 검증의 기대값을 변경하지 않았다.

[추가 macOS 회귀](../../build/snapshot-status-regression-macos-20261218.log)는
10건 중 9건이 통과했다. 분류 편집의 호스트 복구 사례는
`classification_proposal_unavailable`로 한 번 실패했고, 앞선 선택 회귀와
[단독 재실행](../../build/snapshot-status-classification-retry-20261218.log)에서는
통과했다. 실패 당시 발생한 예외의 원인은 확인하지 못했다. 이 결과는 분류 복구의
간헐적 실패가 해결되었거나 전체 회귀가 통과했다는 뜻이 아니다.

최종 macOS 산출물의 [권한·상태 및 CTest 계약 선택 검사](../../build/snapshot-status-final-targeted-macos-ctest-20261218.log)는
4건 모두 통과했다. 같은 Helper 구현의 [iOS](../../build/iiSDKBuilder/peer-revocation-ios-20261218/report.json)와
[Windows](../../build/iiSDKBuilder/peer-revocation-windows-20261218/report.json) 라이브러리
빌드도 성공했다. Windows는 교차 빌드이고 iOS·Windows에서 새 사례를 실행한 것은
아니다. 운영 배포와 실제 기기 업데이트는 수행하지 않았다.

---
수정: Codex (GPT-6) · 2026-12-18 14:15 KST · 인증 기간과 스냅샷별 상태 구분 및 회귀 결과를 기록한다.
수정: Codex (GPT-6) · 2026-12-18 14:20 KST · 최종 선택 검사와 플랫폼별 빌드 범위를 기록한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-18T14:15:12+09:00 | 이전 요청·별도 파일 요청이 현재 스냅샷 상태를 바꾸지 않는 범위와 실패 기록을 추가한다.
- 변경: Codex | 2026-12-18T14:20:55+09:00 | 최종 macOS 검사와 iOS·Windows 빌드 결과를 실기기 검증과 구분한다.


---
수정: Codex (GPT-6) · 2026-12-18 18:42 KST · 현재 플랫폼별 일반 파일 복구 경로를 바로잡는다.

## 작성·변경 기록

- 변경: Codex | 2026-12-18T18:42:00+09:00 | POSIX의 확보·검증 절차와 Windows에 남은 경합을 구분한다.


---
수정: Codex (GPT-6) · 2026-12-18 19:14 KST · Windows 삭제에서 복구 링크의 파일 선택 기준을 갱신한다.
수정: Codex (GPT-6) · 2026-12-26 00:36 KST · 복제 저널의 안전한 전환, 변경 확인 트랜잭션, 요청·통지 실패 계약을 기록한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-18T19:14:19+09:00 | 열린 파일 기준의 삭제 보완과 교체 경합·Windows 미실행을 구분한다.
- 변경: Codex | 2026-12-26T00:36:40+09:00 | 복제 저널의 안전한 전환, 변경 확인 트랜잭션, 요청·통지 실패 계약을 기록한다.
