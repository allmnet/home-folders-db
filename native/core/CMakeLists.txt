cmake_minimum_required(VERSION 3.20)
project(home_usage LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(home-usage src/main.cpp)
target_compile_options(home-usage PRIVATE /W4 /utf-8)
target_link_libraries(home-usage PRIVATE rstrtmgr tdh)

# wmain 진입점 사용
if(MSVC)
  target_link_options(home-usage PRIVATE /ENTRY:wmainCRTStartup)
endif()

# SQLite 는 Windows 내장 winsqlite3.dll 을 런타임 로드하므로 별도 의존성이 없다.
