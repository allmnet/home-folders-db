# -*- coding: utf-8 -*-
"""DB -> Tistory 발행용 마크다운 생성.

산출물:
  tistory_posts/index.md            전체 지도 글 1개 (mode=index)
  tistory_posts/folders/<slug>.md   폴더별 글 (mode=folder, 용량 상위 + 미연결 폴더)
  tistory_posts/manifest.json       발행 페이로드 목록 (title/slogan/tags/content_file/visibility)

실제 발행은 OpenCode의 tistory MCP 도구(tistory_publish_post)로 한다:
  - blog_url: --blog 인수 (기본값 example.tistory.com — 본인 블로그 주소로 교체)
  - visibility 기본값: private (로컬 경로·설치목록이 섞이므로 공개는 명시 요청 시에만)
  - 레이트 리밋: 60초 간격, 하루 20건 -> 폴더별 글은 나눠서 발행
  - 발행 후 이 스크립트 대신 DB의 tistory_posts 테이블에 post_id를 기록할 것
    (publish_via_tistory_mcp 절차는 README.md 참고)

사용법:
  python tistory_export.py [--blog YOUR_BLOG.tistory.com] [--folder-limit 30] [--min-mb 100]
"""
import argparse
import json
import re
import sqlite3
from pathlib import Path

import db_query as dq

HERE = Path(__file__).resolve().parent
OUT = HERE / "tistory_posts"


def slugify(text):
    s = re.sub(r"[^0-9a-zA-Z가-힣]+", "-", text.strip()).strip("-").lower()
    return s[:60] or "folder"


def md_table(headers, rows):
    out = ["| " + " | ".join(headers) + " |", "|" + "|".join("---" for _ in headers) + "|"]
    for r in rows:
        out.append("| " + " | ".join(str(c).replace("|", "\\|") for c in r) + " |")
    return "\n".join(out)


def build_index(conn, blog):
    st = dq.stats(conn)
    largest = dq.largest_folders(conn, 30)
    unknown = dq.unknown_folders(conn, 30, min_size_mb=50)
    stale = dq.stale_candidates(conn, 20)
    root_rows = [[r["root_type"], r["folders"], dq.human_size(r["size_bytes"])] for r in st["by_root"]]

    body = f"""# 내 PC Home / AppData 폴더 지도 — 이 폴더는 어느 프로그램이 만들었나?

> 이 글은 로컬 DB(`home_folders.db`)에서 자동 생성된 인덱스다. 폴더 하나하나가 어느
> 설치 프로그램과 연결되는지 **근거(레지스트리 설치경로 / exe 버전정보 / 실행 중 프로세스 /
> 큐레이션 매핑)** 와 함께 기록돼 있다. 로컬 폴더 정리 프로그램이 이 DB를 조회해
> "지워도 되는 폴더인가"를 판단하는 데 쓴다.

## DB 현황

- 폴더 {st['folders']}개 (총 {st['total_size_human']}), 프로그램 {st['programs']}개, 연결 {st['links']}건
- 프로그램 연결이 약한 폴더 {st['unknown_folders']}개, 오래된 정리 후보 {st['stale_candidates']}개

{md_table(['루트', '폴더 수', '용량'], root_rows)}

## 용량 상위 폴더

{md_table(['폴더', '프로그램(신뢰도)', '용량', '최종수정'], [[f"`{f['name']}`", f"{f['best_program'] or '-'} ({f['best_confidence'] or 0})", f['size_human'], (f['newest_mtime'] or '')[:10]] for f in largest])}

## 프로그램 연결이 약한 폴더 (정체 확인 필요)

{md_table(['폴더', '경로', '용량', '권고'], [[f"`{f['name']}`", f"`{f['path']}`", f['size_human'], f['cleanup_action']] for f in unknown])}

## 오래된 정리 후보 (180일+ 미수정, 50MB+, 미연결)

{md_table(['폴더', '용량', '최종수정'], [[f"`{f['path']}`", f['size_human'], (f['newest_mtime'] or '')[:10]] for f in stale])}

## 이 DB를 쓰는 법

- 로컬 MCP 서버(`mcp_server.py`)를 AI 클라이언트에 붙이면 `lookup_folder`, `unknown_folders`,
  `program_folders` 등으로 질의할 수 있다.
- CLI: `python query.py lookup Chrome` / `python query.py unknown --min-mb 50`
- 폴더별 상세 글은 이 블로그의 비공개 글로 차례로 발행된다 (로컬 경로는 공개 글에 넣지 않는다).

블로그: {blog}
"""
    return body


