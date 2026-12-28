set(Wall_Flag "-Wall -Wno-sign-compare -Wno-format -Wno-reorder -Wno-unknown-pragmas")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -g -O0 ${Wall_Flag}")

set(EXECUTABLE_OUTPUT_PATH ${PROJECT_BINARY_DIR}/bin/examples)

set(MY_LIBS
    bbt_coroutine
)

foreach(example IN ITEMS coroutine async chan select cocond comutex copool socketpair_adapter waitfor)
    add_executable(${example} ${example}/main.cc)
    target_link_libraries(${example} ${MY_LIBS})
endforeach()

add_executable(echo_client echoserver/client.cc)
target_link_libraries(echo_client ${MY_LIBS})

add_executable(echo_server echoserver/server.cc)
target_link_libraries(echo_server ${MY_LIBS})

# hiredis / mysqlclient 为可选外部依赖：缺失时跳过对应示例，
# 不阻塞核心库与其余示例构建。
find_path(HIREDIS_INCLUDE_DIR hiredis/hiredis.h)
find_library(HIREDIS_LIBRARY hiredis)
if (HIREDIS_INCLUDE_DIR AND HIREDIS_LIBRARY)
    add_executable(co_with_hiredis redis/main.cc)
    target_include_directories(co_with_hiredis PRIVATE ${HIREDIS_INCLUDE_DIR})
    # 注意：bbt_coroutine 需要在 hiredis 之前，这样 hook 函数能够正确覆盖系统调用
    target_link_libraries(co_with_hiredis ${MY_LIBS} ${HIREDIS_LIBRARY} dl)
else()
    message(STATUS "hiredis 未找到，跳过 co_with_hiredis 示例")
endif()

find_path(MYSQL_INCLUDE_DIR mysql/mysql.h)
find_library(MYSQL_LIBRARY mysqlclient)
if (MYSQL_INCLUDE_DIR AND MYSQL_LIBRARY)
    add_executable(co_with_mysql mysqlpp/main.cc)
    target_include_directories(co_with_mysql PRIVATE ${MYSQL_INCLUDE_DIR})
    target_link_libraries(co_with_mysql ${MY_LIBS} pthread ${MYSQL_LIBRARY} dl)
else()
    message(STATUS "mysqlclient 未找到，跳过 co_with_mysql 示例")
endif()

# Lua 5.4 为可选外部依赖：支持显式传入 BBT_LUA_INCLUDE_DIR/BBT_LUA_LIBRARY，
# 未显式传入时自动探测并校验头文件版本与 Lua 5.4 C API 链接兼容性，缺失则跳过。
unset(_EXAMPLE_LUA_INCLUDE_DIR)
unset(_EXAMPLE_LUA_LIBRARY)
if (BBT_LUA_INCLUDE_DIR)
    set(_EXAMPLE_LUA_INCLUDE_DIR "${BBT_LUA_INCLUDE_DIR}")
else()
    unset(_EXAMPLE_LUA_FOUND_INCLUDE_DIR CACHE)
    find_path(_EXAMPLE_LUA_FOUND_INCLUDE_DIR lua.h PATH_SUFFIXES lua5.4 lua54)
    if (_EXAMPLE_LUA_FOUND_INCLUDE_DIR)
        set(_EXAMPLE_LUA_INCLUDE_DIR "${_EXAMPLE_LUA_FOUND_INCLUDE_DIR}")
    endif()
endif()
if (BBT_LUA_LIBRARY)
    set(_EXAMPLE_LUA_LIBRARY "${BBT_LUA_LIBRARY}")
else()
    unset(_EXAMPLE_LUA_FOUND_LIBRARY CACHE)
    find_library(_EXAMPLE_LUA_FOUND_LIBRARY NAMES lua5.4 lua54 lua)
    if (_EXAMPLE_LUA_FOUND_LIBRARY)
        set(_EXAMPLE_LUA_LIBRARY "${_EXAMPLE_LUA_FOUND_LIBRARY}")
    endif()
endif()

