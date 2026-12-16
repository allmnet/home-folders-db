"""home-db MCP 서버 프로토콜 에지 테스트 (수동).

빌드된 exe 와 실제 DB 가 필요하므로 CI 에서는 돌리지 않는다:
    python tests/manual_mcp_test.py
환경변수 HOME_DB_EXE, HOME_DB_DB 로 경로를 바꿀 수 있다.
"""
import json
import os
import queue
import subprocess
import threading

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE = os.environ.get("HOME_DB_EXE", os.path.join(REPO, "native", "db", "build", "Release", "home-db.exe"))
DB = os.environ.get("HOME_DB_DB", os.path.join(REPO, "data", "home_folders.db"))

p = subprocess.Popen([EXE, "mcp", "--db", DB], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                     stderr=subprocess.PIPE, text=True, encoding="utf-8")


q = queue.Queue()


def _reader():
    for line in p.stdout:
        q.put(line.rstrip("\r\n"))


threading.Thread(target=_reader, daemon=True).start()


def read_reply(timeout=6):
    try:
        return q.get(timeout=timeout)
    except queue.Empty:
        return None


def send_raw(line, expect_reply=True):
    while not q.empty():
        q.get_nowait()  # 지난 응답 잔여분 비우기
    p.stdin.write(line + "\n")
    p.stdin.flush()
    if not expect_reply:
        return None
    return read_reply()


def send(obj, expect_reply=True):
    return send_raw(json.dumps(obj), expect_reply)


results = []


def check(label, reply, predicate):
    ok = bool(reply) and predicate(json.loads(reply))
    results.append((label, ok, reply[:220] if reply else "(no reply)"))


try:
    # 1) 문자열 id + initialize
    r = send({"jsonrpc": "2.0", "id": "abc", "method": "initialize", "params": {"protocolVersion": "2025-06-18"}})
    check("string id echoed + protocolVersion", r, lambda j: j["id"] == "abc" and j["result"]["protocolVersion"] == "2025-06-18")
    send({"jsonrpc": "2.0", "method": "notifications/initialized"}, expect_reply=False)

    # 2) ping
    check("ping", send({"jsonrpc": "2.0", "id": 2, "method": "ping"}), lambda j: j["result"] == {})

    # 3) unknown method -> -32601
    check("unknown method -32601", send({"jsonrpc": "2.0", "id": 3, "method": "no/such"}),
          lambda j: j["error"]["code"] == -32601)

    # 4) 잘못된 JSON -> parse error 응답(-32700)을 기대
    r = send_raw("{bad json")
    check("malformed json -> -32700", r, lambda j: j.get("error", {}).get("code") == -32700)

    # 5) 필수 인자 누락 lookup_folder -> 오류로 표시되어야 함
    r = send({"jsonrpc": "2.0", "id": 5, "method": "tools/call", "params": {"name": "lookup_folder", "arguments": {}}})
    check("missing required arg flagged", r, lambda j: j["result"].get("isError") is True)

    # 6) 알 수 없는 도구
    r = send({"jsonrpc": "2.0", "id": 6, "method": "tools/call", "params": {"name": "no_such_tool", "arguments": {}}})
    check("unknown tool flagged", r, lambda j: j["result"].get("isError") is True)

    # 7) tools/call 정상 + structuredContent
    r = send({"jsonrpc": "2.0", "id": 7, "method": "tools/call", "params": {"name": "largest_folders", "arguments": {"limit": 2}}})
    check("largest_folders structuredContent", r,
          lambda j: "structuredContent" in j["result"] and not j["result"].get("isError", False))

    # 8) 쓰기 도구 (테스트 메모 후 삭제 예정)
    r = send({"jsonrpc": "2.0", "id": 8, "method": "tools/call", "params": {"name": "add_folder_note", "arguments": {"folder_id": 142, "note": "MCP 자체 테스트 메모"}}})
    check("add_folder_note write", r, lambda j: json.loads(j["result"]["content"][0]["text"]).get("ok") is True)

    # 9) notification 은 응답 없음 (다음 요청의 id 로 확인)
    send({"jsonrpc": "2.0", "method": "notifications/cancelled", "params": {}}, expect_reply=False)
    check("notification has no reply", send({"jsonrpc": "2.0", "id": 9, "method": "ping"}), lambda j: j["id"] == 9)

    # 10) CRLF 줄바꿈 허용
    r = send_raw(json.dumps({"jsonrpc": "2.0", "id": 10, "method": "ping"}) + "\r")
    check("CRLF tolerated", r, lambda j: j["id"] == 10)
finally:
    p.terminate()

print()
for label, ok, detail in results:
    print(f"[{'PASS' if ok else 'FAIL'}] {label}")
    if not ok:
        print(f"       reply: {detail}")
print(f"\n{sum(1 for _, ok, _ in results if ok)}/{len(results)} passed")
