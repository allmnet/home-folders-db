// home-db mcp: MCP stdio 서버 (JSON-RPC 2.0, 한 줄에 메시지 하나)
#include <iostream>

#include "common.h"
#include "json.h"
#include "query.h"

namespace {

const char *TOOLS_JSON = R"JSON([
 {"name":"db_stats","description":"DB 전체 통계 (폴더/프로그램/연결/미연결 수, 루트별 용량, 마지막 스캔)","inputSchema":{"type":"object","properties":{}}},
 {"name":"lookup_folder","description":"폴더명·경로·프로그램명 부분일치로 폴더와 연결 프로그램을 찾는다","inputSchema":{"type":"object","properties":{"text":{"type":"string"},"limit":{"type":"integer","default":20}},"required":["text"]}},
 {"name":"folder_detail","description":"폴더 1개의 상세: 연결 프로그램(신뢰도·근거), exe 버전정보, 샘플 파일, 메모, 사용 기록","inputSchema":{"type":"object","properties":{"folder_id":{"type":"integer"},"path":{"type":"string"}}}},
 {"name":"largest_folders","description":"용량이 큰 폴더 목록","inputSchema":{"type":"object","properties":{"limit":{"type":"integer","default":30},"root_type":{"type":"string"}}}},
 {"name":"unknown_folders","description":"연결 프로그램이 없거나 신뢰도가 낮은 폴더 — 정체를 조사해야 할 목록","inputSchema":{"type":"object","properties":{"limit":{"type":"integer","default":50},"min_size_mb":{"type":"number","default":0}}}},
 {"name":"stale_candidates","description":"180일 이상 안 쓰이고 50MB 이상이며 설치 프로그램과 연결 안 된 폴더","inputSchema":{"type":"object","properties":{"limit":{"type":"integer","default":30}}}},
 {"name":"orphan_candidates","description":"연결된 프로그램은 현재 설치돼 있지 않은데 폴더만 남은 삭제 후보. tier 와 한국어 근거 포함. 삭제는 하지 않는다.","inputSchema":{"type":"object","properties":{"min_size_mb":{"type":"number","default":0}}}},
 {"name":"removed_programs","description":"이전 스캔 스냅샷에는 있었지만 최신 스캔에서 사라진 프로그램 = 사용자가 삭제한 프로그램","inputSchema":{"type":"object","properties":{}}},
 {"name":"program_folders","description":"프로그램 이름으로 검색해 그 프로그램이 만든 폴더 목록","inputSchema":{"type":"object","properties":{"program_name":{"type":"string"}},"required":["program_name"]}},
 {"name":"search_folders","description":"폴더명/경로/프로그램/메모 통합검색","inputSchema":{"type":"object","properties":{"query":{"type":"string"},"limit":{"type":"integer","default":30}},"required":["query"]}},
 {"name":"folder_history","description":"폴더 존재 이력: 어느 스캔에 있었는지, 삭제됐다면 마지막/처음 없어진 스캔 구간","inputSchema":{"type":"object","properties":{"folder_id":{"type":"integer"},"text":{"type":"string"}}}},
 {"name":"usage_report","description":"프로그램↔폴더 사용 관찰: 최초/마지막 사용 시각, HIT 수 (--usage-detail 로 기록된 경우)","inputSchema":{"type":"object","properties":{"sort":{"type":"string","enum":["last","hits","first"],"default":"last"},"limit":{"type":"integer","default":50},"program_name":{"type":"string"}}}},
 {"name":"folder_files","description":"(track_files=1 opt-in 스캔 결과) 폴더 아래 개별 파일과 프로그램별 사용 기록(used_by)","inputSchema":{"type":"object","properties":{"folder_id":{"type":"integer"},"path":{"type":"string"},"limit":{"type":"integer","default":100},"recursive":{"type":"integer","default":0}}}},
 {"name":"stale_files","description":"N일 이상 접근 흔적이 없는 파일 목록 (마지막 프로그램 사용 시각, 없으면 수정 시각 기준)","inputSchema":{"type":"object","properties":{"days":{"type":"integer","default":90},"min_mb":{"type":"integer","default":0},"limit":{"type":"integer","default":100}}}},
 {"name":"add_folder_note","description":"(쓰기) 폴더에 대한 조사 결과를 메모로 기록한다. 파일은 지우지 않는다.","inputSchema":{"type":"object","properties":{"folder_id":{"type":"integer"},"note":{"type":"string"},"source":{"type":"string","default":"ai"}},"required":["folder_id","note"]}},
 {"name":"set_cleanup_action","description":"(쓰기) 폴더 정리 권고를 바꾼다","inputSchema":{"type":"object","properties":{"folder_id":{"type":"integer"},"action":{"type":"string","enum":["keep","review","cache_candidate","stale_candidate","do_not_delete"]}},"required":["folder_id","action"]}}
])JSON";

