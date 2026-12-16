# -*- coding: utf-8 -*-
"""Home/AppData 폴더↔프로그램 DB 용 MCP 서버 (stdio, JSON-RPC 2.0).

의존성 없음: MCP SDK 없이 프로토콜을 직접 구현하므로 어느 MCP 클라이언트
(OpenCode, Claude Code, Cursor 등)에서도 `python mcp_server.py` 로 붙일 수 있다.

도구:
  db_stats               전체 통계
  lookup_folder          이름/경로/프로그램으로 폴더 찾기
  folder_detail          폴더 1개의 프로그램 연결·exe·메모 상세
  largest_folders        용량 큰 폴더
  unknown_folders        프로그램 연결이 약한/없는 폴더 (정리 후보 발굴)
  stale_candidates       오래+크고+미연결 폴더
  orphan_candidates      프로그램은 사라졌는데 폴더만 남은 삭제 후보 (티어+근거)
  removed_programs       이전 스캔에 있다가 사라진 프로그램 = 사용자가 삭제한 프로그램
  folder_history         폴더 존재 이력: 마지막으로 있던 스캔과 처음 없어진 스캔 사이 구간
  usage_report           프로그램↔폴더 사용 관찰: 최초/마지막 사용 시각, HIT 수
  program_folders        프로그램 -> 그 프로그램이 만든 폴더 목록
  search_folders         FTS 통합검색
  add_folder_note        (쓰기) AI가 조사한 내용을 메모로 DB에 남김
  set_cleanup_action     (쓰기) 정리 권고 조정: keep|review|cache_candidate|stale_candidate|do_not_delete

주의: 파일 삭제 도구는 의도적으로 없다. 삭제 판단은 사람이 DB 근거를 보고 한다.

등록 예 (OpenCode opencode.json):
  {
    "mcp": {
      "home-db": {
        "type": "local",
        "command": ["python", "C:\\\\path\\\\to\\\\home-folders-db\\\\mcp_server.py"],
        "enabled": true
      }
    }
  }
"""
import json
import sys

import db_query as dq

TOOLS = [
    {"name": "db_stats", "description": "DB 전체 통계 (폴더/프로그램/연결/미연결 수, 루트별 용량, 마지막 스캔)",
     "inputSchema": {"type": "object", "properties": {}}},
    {"name": "lookup_folder", "description": "폴더명·경로·프로그램명 부분일치로 폴더와 연결 프로그램을 찾는다",
     "inputSchema": {"type": "object", "properties": {
         "text": {"type": "string", "description": "검색어 (예: Chrome, Discord, AppData\\\\Local\\\\Google)"},
         "limit": {"type": "integer", "default": 20}}, "required": ["text"]}},
    {"name": "folder_detail", "description": "폴더 1개의 상세: 연결 프로그램(신뢰도·근거), exe 버전정보, 샘플 파일, 메모, Tistory 글",
     "inputSchema": {"type": "object", "properties": {
         "folder_id": {"type": "integer"}, "path": {"type": "string"}}}},
    {"name": "largest_folders", "description": "용량이 큰 폴더 목록",
     "inputSchema": {"type": "object", "properties": {
         "limit": {"type": "integer", "default": 30},
         "root_type": {"type": "string", "enum": ["home", "appdata_local", "appdata_roaming", "appdata_locallow"]}}}},
    {"name": "unknown_folders", "description": "연결 프로그램이 없거나 신뢰도가 낮은 폴더 — 정체를 조사해야 할 목록",
     "inputSchema": {"type": "object", "properties": {
         "limit": {"type": "integer", "default": 50},
         "min_size_mb": {"type": "number", "default": 0}}}},
    {"name": "stale_candidates", "description": "180일 이상 안 쓰이고 50MB 이상이며 설치 프로그램과 연결 안 된 폴더 (정리 후보)",
     "inputSchema": {"type": "object", "properties": {"limit": {"type": "integer", "default": 30}}}},
    {"name": "orphan_candidates", "description": "연결된 프로그램은 현재 설치돼 있지 않은데 폴더만 남은 삭제 후보. tier(orphan_high|orphan_review)와 한국어 근거, 권장 행동 포함. 삭제는 하지 않는다.",
     "inputSchema": {"type": "object", "properties": {"min_size_mb": {"type": "number", "default": 0}}}},
    {"name": "removed_programs", "description": "이전 전체 스캔 스냅샷에는 있었지만 최신 스캔에서 사라진 프로그램(레지스트리 설치 + 에디터 확장) = 사용자가 삭제한 프로그램 목록",
     "inputSchema": {"type": "object", "properties": {}}},
    {"name": "folder_history", "description": "폴더의 존재 이력: 어느 스캔에 있었는지, 삭제됐다면 마지막으로 있던 스캔과 처음 없어진 스캔 사이의 구간(deleted_between)을 반환",
     "inputSchema": {"type": "object", "properties": {
         "folder_id": {"type": "integer"}, "text": {"type": "string", "description": "폴더 경로 또는 이름"}}}},
    {"name": "usage_report", "description": "프로그램↔폴더 사용 관찰 보고서. 기본 스캔은 최초 관찰만 저장하므로 last_seen_at·hits는 scan.py --usage-detail 실행 시에만 채워진다.",
     "inputSchema": {"type": "object", "properties": {
         "sort": {"type": "string", "enum": ["last", "hits", "first"], "default": "last"},
         "limit": {"type": "integer", "default": 50},
         "program_name": {"type": "string"}}}},

    {"name": "program_folders", "description": "프로그램 이름으로 검색해 그 프로그램이 만든 폴더 목록을 얻는다",
     "inputSchema": {"type": "object", "properties": {
         "program_name": {"type": "string"}}, "required": ["program_name"]}},
    {"name": "search_folders", "description": "폴더명/경로/프로그램/메모 통합검색 (FTS5)",
     "inputSchema": {"type": "object", "properties": {
         "query": {"type": "string"}, "limit": {"type": "integer", "default": 30}}, "required": ["query"]}},
    {"name": "add_folder_note", "description": "(쓰기) 폴더에 대한 조사 결과를 메모로 기록한다. 파일은 지우지 않는다.",
     "inputSchema": {"type": "object", "properties": {
         "folder_id": {"type": "integer"}, "note": {"type": "string"}, "source": {"type": "string", "default": "ai"}},
         "required": ["folder_id", "note"]}},
    {"name": "set_cleanup_action", "description": "(쓰기) 폴더 정리 권고를 바꾼다",
     "inputSchema": {"type": "object", "properties": {
         "folder_id": {"type": "integer"},
         "action": {"type": "string", "enum": ["keep", "review", "cache_candidate", "stale_candidate", "do_not_delete"]}},
         "required": ["folder_id", "action"]}},
]


