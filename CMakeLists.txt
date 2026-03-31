cmake_minimum_required(VERSION 3.14)
project(myqueue VERSION 1.0.0 LANGUAGES CXX)

# C++17 标准
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 编译选项
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# 静态编译选项
option(BUILD_STATIC "Build static executable" OFF)
option(BUILD_FULLY_STATIC "Build fully static executable (requires musl or static glibc)" OFF)

# 编译警告
add_compile_options(-Wall -Wextra -Wpedantic)

# Debug模式下的额外选项
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    add_compile_options(-g -O0)
else()
    add_compile_options(-O2)
endif()

# 静态链接设置
if(BUILD_FULLY_STATIC)
    # 完全静态链接 - 需要静态版本的所有库
    # 注意：这在使用 glibc 时可能有 NSS 问题，建议使用 musl-libc
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -static")
    set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
    set(BUILD_SHARED_LIBS OFF)
    # 需要显式链接这些库
    set(STATIC_LIBS "-lpthread -ldl")
elseif(BUILD_STATIC)
    # 推荐方式：静态链接 C++ 运行时，动态链接 glibc
    # 这样可以在大多数 Linux 系统上运行
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -static-libgcc")
    set(STATIC_LIBS "")
endif()

# 包含目录
include_directories(${CMAKE_SOURCE_DIR}/include)
include_directories(${CMAKE_SOURCE_DIR})  # 用于 json.hpp

# nlohmann/json - 使用项目根目录下的 json.hpp
# 如果需要通过 FetchContent 获取，可以取消下面的注释
# include(FetchContent)
# FetchContent_Declare(
#     json
#     GIT_REPOSITORY https://github.com/nlohmann/json.git
#     GIT_TAG v3.11.3
# )
# FetchContent_MakeAvailable(json)

# 定义源文件
set(CORE_SOURCES
    src/core/base64.cpp
    src/core/cluster_config.cpp
    src/core/cluster_server.cpp
    src/core/service_runtime.cpp
    src/core/remote_protocol.cpp
    src/core/remote_transport.cpp
    src/core/remote_control_service.cpp
    src/core/task.cpp
    src/core/config.cpp
    src/core/gpu_monitor.cpp
    src/core/cpu_monitor.cpp
    src/core/resource_monitor.cpp
    src/core/task_queue.cpp
    src/core/executor.cpp
    src/core/scheduler.cpp
    src/core/server.cpp
    src/core/log_manager.cpp
)

set(IPC_SOURCES
    src/ipc/protocol.cpp
    src/ipc/ipc_server.cpp
    src/ipc/ipc_client.cpp
)

set(CLI_SOURCES
    # src/cli/cli.cpp
)

# 核心库
add_library(myqueue_core STATIC
    ${CORE_SOURCES}
    ${IPC_SOURCES}
)

target_include_directories(myqueue_core PUBLIC
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}
)

# 主可执行文件
add_executable(myqueue
    src/cli/main.cpp
    ${CLI_SOURCES}
)

target_link_libraries(myqueue PRIVATE
    myqueue_core
    pthread
)

# 直接支持 pthread 和 stdc++fs（绕过旧版 FindThreads 异常和 GCC 8 必须的要求）
target_compile_options(myqueue PRIVATE -pthread)
target_link_options(myqueue PRIVATE -pthread)
target_link_libraries(myqueue PRIVATE stdc++fs)

# 静态链接时的额外设置
if(BUILD_FULLY_STATIC)
    target_link_options(myqueue PRIVATE -static)
    target_link_libraries(myqueue PRIVATE -lpthread -ldl)
elseif(BUILD_STATIC)
    # 仅提供 static-libgcc 容错，不强制 static-libstdc++ (因为集群没装对应静态库)
    target_link_options(myqueue PRIVATE -static-libgcc)
endif()

# 安装规则
install(TARGETS myqueue DESTINATION bin)

# 测试配置
option(BUILD_TESTS "Build tests" ON)

