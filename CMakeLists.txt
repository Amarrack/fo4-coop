cmake_minimum_required(VERSION 3.24)
project(WastelandParty VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(WP_BUILD_TESTS  "Build unit tests"            ON)
option(WP_BUILD_TOOLS  "Build the headless bot (retired, not built by default)" OFF)
option(WP_BUILD_PLUGIN "Build the F4SE plugin (Windows + CommonLibF4 only)" OFF)

include(FetchContent)

# doctest and ENet declare very old cmake_minimum_required values that CMake 4 rejects.
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)

# ENet: reliable/unreliable UDP, used for the direct-IP transport and the bot.
FetchContent_Declare(enet
  GIT_REPOSITORY https://github.com/lsalzman/enet.git
  GIT_TAG        v1.3.18)
FetchContent_MakeAvailable(enet)

add_subdirectory(core)

if(WP_BUILD_TESTS)
  FetchContent_Declare(doctest
    GIT_REPOSITORY https://github.com/doctest/doctest.git
    GIT_TAG        v2.4.11)
  FetchContent_MakeAvailable(doctest)
  enable_testing()
  add_subdirectory(tests)
endif()

if(WP_BUILD_TOOLS)
  add_subdirectory(tools/bot)
endif()

if(WP_BUILD_PLUGIN)
  if(NOT WIN32)
    message(FATAL_ERROR "The F4SE plugin can only be built on Windows")
  endif()
  add_subdirectory(plugin)
endif()