set(_EXAMPLE_LUA_READY FALSE)
if (_EXAMPLE_LUA_INCLUDE_DIR AND _EXAMPLE_LUA_LIBRARY
    AND EXISTS "${_EXAMPLE_LUA_INCLUDE_DIR}/lua.h"
    AND EXISTS "${_EXAMPLE_LUA_INCLUDE_DIR}/lauxlib.h"
    AND EXISTS "${_EXAMPLE_LUA_INCLUDE_DIR}/lualib.h"
    AND EXISTS "${_EXAMPLE_LUA_LIBRARY}"
    AND NOT IS_DIRECTORY "${_EXAMPLE_LUA_LIBRARY}")
    file(READ "${_EXAMPLE_LUA_INCLUDE_DIR}/lua.h" _example_lua_hdr)
    if (_example_lua_hdr MATCHES "#define[ \t]+LUA_VERSION_NUM[ \t]+504")
        set(_EXAMPLE_LUA_EXTRA_LIBS "${_EXAMPLE_LUA_LIBRARY}" ${CMAKE_DL_LIBS})
        if (UNIX)
            list(APPEND _EXAMPLE_LUA_EXTRA_LIBS m)
        endif()
        set(_example_lua_probe_dir "${PROJECT_BINARY_DIR}/example_lua_probe")
        file(MAKE_DIRECTORY "${_example_lua_probe_dir}")
        set(_example_lua_probe_src "${_example_lua_probe_dir}/probe.cc")
        file(WRITE "${_example_lua_probe_src}"
            "extern \"C\" {\n"
            "#include <lauxlib.h>\n"
            "#include <lua.h>\n"
            "#include <lualib.h>\n"
            "}\n"
            "static_assert(LUA_VERSION_NUM == 504, \"Lua 5.4 required\");\n"
            "int main() {\n"
            "    volatile auto p1 = &luaL_newstate;\n"
            "    volatile auto p2 = &lua_resume;\n"
            "    volatile auto p3 = &lua_yieldk;\n"
            "    volatile auto p4 = &lua_newuserdatauv;\n"
            "    volatile auto p5 = &luaL_openlibs;\n"
            "    return (p1 && p2 && p3 && p4 && p5) ? 0 : 1;\n"
            "}\n")
        unset(_EXAMPLE_LUA_PROBE_OK CACHE)
        try_compile(_EXAMPLE_LUA_PROBE_OK
            "${_example_lua_probe_dir}/build"
            "${_example_lua_probe_src}"
            CMAKE_FLAGS "-DINCLUDE_DIRECTORIES=${_EXAMPLE_LUA_INCLUDE_DIR}"
            LINK_LIBRARIES ${_EXAMPLE_LUA_EXTRA_LIBS}
            CXX_STANDARD 17
            CXX_STANDARD_REQUIRED ON)
        if (_EXAMPLE_LUA_PROBE_OK)
            set(_EXAMPLE_LUA_READY TRUE)
        endif()
    endif()
endif()
if (_EXAMPLE_LUA_READY)
    add_executable(lua_pure lua/pure_lua.cc lua/MiniLuaHost.cc)
    target_include_directories(lua_pure PRIVATE "${_EXAMPLE_LUA_INCLUDE_DIR}")
    target_link_libraries(lua_pure ${MY_LIBS} ${_EXAMPLE_LUA_EXTRA_LIBS})

    add_executable(lua_cpp_mixed lua/lua_cpp_mixed.cc lua/MiniLuaHost.cc)
    target_include_directories(lua_cpp_mixed PRIVATE "${_EXAMPLE_LUA_INCLUDE_DIR}")
    target_link_libraries(lua_cpp_mixed ${MY_LIBS} ${_EXAMPLE_LUA_EXTRA_LIBS})

    add_executable(lua_sync lua/lua_sync.cc lua/MiniLuaHost.cc)
    target_include_directories(lua_sync PRIVATE "${_EXAMPLE_LUA_INCLUDE_DIR}")
    target_link_libraries(lua_sync ${MY_LIBS} ${_EXAMPLE_LUA_EXTRA_LIBS})
else()
    message(STATUS "Lua 5.4 未找到或不兼容，跳过 lua_pure / lua_cpp_mixed / lua_sync 示例")
endif()

if (NEED_TEST)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    # Echo 段是必跑验收：无条件注册、必须 PASS（不设 SKIP_RETURN_CODE），
    # 不再因 hiredis 缺失把已通过的 echo 证据记为 SKIP。
    # 本地起真实 server 进程做端到端收发，归 integration label（conventions §6）。
    add_test(
        NAME Test_real_clients_echo
        COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/scripts/acceptance_real_clients.py
                --mode echo --echo-server $<TARGET_FILE:echo_server>)
    set_tests_properties(Test_real_clients_echo PROPERTIES
        TIMEOUT 180
        RUN_SERIAL TRUE
        LABELS "integration")
    # hiredis 段仅在 target 存在（系统装有 hiredis 库）时注册；
    # 运行时 Redis 不可达仍以 SKIP=77 跳过，不伪造通过。
    # 需要外部服务（Redis）→ live label。
    if (TARGET co_with_hiredis)
        add_test(
            NAME Test_real_clients_hiredis
            COMMAND ${Python3_EXECUTABLE}
                    ${PROJECT_SOURCE_DIR}/scripts/acceptance_real_clients.py
                    --mode hiredis --hiredis $<TARGET_FILE:co_with_hiredis>)
        set_tests_properties(Test_real_clients_hiredis PROPERTIES
            TIMEOUT 180
            RUN_SERIAL TRUE
            SKIP_RETURN_CODE 77
            LABELS "live")
    endif()
endif()

option(BBT_COROUTINE_STACK_BUDGET_EXAMPLE
    "显式启用两阶段条件栈预算示例（默认OFF；也可独立配置 examples/stack_budget）" OFF)
if (BBT_COROUTINE_STACK_BUDGET_EXAMPLE)
    add_subdirectory(stack_budget)
endif()