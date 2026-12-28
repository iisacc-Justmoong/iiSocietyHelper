# iisacc 제품군의 공통 컨테이너 접근

`FileSystem::openForApplication("com.iisacc.dreamscapes")`는 기존 Society 선택을
재사용하고, 선택이 없으면 iiSocietyContainer가 결정한 제품군 공통 논리 디스크를 연다.
Windows·Linux는 앱 이름에 의존하지 않는 사용자 공유 데이터 위치를 사용한다.
데스크톱의 `IISACC_SHARED_STORAGE_ROOT`는 모든 제품에 같은 공통 루트를 지정하는
배포 설정이다. Apple은 실제 App Group, Android는 동일 서명을 검증하는 Provider로
같은 `.societycontainer` 계약에 접근한다. Android 클라이언트에는 현재 Society의
Provider 패키지 설치가 필요하다. 공유 권한이나 위치가 잘못되면 앱 전용 Documents·Cache로
원본을 대체하지 않는다. 문서 보기 객체는 기존 `Initialization::Deferred`를
유지하고 실제 저장소 소유자만 부트스트랩한다.

관찰 전용 `Helper`는 `Helper(FileSystem::Initialization::Deferred)`로 생성하여
별도의 파일 목록을 미리 열지 않을 수 있다. 이 경우 Helper의 존재 알림은 기존대로
사용할 수 있으며, 내장 FileSystem은 명시적으로 열기 전까지 선택되지 않는다.
기본 `Helper(QObject *)` 생성자는 이전처럼 저장소를 즉시 발견한다. 이 옵션은
Helper의 `start()` 또는 `stop()`이 비동기라는 뜻은 아니다.

이벤트 루프를 가진 호스트는 `startAsync()`와 `stopAsync()`를 선택할 수 있다.
시작은 경로 확인, presence 게시와 시작 기록을 워커에서 수행하고 `startFinished`로
결과를 전달한다. 종료는 새 관찰을 멈춘 뒤 기존 presence 작업과 자동 기록을
워커에서 마무리하고 `stopFinished`로 완료를 알린다. 시작 중 종료도 취소·정리를
기다린 뒤 완료된다. 동기 `start()`·`stop()`과 `sendData()` 계약은 유지한다.
비동기 경로는 주기적 관찰을 사용하므로 운영체제 파일 감시가 없는 경우와 동일한
heartbeat 간격의 지연이 있을 수 있다. 최종 프로세스 종료 전에 `stopFinished`를
기다려야 하며, 이벤트 루프 자체를 그 동안 막아서는 안 된다.

Society가 실행되지 않아도 모델 파일과 생성 이미지를 같은 FileSystem·Alias·
관리 원본 API로 읽고 쓸 수 있다. 이후 Society는 공유 등록을 인수하여 동일한
경로·식별자와 기존에 보관된 관리 이력을 사용한다. 새 디렉터리 메타데이터 등록은
레거시 파일 저널이나 RAW 이력을 새로 만들지 않는다. iOS의 원본은 App Group 안에 유지되며 File
Provider의 시스템 복제 경로 또는 각 앱의 Documents를 원본으로 삼지 않는다.

전송처럼 저장소 선택을 오래 유지하는 작업은 시작 시 고정한 경로와 컨테이너
식별자를 `FileSystem::matchesStorage()`로 함께 검증한다. 호출할 때마다 드라이브가
여전히 유효한지 확인하므로, 같은 경로의 컨테이너가 교체되거나 Android 공유
제공자가 끊긴 경우 기존 작업을 계속하지 않는다. 경로·식별자 조회마다 같은
드라이브를 다시 검사하지 않아도 되지만, 이것은 영구 캐시나 판본 검증의 대체가
아니다. 내용의 판본과 무결성은 기존 전송 계약에서 별도로 검증한다.

논리 디스크가 처음 인증된 호스트의 미러로 전환될 때 기존 앱 파일을 공개 섹션에
보존한다. 초기 호스트 상태 적용 후 이 파일을 일반 변경 제안으로 제출한다.
충돌과 실제 바이트 검증은 기존 Replica·Synchronizer가 처리한다. 독립 패키지에
대한 기존 보관·복구 동작은 유지한다. 호스트 논리 UUID가 바뀌어도 기기 내
저장소 ID로 연결한 관리 이력은 유지한다.

