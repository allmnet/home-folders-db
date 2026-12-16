# -*- coding: utf-8 -*-
"""known_mappings.py -> known_mappings.json (GitHub raw로 AI가 바로 읽는 지식 베이스).

사용법: python export_mappings.py
로컬 전용 매핑(known_mappings_local.py)은 공개 JSON에 포함하지 않는다.
"""
import json
from pathlib import Path

from known_mappings import KNOWN_MAPPINGS

HERE = Path(__file__).resolve().parent
OUT = HERE / "known_mappings.json"


def to_rows(mappings):
    return [
        {
            "pattern": pattern,
            "program_name": program,
            "publisher": publisher,
            "folder_kind": kind,
            "cleanup_action": action,
            "note_kr": note,
        }
        for pattern, program, publisher, kind, action, note in mappings
    ]


def main():
    rows = to_rows(KNOWN_MAPPINGS)
    OUT.write_text(json.dumps(rows, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(f"wrote {len(rows)} mappings -> {OUT}")

    # 로컬 전용 매핑도 JSON으로 (이 파일은 .gitignore 대상)
    local_py = HERE / "known_mappings_local.py"
    if local_py.exists():
        from known_mappings_local import LOCAL_KNOWN_MAPPINGS
        local_out = HERE / "known_mappings_local.json"
        local_rows = to_rows(LOCAL_KNOWN_MAPPINGS)
        local_out.write_text(json.dumps(local_rows, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        print(f"wrote {len(local_rows)} local mappings -> {local_out}")


if __name__ == "__main__":
    main()
