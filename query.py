# -*- coding: utf-8 -*-
"""CLI 조회 도구.

  python query.py stats
  python query.py lookup Chrome
  python query.py detail --id 42          |  python query.py detail "AppData\\Local\\Google"
  python query.py largest --limit 20 [--root appdata_local]
  python query.py unknown [--min-mb 50]
  python query.py stale
  python query.py program "Visual Studio Code"
  python query.py search "discord cache"
"""
import argparse
import json
import sys

import db_query as dq

sys.stdout.reconfigure(encoding="utf-8")


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("stats")
    p = sub.add_parser("lookup"); p.add_argument("text"); p.add_argument("--limit", type=int, default=20)
    p = sub.add_parser("detail"); p.add_argument("path", nargs="?"); p.add_argument("--id", type=int)
    p = sub.add_parser("largest"); p.add_argument("--limit", type=int, default=30); p.add_argument("--root")
    p = sub.add_parser("unknown"); p.add_argument("--limit", type=int, default=50); p.add_argument("--min-mb", type=float, default=0)
    p = sub.add_parser("stale"); p.add_argument("--limit", type=int, default=30)
    p = sub.add_parser("program"); p.add_argument("name")
    p = sub.add_parser("search"); p.add_argument("query"); p.add_argument("--limit", type=int, default=30)
    p = sub.add_parser("orphans"); p.add_argument("--min-mb", type=float, default=0, help="프로그램은 사라졌는데 폴더만 남은 삭제 후보")
    sub.add_parser("removed")
    p = sub.add_parser("history"); p.add_argument("text")
    p = sub.add_parser("usage"); p.add_argument("--sort", choices=["last", "hits", "first"], default="last")
    p.add_argument("--limit", type=int, default=50); p.add_argument("--program")
    args = ap.parse_args()

    conn = dq.connect()
    if args.cmd == "stats":
        print(json.dumps(dq.stats(conn), ensure_ascii=False, indent=2))
    elif args.cmd == "lookup":
        print(json.dumps(dq.lookup_folder(conn, args.text, args.limit), ensure_ascii=False, indent=2))
    elif args.cmd == "detail":
        print(json.dumps(dq.folder_detail(conn, folder_id=args.id, path=args.path), ensure_ascii=False, indent=2))
    elif args.cmd == "largest":
        print(json.dumps(dq.largest_folders(conn, args.limit, args.root), ensure_ascii=False, indent=2))
    elif args.cmd == "unknown":
        print(json.dumps(dq.unknown_folders(conn, args.limit, args.min_mb), ensure_ascii=False, indent=2))
    elif args.cmd == "stale":
        print(json.dumps(dq.stale_candidates(conn, args.limit), ensure_ascii=False, indent=2))
    elif args.cmd == "program":
        print(json.dumps(dq.program_folders(conn, args.name), ensure_ascii=False, indent=2))
    elif args.cmd == "search":
        print(json.dumps(dq.search(conn, args.query, args.limit), ensure_ascii=False, indent=2))
    elif args.cmd == "orphans":
        print(json.dumps(dq.orphan_candidates(conn, args.min_mb), ensure_ascii=False, indent=2))
    elif args.cmd == "removed":
        print(json.dumps(dq.removed_programs(conn), ensure_ascii=False, indent=2))
    elif args.cmd == "history":
        print(json.dumps(dq.folder_history(conn, text=args.text), ensure_ascii=False, indent=2))
    elif args.cmd == "usage":
        print(json.dumps(dq.usage_report(conn, args.sort, args.limit, args.program), ensure_ascii=False, indent=2))
    conn.close()


if __name__ == "__main__":
    main()