Monitoring도 명시적인 논리 디스크 선언과 정상 드라이브 manifest를 확인하여
같은 소스를 감시한다. 감시 데몬이나 Society 프로세스의 실행 여부가 로컬 파일
입출력 성공 조건은 아니다.

`tests/application_storage.cpp`는 로컬 모델·생성 이미지 저장과 Society 인수,
서로 다른 제품의 같은 저장소 재사용, 잘못된 공유 루트의 대체 저장소 생성 거부,
실제 LAN TLS를 사용한 모델 수신과
기존 생성 결과의 호스트 이전을 검증한다.

동기화 완료 신호는 해당 스냅샷 라운드의 완료를 나타낸다. 최초 호스트 상태 적용
후 발견한 앱 원본은 후속 제안 라운드에서 제출될 수 있다. 회귀 테스트는 각 파일의
수신과 충돌 사본 생성, 바이트 일치까지 기다리며 저장 장치 부하를 제품의 동기화
지연 제한으로 해석하지 않는다.

## 컨테이너 계층과 병렬 읽기

`Helper::fileSystem()->containerTree()`는 마지막으로 공개한 `ContainerTree` 값을
반환한다. 소유 스레드에서 복사한 값은 이후 동기화나 원본 객체의 소멸과 무관하게
읽을 수 있다. 이 조회는 디스크에 접근하지 않는다. `preparedStorage()`도 같은
값을 보관하며, `adoptStorage()`는 드라이브 신원을 확인하고 재탐색 없이 공개한다.

- `containerId`와 `rootPath`는 선택된 컨테이너의 식별자와 루트이다. 선택 전이나 읽기 실패 시에는 식별자와 섹션 맵이 비어 있다.
- `sections`는 `allStoreSections()`가 선언한 9개 섹션의 논리 키를 사용한다. 각 `ContainerNode`의 `name`은 표시 이름이고 `children`은 바로 아래 항목을 이름으로 찾는 맵이다.
- 폴더는 빈 폴더도 보관하며 `alias`가 비어 있다. 파일은 `alias`에 논리 키, 크기, 시각, 버전과 접근 주소 등 해당 저장소가 제공하는 메타데이터를 담는다. 본문은 읽어 보관하지 않는다.
- 복제본의 카탈로그는 한 번 읽어 섹션별로 나눈다. 같은 경로의 로컬 항목이 우선한다. 로컬 파일 아래에 하위 노드를 붙이지 않는다. 원격 전용 파일과 폴더는 `available == false`로 표시하고 디스크에는 생성하지 않는다.
- 네이티브 읽기는 호출 스레드를 포함해 최대 4개 스레드가 섹션을 나눠 맡는다. 스레드마다 독립된 결과를 만들며 모든 읽기가 끝난 뒤 드라이브 식별자와 준비 상태를 다시 검사한다. 스레드를 추가할 수 없으면 확보한 스레드로 마친다.
- 동기 읽기는 `open()`과 `synchronize()`에서 완료된다. `requestSynchronization()`은 백그라운드에서 읽고 이전 선택의 응답을 폐기한다. 디렉터리만 달라져도 `containerTreeChanged`가 발생한다. 저장소 변경 중 읽은 내용은 디스크 트랜잭션을 보장하지 않는다.
- 기존 `container()->aliases()`는 Files, Published, Generation History의 파일을 합쳐 최대 25,000개까지 제공한다. 로컬 Generation History는 최상위 파일만 이 목록에 넣는다. 하위 폴더는 트리에서 조회할 수 있다.
- 각 섹션은 파일과 폴더를 각각 최대 25,000개 보관한다. 폴더 깊이 한도는 네이티브 128단계, Android 공유 제공자 64단계이다. 한도 초과, 읽을 수 없는 디렉터리나 카탈로그 검증 오류로 `truncated`가 참이면 누락된 경로를 삭제로 판단하지 않는다. 숨김 항목, 제어 파일, 리디렉션과 허용되지 않는 경로는 읽기 대상에서 제외한다.
- Android 공유 제공자는 요청 문맥과 `content:` 주소를 보존하며 순차 조회한다. 네이티브 파일 경로로 해석하지 않는다.

