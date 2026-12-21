cmake_minimum_required(VERSION 3.14)

project(trading-engine
  VERSION 0.1.0
  DESCRIPTION "Trading engine control client for the population venue"
  LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()

find_package(Threads REQUIRED)
find_package(Eigen3 3.4 QUIET NO_MODULE)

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

add_library(te_estimator_settings src/estimator/settings.cc)
target_include_directories(te_estimator_settings PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(te_estimator_settings PRIVATE -Wall -Wextra -Wpedantic)

add_library(te_estimator
  src/estimator/checkpoint.cc
  src/estimator/ensemble.cc
  src/estimator/evaluator.cc
  src/estimator/journal.cc
  src/estimator/model.cc
  src/estimator/rv_journal.cc
  src/estimator/rv_model.cc
  src/estimator/surface.cc
  src/estimator/surface_journal.cc)
target_include_directories(te_estimator PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(te_estimator PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(te_estimator PUBLIC te_estimator_settings)

add_library(te_config
  src/config/market_time.cc
  src/config/smile_settings.cc
  src/config/config.cc
  src/config/population.cc)
target_include_directories(te_config PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(te_config PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(te_config PUBLIC tomlplusplus::tomlplusplus te_estimator_settings)

add_library(te_book
  src/book/book.cc
  src/book/chain.cc)
target_include_directories(te_book PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(te_book PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(te_book PUBLIC cmf_wire te_log)

# Limit OpenMP compilation to the scheduler; numerical libraries keep their
# existing execution policy and do not start nested teams.
find_package(OpenMP 4.0 REQUIRED COMPONENTS CXX)
add_library(te_workers src/parallel/worker_team.cc)
target_include_directories(te_workers PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(te_workers PRIVATE OpenMP::OpenMP_CXX)

add_library(te_strategy
  src/strategy/gamma_scalping/black76.cc
  src/strategy/gamma_scalping/filter.cc
  src/strategy/gamma_scalping/vol_misprice.cc
  src/strategy/gamma_scalping/portfolio_entry.cc
  src/strategy/gamma_scalping/smile_dynamics.cc
  src/strategy/gamma_scalping/dynamics_checkpoint.cc
  src/strategy/gamma_scalping/svi.cc
  src/strategy/gamma_scalping/smile.cc
  src/strategy/gamma_scalping/smile_validator.cc
  src/strategy/gamma_scalping/option_spread.cc
  src/strategy/gamma_scalping/gamma_score.cc
  src/strategy/gamma_scalping/hedge_forecast.cc
  src/strategy/gamma_scalping/hedge_cost.cc
  src/strategy/gamma_scalping/break_even.cc
  src/strategy/gamma_scalping/dynamic_hedge.cc
  src/strategy/gamma_scalping/discrete_hedge.cc
  src/strategy/gamma_scalping/realized_vol.cc
  src/strategy/gamma_scalping/expected_pnl.cc
  src/strategy/gamma_scalping/strike_rank.cc)
target_include_directories(te_strategy PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(te_strategy PRIVATE -Wall -Wextra -Wpedantic)
if(NOT Eigen3_FOUND)
  FetchContent_Declare(eigen
    GIT_REPOSITORY https://gitlab.com/libeigen/eigen.git
    GIT_TAG        3.4.0
    GIT_SHALLOW    TRUE)
  set(EIGEN_BUILD_DOC OFF CACHE BOOL "" FORCE)
  set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
  set(EIGEN_BUILD_PKGCONFIG OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(eigen)
endif()
find_package(PkgConfig REQUIRED)
pkg_check_modules(JSON_C REQUIRED IMPORTED_TARGET json-c)
target_link_libraries(te_strategy PRIVATE PkgConfig::JSON_C PUBLIC te_workers te_config te_book Eigen3::Eigen tomlplusplus::tomlplusplus)
target_link_libraries(te_estimator PRIVATE te_strategy PUBLIC PkgConfig::JSON_C)

add_library(te_portfolio
  src/strategy/gamma_scalping/portfolio.cc
  src/strategy/gamma_scalping/vol_risk.cc
  src/strategy/gamma_scalping/open_book.cc
  src/strategy/gamma_scalping/strategy_state.cc)
target_compile_options(te_portfolio PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(te_portfolio PUBLIC te_strategy)

add_library(te_vector_filter src/strategy/gamma_scalping/vector_filter.cc)
target_compile_options(te_vector_filter PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(te_vector_filter PUBLIC te_strategy)

# IOC sizing from strategy targets and fill/cancel accounting.
add_library(te_consumer
  src/consumer/orders.cc)
target_include_directories(te_consumer PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(te_consumer PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(te_consumer PUBLIC te_strategy te_book)

# Feed session: validate/open population, drive ticks, place IOCs.
add_library(te_app
  src/app/open.cc
  src/app/estimator_feed.cc
  src/app/slot_checkpoint.cc
  src/app/run.cc
  src/app/session_dump.cc)
target_include_directories(te_app PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(te_app PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(te_app PUBLIC te_consumer te_control te_config te_log te_estimator)

# Record the actual source content as well as the revision (including uncommitted work).
execute_process(COMMAND git describe --always --dirty
  WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
  OUTPUT_VARIABLE TE_GIT_REVISION OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(NOT TE_GIT_REVISION)
  set(TE_GIT_REVISION "unknown")
endif()
file(GLOB_RECURSE TE_PROVENANCE_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cc" "${CMAKE_CURRENT_SOURCE_DIR}/src/*.hpp")
list(APPEND TE_PROVENANCE_SOURCES
  "${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt"
  "${CMAKE_CURRENT_SOURCE_DIR}/cmd/fit_rv/main.cc")
list(SORT TE_PROVENANCE_SOURCES)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${TE_PROVENANCE_SOURCES})
set(TE_SOURCE_DIGESTS "")
foreach(source IN LISTS TE_PROVENANCE_SOURCES)
  file(SHA256 "${source}" digest)
  file(RELATIVE_PATH relative "${CMAKE_CURRENT_SOURCE_DIR}" "${source}")
  string(APPEND TE_SOURCE_DIGESTS "${relative}:${digest}\n")
endforeach()
string(SHA256 TE_SOURCE_HASH "${TE_SOURCE_DIGESTS}")
target_compile_definitions(te_app PRIVATE
  TE_SOURCE_REVISION="${TE_GIT_REVISION}/sha256:${TE_SOURCE_HASH}")

add_executable(listen cmd/listen/main.cc)
target_link_libraries(listen PRIVATE te_app)
target_compile_options(listen PRIVATE -Wall -Wextra -Wpedantic)

add_executable(fit_rv cmd/fit_rv/main.cc)
target_link_libraries(fit_rv PRIVATE te_estimator te_config)
target_compile_options(fit_rv PRIVATE -Wall -Wextra -Wpedantic)

enable_testing()

function(te_program target)
  add_executable(${target} tests/${target}.cc)
  target_link_libraries(${target} PRIVATE ${ARGN})
endfunction()

function(te_test name)
  te_program(${name}_test ${ARGN})
  target_compile_options(${name}_test PRIVATE -Wall -Wextra -Wpedantic)
  add_test(NAME ${name} COMMAND ${name}_test)
endfunction()

function(te_bench target)
  te_program(${target} ${ARGN})
  target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -O3 -DNDEBUG)
endfunction()

te_test(estimator_contract)
te_test(estimator_ensemble te_estimator)
te_test(estimator_surface te_estimator)
te_test(surface_journal te_estimator PkgConfig::JSON_C)
target_include_directories(estimator_contract_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
te_test(estimator_iv_adapter te_estimator)
te_test(estimator_rv_adapter te_estimator)
te_test(estimator_rv_learning te_estimator te_config)
te_test(estimator_journal te_estimator)
te_test(estimator_feed te_app)
te_test(estimator_population te_app PkgConfig::JSON_C)
set_tests_properties(estimator_feed estimator_population PROPERTIES TIMEOUT 20)
te_test(control te_control)
te_test(feed_exit te_app)
te_test(multi_feed te_app)
te_test(multi_market te_app)
set_tests_properties(multi_feed multi_market PROPERTIES TIMEOUT 20)
set_tests_properties(feed_exit PROPERTIES TIMEOUT 15)
te_test(config te_config)
te_test(black76 te_strategy)
te_test(vol_filter te_strategy)
te_test(chain te_strategy)
te_test(orders te_consumer)
te_test(gamma_score te_strategy)
te_test(hedge_cost te_strategy)
te_test(hedge_forecast te_strategy)
te_test(break_even te_strategy)
te_test(dynamic_hedge te_strategy)
te_test(discrete_hedge te_strategy)
te_test(realized_vol te_strategy)
te_test(expected_pnl te_strategy)
te_test(strike_rank te_strategy)
te_test(portfolio te_portfolio)
te_test(vol_risk te_portfolio)
te_test(strategy_state te_portfolio)
te_test(open_book te_portfolio)
te_test(effective_greeks te_strategy)
te_test(smile te_strategy)
te_test(svi te_strategy)
te_test(vol_misprice te_consumer te_vector_filter)
te_test(book te_book)
te_test(bus te_book)
te_program(smile_dynamics_test te_strategy)
add_test(NAME smile_dynamics COMMAND smile_dynamics_test)
te_program(option_spread_test te_app)
add_test(NAME option_spread COMMAND option_spread_test)

te_bench(kalman_bench te_vector_filter)
te_bench(gamma_cost_bench te_strategy)
te_bench(hedge_cost_bench te_strategy)
te_bench(hedge_forecast_bench te_strategy)
te_bench(rv_cost_bench te_app PkgConfig::JSON_C)
find_package(Python3 3.11 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
  add_test(NAME estimator_report
    COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/estimator_report_test.py)
  add_test(NAME estimator_sessions
    COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/estimator_sessions_test.py)
  add_test(NAME estimator_experiment
    COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/estimator_experiment_test.py)
  add_test(NAME rv_fit
    COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/rv_fit_test.py $<TARGET_FILE:fit_rv>)
  add_test(NAME rv_fit_learning
    COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/rv_fit_test.py
            $<TARGET_FILE:fit_rv> $<TARGET_FILE:estimator_rv_learning_test>)
  add_test(NAME rv_report
    COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/rv_report_test.py)
  add_test(NAME rv_cost
    COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/rv_cost_test.py
            $<TARGET_FILE:rv_cost_bench>)
  add_test(NAME compare_hedge_replay
    COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/compare_hedge_replay_test.py
            $<TARGET_FILE:hedge_forecast_bench> $<TARGET_FILE:feed_exit_test>)
else()
  message(STATUS "Skipping compare_hedge_replay test (requires Python 3.11+)")
endif()
te_bench(break_even_bench te_strategy)
te_bench(dynamic_hedge_bench te_strategy)
te_bench(discrete_hedge_bench te_strategy)
te_bench(realized_vol_bench te_strategy)
te_bench(expected_pnl_bench te_strategy)
te_bench(open_book_bench te_portfolio)
te_bench(vol_risk_bench te_portfolio)
te_bench(portfolio_bench te_portfolio)
te_bench(strike_rank_bench te_strategy)
te_bench(greeks_bench te_strategy)
te_program(svi_bench te_strategy)
target_compile_options(svi_bench PRIVATE -Wall -Wextra -Wpedantic)
te_bench(smile_bench te_strategy)
