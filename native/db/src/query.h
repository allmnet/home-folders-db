// query 서브커맨드와 삭제 후보(orphan) 판정.
#pragma once
#include "common.h"
#include "json.h"

int cmd_query(int argc, wchar_t **argv);

// 스캔/조회/UI 가 공유하는 삭제 후보 판정 (folder_flags 캐시의 원천)
Json compute_orphan_candidates(Sqlite &db, double min_size_mb = 0);

// MCP 도구 이름 -> 결과 (읽기 도구 + add_folder_note/set_cleanup_action 쓰기)
Json query_tool(Sqlite &db, const std::string &name, const Json &args);
