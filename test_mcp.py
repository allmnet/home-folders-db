# -*- coding: utf-8 -*-
"""MCP 서버 프로토콜 자체 테스트: initialize -> tools/list -> tools/call(db_stats, lookup)."""
import json
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent


def send(proc, obj):
    proc.stdin.write(json.dumps(obj) + "\n")
    proc.stdin.flush()
    if "id" not in obj:
        return None
    return json.loads(proc.stdout.readline())


def main():
    proc = subprocess.Popen([sys.executable, str(HERE / "mcp_server.py")],
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, encoding="utf-8")
    try:
        r = send(proc, {"jsonrpc": "2.0", "id": 1, "method": "initialize",
                        "params": {"protocolVersion": "2024-11-05", "capabilities": {}, "clientInfo": {"name": "test", "version": "0"}}})
        print("initialize:", r["result"]["serverInfo"], r["result"]["protocolVersion"])
        send(proc, {"jsonrpc": "2.0", "method": "notifications/initialized"})
        r = send(proc, {"jsonrpc": "2.0", "id": 2, "method": "tools/list"})
        names = [t["name"] for t in r["result"]["tools"]]
        print("tools:", names)
        assert "unknown_folders" in names and "folder_detail" in names
        for i, (tool, args) in enumerate([
            ("db_stats", {}),
            ("lookup_folder", {"text": "Google"}),
            ("largest_folders", {"limit": 3}),
            ("unknown_folders", {"limit": 3, "min_size_mb": 50}),
            ("orphan_candidates", {"min_size_mb": 10}),
            ("removed_programs", {}),
            ("usage_report", {"sort": "last", "limit": 3}),
        ], start=3):
            r = send(proc, {"jsonrpc": "2.0", "id": i, "method": "tools/call",
                            "params": {"name": tool, "arguments": args}})
            text = r["result"]["content"][0]["text"]
            print(f"\n-- {tool} ({len(text)} chars) --\n{text[:600]}")
        print("\nMCP TEST OK")
    finally:
        proc.terminate()


if __name__ == "__main__":
    main()
