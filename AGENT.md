# iiSocietyHelper 에이전트 진입점

프로젝트의 작업 규칙은 [AGENTS.md](AGENTS.md)를 따른다. 동기화의 계정·호스트·컨테이너 권한과 사용자 데이터 보존을 확인한 뒤 변경한다.

원격 파일 전송과 독점 저장 계약은 [동기화 문서](docs/Sync/README.md)를 참조한다. 사람용 문서와 [에이전트 색인](docs/agent-index.json)은 함께 유지한다. Workspace 루트에서 다음 명령으로 등록된 진입 문서를 동기화하고 검사한다.

```sh
python3 -B Docs/SyncAgentDocuments.py SDK/iiSocietyHelper
python3 -B Docs/SyncAgentDocuments.py --check SDK/iiSocietyHelper
```

---
작성: Codex (GPT-6) · 2026-12-13 14:55 KST

## 작성·변경 기록

- 작성: Codex | 2026-12-13T14:55:16+09:00 | 누락된 에이전트 진입점을 복구하고 기존 프로젝트 규칙과 동기화 문서에 연결