if(BUILD_TESTS)
    enable_testing()

    find_package(GTest CONFIG QUIET HINTS /opt/miniconda3 /opt/miniconda3/lib/cmake/GTest)
    if(NOT GTest_FOUND)
        include(FetchContent)
        FetchContent_Declare(
            googletest
            GIT_REPOSITORY https://github.com/google/googletest.git
            GIT_TAG v1.14.0
        )
        # 防止 gtest 覆盖父项目的编译器/链接器设置
        set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
        FetchContent_MakeAvailable(googletest)
    endif()
    
    # 测试可执行文件
    add_executable(myqueue_tests
        tests/test_main.cpp
        tests/test_task.cpp
        tests/test_config.cpp
        tests/test_cluster_config.cpp
        tests/test_protocol.cpp
        tests/test_ipc_server.cpp
        tests/test_ipc_client.cpp
        tests/test_gpu_monitor.cpp
        tests/test_cpu_monitor.cpp
        tests/test_resource_monitor.cpp
        tests/test_task_queue.cpp
        tests/test_executor.cpp
        tests/test_scheduler.cpp
        tests/test_cluster_server.cpp
        tests/test_remote_control.cpp
        tests/test_log_manager.cpp
        tests/test_cli.cpp
    )
    
    target_link_libraries(myqueue_tests PRIVATE
        myqueue_core
        GTest::gtest
        GTest::gtest_main
        GTest::gmock
        pthread
    )

    if(EXISTS "/opt/miniconda3/lib/libstdc++.so" AND EXISTS "/opt/miniconda3/lib/libgcc_s.so.1")
        target_link_directories(myqueue_tests PRIVATE /opt/miniconda3/lib)
        target_link_options(myqueue_tests PRIVATE
            -Wl,-rpath,/opt/miniconda3/lib
            -Wl,-rpath-link,/opt/miniconda3/lib
        )
        target_link_libraries(myqueue_tests PRIVATE
            /opt/miniconda3/lib/libstdc++.so
            /opt/miniconda3/lib/libgcc_s.so.1
        )
    endif()
    
    # GCC 8 requires explicit linking of stdc++fs for std::filesystem
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9.0)
        target_link_libraries(myqueue_tests PRIVATE stdc++fs)
    endif()
    
    target_include_directories(myqueue_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}
    )
    
    include(GoogleTest)
    gtest_discover_tests(myqueue_tests)
endif()

# 打印配置信息
message(STATUS "")
message(STATUS "=== myqueue Configuration ===")
message(STATUS "Build type: ${CMAKE_BUILD_TYPE}")
message(STATUS "C++ Standard: ${CMAKE_CXX_STANDARD}")
message(STATUS "Build static: ${BUILD_STATIC}")
message(STATUS "Build fully static: ${BUILD_FULLY_STATIC}")
message(STATUS "Build tests: ${BUILD_TESTS}")
message(STATUS "Install prefix: ${CMAKE_INSTALL_PREFIX}")
message(STATUS "=============================")
# 覆盖默认的系统安装位置 (如果不传入 --prefix 且不是以 sudo 构建)
if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX "$ENV{HOME}/.myqueue" CACHE PATH "Install path prefix, prepended onto install directories." FORCE)
endif()

# 安装配置：目标二进制
install(TARGETS myqueue DESTINATION bin)

# 安装配置：辅助脚本全家桶
install(DIRECTORY ${CMAKE_SOURCE_DIR}/script/ DESTINATION script)

# 安装后钩子：自动附加到环境变量
install(CODE "
    message(STATUS \"Running post-install hook to update ~/.bashrc...\")
    set(BASHRC \"\$ENV{HOME}/.bashrc\")
    set(MYQUEUE_BIN_DIR \"\$ENV{HOME}/.myqueue/bin\")
    if(EXISTS \"\${BASHRC}\")
        file(READ \"\${BASHRC}\" BASHRC_CONTENT)
        string(FIND \"\${BASHRC_CONTENT}\" \"\${MYQUEUE_BIN_DIR}\" PATH_FOUND)
        if(PATH_FOUND EQUAL -1)
            file(APPEND \"\${BASHRC}\" \"\\n# MyQueue Environment\\nexport PATH=\\\"\${MYQUEUE_BIN_DIR}:\\\$PATH\\\"\\n\")
            message(STATUS \"👍 Successfully appended MyQueue PATH to ~/.bashrc\")
            message(STATUS \"👉 PLEASE RUN: source ~/.bashrc 👈\")
        else()
            message(STATUS \"✅ MyQueue PATH already exists in ~/.bashrc\")
        endif()
    endif()
")

message(STATUS "")