def build_folder_post(conn, f):
    d = dq.folder_detail(conn, folder_id=f["id"])
    prog_lines = "\n".join(
        f"- **{p['name']}** ({p.get('publisher') or ''}) — 신뢰도 {p['confidence']}, 근거: `{p['match_type']}` {p.get('evidence') or ''}"
        for p in d.get("programs", [])) or "- 연결된 프로그램 정보 없음 (아직 정체를 조사해야 함)"
    exe_lines = "\n".join(
        f"- `{e['path']}` — {e.get('product_name') or ''} {e.get('company_name') or ''}".rstrip()
        for e in d.get("executables", [])) or "- (발견된 exe 없음)"
    note = next((km[0] for km in [(r["note_kr"],) for r in conn.execute(
        "SELECT note_kr FROM known_mappings WHERE lower(pattern) LIKE '%' || lower(?) || '%'", (d["name"],))]), "")
    body = f"""# [{d['root_type']}] {d['name']} — 어느 프로그램 폴더인가?

## 한 줄 요약

- 경로: `{d['path']}`
- 용량: {d['size_human']} ({d['file_count']}개 파일), 최종 수정: {(d['newest_mtime'] or '-')[:10]}
- 종류: {d['folder_kind'] or '-'} / 정리 권고: **{d['cleanup_action']}**
{("- 메모: " + note) if note else ""}

## 연결된 프로그램 (근거 포함)

{prog_lines}

## 폴더 안 실행파일

{exe_lines}

## 샘플 파일

{', '.join(d.get('sample_files') or [])}

## 정리할 때

- `do_not_delete`: 프로그램 데이터다. 삭제하려면 프로그램을 제거하거나 프로그램 안에서 정리할 것.
- `cache_candidate`: 캐시성 — 해당 프로그램을 닫은 뒤 정리해도 재생성되는 경우가 많다.
- `stale_candidate` / `review`: 오래됐거나 정체를 확인한 뒤 판단할 것. 이 DB는 삭제하지 않는다.

*로컬 스캔 결과에서 자동 생성됨. 경로·폴더명은 개인 PC 정보라 이 글은 비공개로 둔다.*
"""
    return body


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--blog", default="example.tistory.com", help="본인 Tistory 블로그 주소")
    ap.add_argument("--folder-limit", type=int, default=30)
    ap.add_argument("--min-mb", type=float, default=100)
    args = ap.parse_args()

    conn = dq.connect()
    (OUT / "folders").mkdir(parents=True, exist_ok=True)
    manifest = []

    index_body = build_index(conn, args.blog)
    (OUT / "index.md").write_text(index_body, encoding="utf-8")
    manifest.append({
        "mode": "index", "title": "[로컬 DB] 내 PC Home/AppData 폴더 지도 — 이 폴더는 어느 프로그램이 만들었나?",
        "slogan": "home-appdata-folder-map-db", "tags": ["AppData", "윈도우정리", "폴더정리", "로컬DB", "MCP"],
        "content_file": "index.md", "visibility": "private", "blog_url": args.blog, "category": 0,
    })

    candidates = dq.largest_folders(conn, args.folder_limit)
    candidates += [f for f in dq.unknown_folders(conn, args.folder_limit, min_size_mb=args.min_mb)
                   if f["id"] not in {c["id"] if "id" in c else c.get("folder_id") for c in candidates}]
    seen = set()
    for f in candidates:
        fid = f.get("id") or f.get("folder_id")
        if fid in seen:
            continue
        seen.add(fid)
        body = build_folder_post(conn, {"id": fid})
        d = dq.folder_detail(conn, folder_id=fid)
        slug = f"{d['root_type']}-{slugify(d['name'])}"
        fname = f"folders/{slug}.md"
        (OUT / "folders" / f"{slug}.md").write_text(body, encoding="utf-8")
        manifest.append({
            "mode": "folder", "folder_id": fid,
            "title": f"[AppData 폴더] {d['name']} — {d['programs'][0]['name'] if d.get('programs') else '프로그램 미확인'} ({d['size_human']})",
            "slogan": slug, "tags": ["AppData", "폴더정리", d["name"], d["root_type"]],
            "content_file": fname, "visibility": "private", "blog_url": args.blog, "category": 0,
        })

    (OUT / "manifest.json").write_text(json.dumps(manifest, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"index + {len(manifest)-1} folder posts -> {OUT}")
    conn.close()


if __name__ == "__main__":
    main()