선택을 바꾸지 않고 준비된 네이티브 드라이브를 한 번 읽으려면
`inspectContainerTree(path, &error)`를 호출한다. CLI는
`ii-society-helper --container-tree <path>`로 같은 구조를 JSON으로 출력한다.
Python의 `container_tree.read_container_tree(executable, path)`는 이 결과를
사전으로 반환하며 드라이브를 읽지 못하면 `OSError`를 발생시킨다.

`iiSocietyHelper.filesystem.tree`는 두 읽기 작업의 동시 진입, 계층 보존,
폴더만 바뀐 경우의 알림과 Python·CLI 조회를 확인한다. `iiSocietyHelper.filesystem`은
비동기 선택 전환, 카탈로그 병합과 저장소 인계도 검사한다.

## 기존 회귀 기록

2026-12-16 `application_storage` 전체 실행에서는 생성 이미지 발행 뒤 파일 저널이
비어 있어 4개 사례 중 1개가 실패했다. 저장된 이미지가 저널에 반드시 나타나야
한다는 해당 회귀 기대와 현재 메타데이터 저장 계약은 아직 정합되지 않았다.
[시험 로그](../build/consistency-storage-controller-tests-20261216.log)는 별도의
`Sync.Controller` 실패도 포함한다. 이 기록을 전체 회귀 통과로 해석하지 않는다.

---
수정: Codex (GPT-6) · 2026-12-16 00:24 KST · 기존 관리 이력과 새 파일 저널의 차이 및 회귀 실패를 명확히 한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-16T00:24:50+09:00 | 공통 저장소 인수의 이력 범위와 현재 시험 실패를 기록한다.

---
수정: Codex (GPT-6) · 2026-12-28 07:59 KST · 컨테이너 섹션 병렬 읽기와 계층 스냅샷 조회 계약을 추가한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-28T07:59:45+09:00 | 컨테이너 섹션 병렬 읽기와 계층 스냅샷 조회 계약을 추가한다.

## 네이티브 앱의 컨테이너 참조

- C++23 앱은 `find_package(iiSocietyHelperMemory CONFIG REQUIRED)`와 `iiSocietyHelper::ContainerMemory`를 사용한다. `<iiSocietyHelper/ContainerMemory.h>`만으로 Qt 없이 사용할 수 있다.
- `iiSocietyHelper::native::ContainerMemory<Row>`는 저장소 연결별로 메모리에 생성한다. `snapshot()`이 돌려주는 읽기 전용 참조는 갱신 전의 트리도 유지한다. 마지막 참조가 해제되면 해당 데이터가 해제된다. 프로세스 간 주소를 공유하거나 별도 색인 파일을 만들지 않는다.
- 루트의 `containerId`와 `rootPath`가 선택을 식별한다. `sections`의 키는 섹션 ID이다. 섹션 안의 `directories`는 상대 디렉터리 경로를 해당 폴더에서 읽은 행에 대응시킨다. 빈 경로는 섹션 루트이고, 빈 행 목록은 조회한 빈 폴더이다. 키가 없는 폴더는 조회하지 않은 상태이다.
- 공급자는 작업 전에 `begin()`으로 순서를 예약하고, 읽기와 검증을 마친 뒤 `publish()`로 해당 섹션을 교체한다. 다른 섹션의 기존 참조는 유지한다. 드라이브가 변경되면 이전 섹션을 합치지 않는다. `clear()`는 진행 중인 요청도 무효화한다.
- 인증된 데몬과 로컬 공급자는 각자의 접근 검사를 담당한다. `readLocalSection()`은 검증한 로컬 루트에서 한 폴더 또는 하위 트리의 메타데이터를 읽는다. 심볼릭 링크를 따라가지 않으며 읽기 실패나 한도 초과 시 부분 목록을 반환하지 않는다.
- `FileSystem::containerTree()`의 병렬 섹션 스캔과 네이티브 앱의 요청별 조회는 공통 루트 형식 `BasicContainerTree`를 쓴다. 네이티브 트리의 범위는 공급자가 읽은 섹션과 페이지에 한정된다. 원본 파일의 바이트와 열기 권한은 스냅샷에 저장하지 않는다.

---
수정: Codex (GPT-6) · 2026-12-28 10:56 KST · 네이티브 컨테이너 객체의 소유권과 조회 범위를 명시한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-28T10:56:30+09:00 | 네이티브 컨테이너 객체의 소유권과 조회 범위를 명시한다.
