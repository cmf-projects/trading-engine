cmake_minimum_required(VERSION 3.14)

project(trading-engine
  VERSION 0.1.0
  DESCRIPTION "Trading engine control client for the population venue"
  LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()

find_package(Threads REQUIRED)

include(FetchContent)

# Protocol frames from cmf-projects/wire-engine. Branch dev for now.
# Parent links the real target cmf_wire: the alias cmf::wire is created
# inside that project and is not visible here.
set(CMF_WIRE_GIT "git@github.com:cmf-projects/wire-engine.git"
    CACHE STRING "Git URL of the protocol frames")
set(CMF_WIRE_TAG "dev" CACHE STRING "Git branch, tag, or commit of wire-engine")

FetchContent_Declare(cmf_wire
  GIT_REPOSITORY ${CMF_WIRE_GIT}
  GIT_TAG        ${CMF_WIRE_TAG}
  GIT_SHALLOW    TRUE)
FetchContent_MakeAvailable(cmf_wire)

set(TE_SPDLOG_TAG "v1.15.1" CACHE STRING "Git tag of spdlog")
set(SPDLOG_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_BENCH OFF CACHE BOOL "" FORCE)
FetchContent_Declare(spdlog
  GIT_REPOSITORY https://github.com/gabime/spdlog.git
  GIT_TAG        ${TE_SPDLOG_TAG}
  GIT_SHALLOW    TRUE)
FetchContent_MakeAvailable(spdlog)

set(TE_TOMLPP_TAG "v3.4.0" CACHE STRING "Git tag of toml++")
FetchContent_Declare(tomlplusplus
  GIT_REPOSITORY https://github.com/marzer/tomlplusplus.git
  GIT_TAG        ${TE_TOMLPP_TAG}
  GIT_SHALLOW    TRUE)
FetchContent_MakeAvailable(tomlplusplus)

add_library(te_log
  src/log/log.cc)
target_include_directories(te_log PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(te_log PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(te_log PUBLIC spdlog::spdlog)

add_library(te_control
  src/control/conn.cc)
target_include_directories(te_control PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(te_control PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(te_control PUBLIC cmf_wire Threads::Threads)

add_library(te_config
  src/config/config.cc)
target_include_directories(te_config PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(te_config PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(te_config PUBLIC tomlplusplus::tomlplusplus)

add_library(te_book
  src/book/book.cc)
target_include_directories(te_book PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(te_book PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(te_book PUBLIC cmf_wire)

# Market data consumer: read the tape and fold it into the book.
add_library(te_consumer
  src/consumer/run.cc)
target_include_directories(te_consumer PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(te_consumer PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(te_consumer PUBLIC te_book te_control te_config te_log)

add_executable(listen cmd/listen/main.cc)
target_link_libraries(listen PRIVATE te_consumer)
target_compile_options(listen PRIVATE -Wall -Wextra -Wpedantic)

add_executable(control_test tests/control_test.cc)
target_link_libraries(control_test PRIVATE te_control)
target_compile_options(control_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(config_test tests/config_test.cc)
target_link_libraries(config_test PRIVATE te_config)
target_compile_options(config_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(book_test tests/book_test.cc)
target_link_libraries(book_test PRIVATE te_book)
target_compile_options(book_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(bus_test tests/bus_test.cc)
target_link_libraries(bus_test PRIVATE te_book)
target_compile_options(bus_test PRIVATE -Wall -Wextra -Wpedantic)

enable_testing()
add_test(NAME control COMMAND control_test)
add_test(NAME config COMMAND config_test)
add_test(NAME book COMMAND book_test)
add_test(NAME bus COMMAND bus_test)