def call_tool(name, args):
    ro = name not in ("add_folder_note", "set_cleanup_action")
    conn = dq.connect(readonly=ro)
    try:
        if name == "db_stats":
            return dq.stats(conn)
        if name == "lookup_folder":
            return dq.lookup_folder(conn, args["text"], int(args.get("limit", 20)))
        if name == "folder_detail":
            return dq.folder_detail(conn, folder_id=args.get("folder_id"), path=args.get("path"))
        if name == "largest_folders":
            return dq.largest_folders(conn, int(args.get("limit", 30)), args.get("root_type"))
        if name == "unknown_folders":
            return dq.unknown_folders(conn, int(args.get("limit", 50)), float(args.get("min_size_mb", 0)))
        if name == "stale_candidates":
            return dq.stale_candidates(conn, int(args.get("limit", 30)))
        if name == "orphan_candidates":
            return dq.orphan_candidates(conn, float(args.get("min_size_mb", 0)))
        if name == "removed_programs":
            return dq.removed_programs(conn)
        if name == "folder_history":
            return dq.folder_history(conn, folder_id=args.get("folder_id"), text=args.get("text"))
        if name == "usage_report":
            return dq.usage_report(conn, args.get("sort", "last"), int(args.get("limit", 50)), args.get("program_name"))
        if name == "program_folders":
            return dq.program_folders(conn, args["program_name"])
        if name == "search_folders":
            return dq.search(conn, args["query"], int(args.get("limit", 30)))
        if name == "add_folder_note":
            return dq.add_note(conn, int(args["folder_id"]), args["note"], args.get("source", "ai"))
        if name == "set_cleanup_action":
            return dq.set_cleanup_action(conn, int(args["folder_id"]), args["action"])
        return {"error": f"unknown tool: {name}"}
    finally:
        conn.close()


def handle(msg):
    method = msg.get("method", "")
    mid = msg.get("id")
    params = msg.get("params") or {}
    if mid is None:  # notification
        return None
    if method == "initialize":
        result = {
            "protocolVersion": params.get("protocolVersion", "2024-11-05"),
            "capabilities": {"tools": {}},
            "serverInfo": {"name": "home-folders-db", "version": "1.0.0"},
        }
    elif method == "ping":
        result = {}
    elif method == "tools/list":
        result = {"tools": TOOLS}
    elif method == "tools/call":
        name = params.get("name", "")
        args = params.get("arguments") or {}
        try:
            data = call_tool(name, args)
            result = {"content": [{"type": "text", "text": json.dumps(data, ensure_ascii=False, indent=2)}],
                      "structuredContent": data if isinstance(data, dict) else {"result": data}}
        except Exception as e:  # MCP 오류는 content로 반환 (클라이언트가 읽을 수 있게)
            result = {"content": [{"type": "text", "text": f"error: {e}"}], "isError": True}
    elif method in ("resources/list", "prompts/list"):
        result = {("resources" if method.startswith("resources") else "prompts"): []}
    else:
        return {"jsonrpc": "2.0", "id": mid, "error": {"code": -32601, "message": f"method not found: {method}"}}
    return {"jsonrpc": "2.0", "id": mid, "result": result}


def main():
    # MCP stdio: 한 줄에 JSON-RPC 메시지 하나. stderr는 로그 전용.
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            msg = json.loads(line)
        except json.JSONDecodeError as e:
            print(f"bad json: {e}", file=sys.stderr)
            continue
        resp = handle(msg)
        if resp is not None:
            sys.stdout.write(json.dumps(resp, ensure_ascii=False) + "\n")
            sys.stdout.flush()


if __name__ == "__main__":
    main()
