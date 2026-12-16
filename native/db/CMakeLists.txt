cmake_minimum_required(VERSION 3.20)
project(home_db LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(home-db src/main.cpp src/scan.cpp src/query.cpp src/mcp.cpp)
target_compile_options(home-db PRIVATE /W4 /utf-8)
# PE 버전정보(GetFileVersionInfo 등)와 Restart Manager 용
target_link_libraries(home-db PRIVATE version rstrtmgr)

# wmain 진입점 사용 (SQLite 는 winsqlite3.dll 런타임 로드라 별도 링크 없음)
if(MSVC)
  target_link_options(home-db PRIVATE /ENTRY:wmainCRTStartup)
endif()