Json tools_cache;
const Json &tools() {
    if (tools_cache.is_null()) tools_cache = JsonParser(TOOLS_JSON).parse();
    return tools_cache;
}

Json response(Json id, Json result) {
    Json::Object o;
    o["jsonrpc"] = Json("2.0");
    o["id"] = std::move(id);
    o["result"] = std::move(result);
    return Json(o);
}

Json error_response(Json id, int code, const std::string &message) {
    Json::Object err;
    err["code"] = Json(code);
    err["message"] = Json(message);
    Json::Object o;
    o["jsonrpc"] = Json("2.0");
    o["id"] = std::move(id);
    o["error"] = Json(err);
    return Json(o);
}

} // namespace

int cmd_mcp(int argc, wchar_t **argv) {
    std::wstring db_path = env_w(L"LOCALAPPDATA") + L"\\home-folders-db\\home_folders.db";
    for (int i = 2; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--db" && i + 1 < argc) db_path = argv[++i];
    }
    Sqlite db;
    if (!db.open(db_path)) {
        logf("cannot open database: %s", utf8_from_w(db_path).c_str());
        return 2;
    }
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        Json msg;
        try {
            msg = JsonParser(line).parse();
        } catch (const std::exception &e) {
            logf("bad json: %s", e.what());
            // JSON-RPC 2.0: 파싱 오류는 id=null 로 반드시 응답해야 클라이언트가 멈추지 않는다
            std::cout << json_dump(error_response(Json(), -32700, "parse error"))
                      << "\n" << std::flush;
            continue;
        }
        const Json &mid = msg.get("id");
        if (mid.is_null()) continue; // notification
        std::string method = msg.get_str("method");
        const Json &params = msg.get("params");
        try {
            if (method == "initialize") {
                Json::Object result;
                std::string pv = params.get_str("protocolVersion", "2024-11-05");
                result["protocolVersion"] = Json(pv);
                Json::Object caps;
                caps["tools"] = Json(Json::Object{});
                result["capabilities"] = Json(caps);
                Json::Object info;
                info["name"] = Json("home-folders-db");
                info["version"] = Json("2.0.0");
                result["serverInfo"] = Json(info);
                std::cout << json_dump(response(mid, Json(result))) << "\n" << std::flush;
            } else if (method == "ping") {
                std::cout << json_dump(response(mid, Json(Json::Object{}))) << "\n" << std::flush;
            } else if (method == "tools/list") {
                Json::Object result;
                result["tools"] = tools();
                std::cout << json_dump(response(mid, Json(result))) << "\n" << std::flush;
            } else if (method == "tools/call") {
                std::string name = params.get_str("name");
                Json args = params.get("arguments");
                Json data;
                std::string err;
                // 필수 인자 검증 (없으면 클라이언트가 이유를 알 수 있게 isError 로 응답)
                if (name == "lookup_folder" && args.get_str("text").empty()) err = "required argument: text";
                else if (name == "program_folders" && args.get_str("program_name").empty()) err = "required argument: program_name";
                else if (name == "search_folders" && args.get_str("query").empty()) err = "required argument: query";
                if (!err.empty()) {
                    Json::Object e;
                    e["error"] = Json(err);
                    data = Json(e);
                } else {
                    data = query_tool(db, name, args);
                }
                bool is_error = data.is_obj() && !data.get("error").is_null();
                Json::Array content;
                {
                    Json::Object c;
                    c["type"] = Json("text");
                    c["text"] = Json(json_dump(data, 2));
                    content.push_back(Json(c));
                }
                Json::Object result;
                result["content"] = Json(content);
                if (is_error) result["isError"] = Json(true);
                if (data.is_obj()) result["structuredContent"] = data;
                else {
                    Json::Object wrap;
                    wrap["result"] = data;
                    result["structuredContent"] = Json(wrap);
                }
                std::cout << json_dump(response(mid, Json(result))) << "\n" << std::flush;
            } else if (method == "resources/list" || method == "prompts/list") {
                Json::Object result;
                result[method == "resources/list" ? "resources" : "prompts"] = Json(Json::Array{});
                std::cout << json_dump(response(mid, Json(result))) << "\n" << std::flush;
            } else {
                std::cout << json_dump(error_response(mid, -32601, "method not found: " + method)) << "\n" << std::flush;
            }
        } catch (const std::exception &e) {
            std::cout << json_dump(error_response(mid, -32603, std::string("internal error: ") + e.what()))
                      << "\n" << std::flush;
        }
    }
    return 0;
}
