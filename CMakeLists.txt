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

add_library(te_config
  src/config/smile_settings.cc
  src/config/config.cc)
target_include_directories(te_config PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(te_config PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(te_config PUBLIC tomlplusplus::tomlplusplus)

add_library(te_book
  src/book/book.cc
  src/book/chain.cc)
target_include_directories(te_book PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(te_book PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(te_book PUBLIC cmf_wire te_log)

add_library(te_strategy
  src/strategy/gamma_scalping/black76.cc
  src/strategy/gamma_scalping/filter.cc
  src/strategy/gamma_scalping/vol_misprice.cc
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
  src/strategy/gamma_scalping/strike_rank.cc
  src/strategy/gamma_scalping/portfolio.cc
  src/strategy/gamma_scalping/vol_risk.cc
  src/strategy/gamma_scalping/open_book.cc
  src/strategy/gamma_scalping/strategy_state.cc)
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
target_link_libraries(te_strategy PRIVATE PkgConfig::JSON_C PUBLIC te_config te_book Eigen3::Eigen tomlplusplus::tomlplusplus)

# IOC sizing from strategy targets and fill/cancel accounting.
add_library(te_consumer
  src/consumer/orders.cc)
target_include_directories(te_consumer PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(te_consumer PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(te_consumer PUBLIC te_strategy te_book)

# Feed session: validate/open population, drive ticks, place IOCs.
add_library(te_app
  src/app/open.cc
  src/app/run.cc
  src/app/session_dump.cc)
target_include_directories(te_app PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(te_app PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(te_app PUBLIC te_consumer te_control te_config te_log)

add_executable(listen cmd/listen/main.cc)
target_link_libraries(listen PRIVATE te_app)
target_compile_options(listen PRIVATE -Wall -Wextra -Wpedantic)

add_executable(control_test tests/control_test.cc)
target_link_libraries(control_test PRIVATE te_control)
target_compile_options(control_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(config_test tests/config_test.cc)
target_link_libraries(config_test PRIVATE te_config)
target_compile_options(config_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(black76_test tests/black76_test.cc)
target_link_libraries(black76_test PRIVATE te_strategy)
target_compile_options(black76_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(vol_filter_test tests/vol_filter_test.cc)
target_link_libraries(vol_filter_test PRIVATE te_strategy)
target_compile_options(vol_filter_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(chain_test tests/chain_test.cc)
target_link_libraries(chain_test PRIVATE te_strategy)
target_compile_options(chain_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(orders_test tests/orders_test.cc)
target_link_libraries(orders_test PRIVATE te_consumer)
target_compile_options(orders_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(kalman_bench tests/kalman_bench.cc)
target_link_libraries(kalman_bench PRIVATE te_strategy)
target_compile_options(kalman_bench PRIVATE -Wall -Wextra -Wpedantic -O3 -DNDEBUG)

add_executable(gamma_cost_bench tests/gamma_cost_bench.cc)
target_link_libraries(gamma_cost_bench PRIVATE te_strategy)
target_compile_options(gamma_cost_bench PRIVATE -Wall -Wextra -Wpedantic -O3 -DNDEBUG)

add_executable(gamma_score_test tests/gamma_score_test.cc)
target_link_libraries(gamma_score_test PRIVATE te_strategy)
target_compile_options(gamma_score_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(hedge_cost_test tests/hedge_cost_test.cc)
target_link_libraries(hedge_cost_test PRIVATE te_strategy)
target_compile_options(hedge_cost_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(hedge_cost_bench tests/hedge_cost_bench.cc)
target_link_libraries(hedge_cost_bench PRIVATE te_strategy)
target_compile_options(hedge_cost_bench PRIVATE -Wall -Wextra -Wpedantic -O3 -DNDEBUG)

add_executable(break_even_test tests/break_even_test.cc)
target_link_libraries(break_even_test PRIVATE te_strategy)
target_compile_options(break_even_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(break_even_bench tests/break_even_bench.cc)
target_link_libraries(break_even_bench PRIVATE te_strategy)
target_compile_options(break_even_bench PRIVATE -Wall -Wextra -Wpedantic -O3 -DNDEBUG)

add_executable(dynamic_hedge_test tests/dynamic_hedge_test.cc)
target_link_libraries(dynamic_hedge_test PRIVATE te_strategy)
target_compile_options(dynamic_hedge_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(dynamic_hedge_bench tests/dynamic_hedge_bench.cc)
target_link_libraries(dynamic_hedge_bench PRIVATE te_strategy)
target_compile_options(dynamic_hedge_bench PRIVATE -Wall -Wextra -Wpedantic -O3 -DNDEBUG)

add_executable(discrete_hedge_test tests/discrete_hedge_test.cc)
target_link_libraries(discrete_hedge_test PRIVATE te_strategy)
target_compile_options(discrete_hedge_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(discrete_hedge_bench tests/discrete_hedge_bench.cc)
target_link_libraries(discrete_hedge_bench PRIVATE te_strategy)
target_compile_options(discrete_hedge_bench PRIVATE -Wall -Wextra -Wpedantic -O3 -DNDEBUG)

add_executable(realized_vol_test tests/realized_vol_test.cc)
target_link_libraries(realized_vol_test PRIVATE te_strategy)
target_compile_options(realized_vol_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(realized_vol_bench tests/realized_vol_bench.cc)
target_link_libraries(realized_vol_bench PRIVATE te_strategy)
target_compile_options(realized_vol_bench PRIVATE -Wall -Wextra -Wpedantic -O3 -DNDEBUG)

add_executable(expected_pnl_test tests/expected_pnl_test.cc)
target_link_libraries(expected_pnl_test PRIVATE te_strategy)
target_compile_options(expected_pnl_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(expected_pnl_bench tests/expected_pnl_bench.cc)
target_link_libraries(expected_pnl_bench PRIVATE te_strategy)
target_compile_options(expected_pnl_bench PRIVATE -Wall -Wextra -Wpedantic -O3 -DNDEBUG)

add_executable(strike_rank_test tests/strike_rank_test.cc)
target_link_libraries(strike_rank_test PRIVATE te_strategy)
target_compile_options(strike_rank_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(portfolio_test tests/portfolio_test.cc)
target_link_libraries(portfolio_test PRIVATE te_strategy)
target_compile_options(portfolio_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(vol_risk_test tests/vol_risk_test.cc)
target_link_libraries(vol_risk_test PRIVATE te_strategy)
target_compile_options(vol_risk_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(strategy_state_test tests/strategy_state_test.cc)
target_link_libraries(strategy_state_test PRIVATE te_strategy)
target_compile_options(strategy_state_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(open_book_test tests/open_book_test.cc)
target_link_libraries(open_book_test PRIVATE te_strategy)
target_compile_options(open_book_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(open_book_bench tests/open_book_bench.cc)
target_link_libraries(open_book_bench PRIVATE te_strategy)
target_compile_options(open_book_bench PRIVATE -Wall -Wextra -Wpedantic -O3 -DNDEBUG)

add_executable(vol_risk_bench tests/vol_risk_bench.cc)
target_link_libraries(vol_risk_bench PRIVATE te_strategy)
target_compile_options(vol_risk_bench PRIVATE -Wall -Wextra -Wpedantic -O3 -DNDEBUG)

add_executable(portfolio_bench tests/portfolio_bench.cc)
target_link_libraries(portfolio_bench PRIVATE te_strategy)
target_compile_options(portfolio_bench PRIVATE -Wall -Wextra -Wpedantic -O3 -DNDEBUG)

add_executable(strike_rank_bench tests/strike_rank_bench.cc)
target_link_libraries(strike_rank_bench PRIVATE te_strategy)
target_compile_options(strike_rank_bench PRIVATE -Wall -Wextra -Wpedantic -O3 -DNDEBUG)

add_executable(effective_greeks_test tests/effective_greeks_test.cc)
target_link_libraries(effective_greeks_test PRIVATE te_strategy)
target_compile_options(effective_greeks_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(greeks_bench tests/greeks_bench.cc)
target_link_libraries(greeks_bench PRIVATE te_strategy)
target_compile_options(greeks_bench PRIVATE -Wall -Wextra -Wpedantic -O3 -DNDEBUG)

add_executable(smile_test tests/smile_test.cc)
target_link_libraries(smile_test PRIVATE te_strategy)
target_compile_options(smile_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(svi_test tests/svi_test.cc)
target_link_libraries(svi_test PRIVATE te_strategy)
target_compile_options(svi_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(svi_bench tests/svi_bench.cc)
target_link_libraries(svi_bench PRIVATE te_strategy)
target_compile_options(svi_bench PRIVATE -Wall -Wextra -Wpedantic)

add_executable(smile_bench tests/smile_bench.cc)
target_link_libraries(smile_bench PRIVATE te_strategy)
target_compile_options(smile_bench PRIVATE -Wall -Wextra -Wpedantic -O3 -DNDEBUG)

add_executable(vol_misprice_test tests/vol_misprice_test.cc)
target_link_libraries(vol_misprice_test PRIVATE te_consumer te_strategy)
target_compile_options(vol_misprice_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(book_test tests/book_test.cc)
target_link_libraries(book_test PRIVATE te_book)
target_compile_options(book_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(bus_test tests/bus_test.cc)
target_link_libraries(bus_test PRIVATE te_book)
target_compile_options(bus_test PRIVATE -Wall -Wextra -Wpedantic)

add_executable(hedge_forecast_test tests/hedge_forecast_test.cc)
target_link_libraries(hedge_forecast_test PRIVATE te_strategy)
target_compile_options(hedge_forecast_test PRIVATE -Wall -Wextra -Wpedantic)

enable_testing()
add_test(NAME hedge_forecast COMMAND hedge_forecast_test)
add_test(NAME control COMMAND control_test)
add_test(NAME config COMMAND config_test)
add_test(NAME black76 COMMAND black76_test)
add_test(NAME vol_filter COMMAND vol_filter_test)
add_test(NAME chain COMMAND chain_test)
add_test(NAME orders COMMAND orders_test)
add_test(NAME vol_misprice COMMAND vol_misprice_test)
add_test(NAME smile COMMAND smile_test)
add_test(NAME svi COMMAND svi_test)
add_test(NAME effective_greeks COMMAND effective_greeks_test)
add_test(NAME gamma_score COMMAND gamma_score_test)
add_test(NAME hedge_cost COMMAND hedge_cost_test)
add_test(NAME break_even COMMAND break_even_test)
add_test(NAME dynamic_hedge COMMAND dynamic_hedge_test)
add_test(NAME discrete_hedge COMMAND discrete_hedge_test)
add_test(NAME realized_vol COMMAND realized_vol_test)
add_test(NAME expected_pnl COMMAND expected_pnl_test)
add_test(NAME strike_rank COMMAND strike_rank_test)
add_test(NAME portfolio COMMAND portfolio_test)
add_test(NAME vol_risk COMMAND vol_risk_test)
add_test(NAME open_book COMMAND open_book_test)
add_test(NAME strategy_state COMMAND strategy_state_test)
add_test(NAME book COMMAND book_test)
add_test(NAME bus COMMAND bus_test)

add_executable(smile_dynamics_test tests/smile_dynamics_test.cc)
target_link_libraries(smile_dynamics_test PRIVATE te_strategy)
add_test(NAME smile_dynamics COMMAND smile_dynamics_test)

add_executable(option_spread_test tests/option_spread_test.cc)
target_link_libraries(option_spread_test PRIVATE te_app)
add_test(NAME option_spread COMMAND option_spread_test)
