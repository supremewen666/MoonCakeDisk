cmake_minimum_required(VERSION 3.21)
project(MoonCakeDisk LANGUAGES CXX)

include(FetchContent)
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()
set(JWT_BUILD_EXAMPLES OFF)
FetchContent_Declare(jwt_cpp
    URL https://codeload.github.com/Thalhammer/jwt-cpp/tar.gz/refs/tags/v0.7.3
    URL_HASH SHA256=d24f49f05e18f283935f511af0f62f73a042d512123a1865a8ce929f56a52735
    DOWNLOAD_NAME jwt-cpp-0.7.3.tar.gz
    TLS_VERIFY ON
)
FetchContent_MakeAvailable(jwt_cpp)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(mooncake_auth src/jwt_token_verifier.cpp)
target_link_libraries(mooncake_auth PUBLIC jwt-cpp::jwt-cpp)

find_package(Drogon CONFIG REQUIRED)
if(APPLE AND NOT PostgreSQL_ROOT)
    find_program(PG_CONFIG pg_config HINTS /opt/homebrew/opt/postgresql@17/bin /usr/local/opt/postgresql@17/bin)
    if(PG_CONFIG)
        execute_process(COMMAND ${PG_CONFIG} --includedir OUTPUT_VARIABLE PostgreSQL_INCLUDE_DIR OUTPUT_STRIP_TRAILING_WHITESPACE)
        execute_process(COMMAND ${PG_CONFIG} --libdir OUTPUT_VARIABLE pg_libdir OUTPUT_STRIP_TRAILING_WHITESPACE)
        find_library(PostgreSQL_LIBRARY pq HINTS "${pg_libdir}")
    endif()
endif()
find_package(PostgreSQL REQUIRED)
# 直接复用第 1 关 SQL，修改 SQL 后自动重新生成头文件。
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    sql/003_read_folder.sql sql/004_create_child.sql sql/008_folder_access.sql sql/download_current.sql sql/download_parts.sql sql/download_version.sql)
file(READ sql/download_version.sql download_version)
file(READ sql/download_parts.sql download_parts)
file(READ sql/download_current.sql download_current)
file(READ sql/003_read_folder.sql read_folder)
file(READ sql/004_create_child.sql create_child)
file(READ sql/008_folder_access.sql folder_access)
configure_file(src/folder_sql.hpp.in folder_sql.hpp @ONLY)
add_library(mooncake_storage STATIC src/create_tenant.cpp src/pg_store.cpp src/folder.cpp
    src/verification.cpp src/upload.cpp src/upload_http.cpp)
target_include_directories(mooncake_storage PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
find_package(CURL 7.75 REQUIRED)
target_sources(mooncake_storage PRIVATE src/object_store.cpp src/redis.cpp src/manifest_cache.cpp)
target_link_libraries(mooncake_storage PUBLIC CURL::libcurl mooncake_auth Drogon::Drogon PostgreSQL::PostgreSQL)

add_executable(mooncakedisk src/main.cpp)
target_link_libraries(mooncakedisk PRIVATE mooncake_storage)

include(CTest)
if(BUILD_TESTING)
    # 仅这个进程具有事务提交后暂停回复的能力，生产目标不编译故障入口。
    add_executable(check_cluster EXCLUDE_FROM_ALL src/main.cpp)
    target_compile_definitions(check_cluster PRIVATE MCD_CLUSTER_TEST)
    target_link_libraries(check_cluster PRIVATE mooncake_storage)
    add_executable(check_flight tools/course/check_flight.cpp)
    target_include_directories(check_flight PRIVATE src)
    target_link_libraries(check_flight PRIVATE mooncake_storage)
    add_executable(check_redis tools/course/check_redis.cpp src/redis.cpp)
    target_include_directories(check_redis PRIVATE src)
    find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
    foreach(stage IN ITEMS 2.1e 2.1f 2.1g 2.2 2.3 2.4 2.5 3.1 3.2a 3.2 3.3 3.4a 3.4)
        add_test(NAME http_${stage}
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/course/check_http.py"
                    $<TARGET_FILE:mooncakedisk> ${stage})
        set_tests_properties(http_${stage} PROPERTIES TIMEOUT 90)
    endforeach()

    add_executable(check_jwt_dependency tools/course/check_jwt_dependency.cpp)
    target_link_libraries(check_jwt_dependency PRIVATE jwt-cpp::jwt-cpp)
    add_test(NAME jwt_dependency COMMAND check_jwt_dependency)

    add_executable(check_jwt_verifier tools/course/check_jwt_verifier.cpp)
    target_link_libraries(check_jwt_verifier PRIVATE mooncake_auth)
    add_test(NAME jwt_verifier COMMAND check_jwt_verifier)
endif()
