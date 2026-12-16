# -*- coding: utf-8 -*-
"""Tistory 발행 후 DB(tistory_posts)에 게시물 연결을 기록한다.

사용법:
  python record_tistory.py --mode index --post-id 2512 --title "..." --slogan home-appdata-folder-map-db --visibility private [--folder-id 12]
  python record_tistory.py --from-manifest tistory_posts/manifest.json --post-ids 2512,2513,...
"""
import argparse
import json
import sqlite3
from pathlib import Path

import db_query as dq


def record(conn, mode, folder_id, post_id, title, slogan, visibility, blog):
    conn.execute(
        "INSERT INTO tistory_posts(mode,folder_id,blog_url,post_id,title,slogan,visibility,url,published_at)"
        " VALUES(?,?,?,?,?,?,?,?,datetime('now','localtime'))"
        " ON CONFLICT(post_id) DO UPDATE SET mode=excluded.mode, folder_id=excluded.folder_id,"
        " title=excluded.title, slogan=excluded.slogan, visibility=excluded.visibility, published_at=excluded.published_at",
        (mode, folder_id, blog, str(post_id), title, slogan, visibility,
         f"https://{blog}/{post_id}"))
    conn.commit()
    print(f"recorded post_id={post_id} mode={mode}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", choices=["index", "folder", "program"], default="index")
    ap.add_argument("--folder-id", type=int)
    ap.add_argument("--post-id")
    ap.add_argument("--title", default="")
    ap.add_argument("--slogan", default="")
    ap.add_argument("--visibility", default="private")
    ap.add_argument("--blog", default="example.tistory.com", help="본인 Tistory 블로그 주소")
    ap.add_argument("--from-manifest")
    ap.add_argument("--post-ids", help="manifest 항목 순서대로 쉼표 구분 post_id 목록")
    args = ap.parse_args()

    conn = sqlite3.connect(dq.DB_PATH)
    if args.from_manifest:
        manifest = json.loads(Path(args.from_manifest).read_text(encoding="utf-8"))
        ids = [x.strip() for x in (args.post_ids or "").split(",") if x.strip()]
        assert len(ids) == len(manifest), f"post-ids {len(ids)} != manifest {len(manifest)}"
        for item, pid in zip(manifest, ids):
            record(conn, item["mode"], item.get("folder_id"), pid, item["title"],
                   item.get("slogan"), item.get("visibility", "private"), item.get("blog_url", args.blog))
    else:
        assert args.post_id, "--post-id required (or use --from-manifest)"
        record(conn, args.mode, args.folder_id, args.post_id, args.title, args.slogan, args.visibility, args.blog)
    conn.close()


if __name__ == "__main__":
    main()
