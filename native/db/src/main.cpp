// home-db: DB 분석/조회/MCP 통합 CLI (Python scan.py/query.py/mcp_server.py 의 C++ 구현)
//
//   home-db scan  [options]   Home/AppData 폴더 -> 프로그램 연결 DB 수집
//   home-db query <cmd>       DB 조회 (stats, lookup, detail, orphans, history, usage ...)
//   home-db mcp               MCP stdio 서버 (JSON-RPC)
#include <cwchar>

#include "common.h"
#include "query.h"
#include "scan.h"

int cmd_mcp(int argc, wchar_t **argv);

static int usage() {
    std::fwprintf(stderr,
                  L"home-db <command> [options]\n"
                  L"  scan                 Home/AppData 폴더 -> 프로그램 연결 DB 수집\n"
                  L"  query <cmd>          DB 조회 (stats, lookup, detail, largest, unknown, stale,\n"
                  L"                       program, search, orphans, removed, history, usage)\n"
                  L"  mcp                  MCP stdio 서버 (JSON-RPC)\n");
    return 2;
}

int wmain(int argc, wchar_t **argv) {
    if (argc < 2) return usage();
    std::wstring cmd = argv[1];
    if (cmd == L"scan") {
        try {
            return cmd_scan(argc, argv);
        } catch (const std::exception &e) {
            std::fwprintf(stderr, L"scan failed: %hs\n", e.what());
            return 1;
        }
    }
    if (cmd == L"query") return cmd_query(argc, argv);
    if (cmd == L"mcp") return cmd_mcp(argc, argv);
    if (cmd == L"--help" || cmd == L"-h" || cmd == L"help") return usage();
    std::fwprintf(stderr, L"unknown command: %ls\n", cmd.c_str());
    return usage();
}
