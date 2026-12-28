cmake_minimum_required(VERSION 3.16)

project(cpp_fix_engine VERSION 2.0.0 LANGUAGES C CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(EXCH_BUILD_FIX "Build the FIX 4.2 gateway (fetches and compiles QuickFIX)" ON)
option(EXCH_BUILD_TESTS "Build the unit tests" ON)
option(EXCH_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
set(EXCH_SANITIZER "" CACHE STRING "Sanitizers for GCC/Clang, e.g. address,undefined or thread")

include(cmake/Dependencies.cmake)
find_package(Threads REQUIRED)

if(EXCH_SANITIZER AND NOT MSVC)
  add_compile_options(-fsanitize=${EXCH_SANITIZER} -fno-omit-frame-pointer)
  add_link_options(-fsanitize=${EXCH_SANITIZER})
endif()

function(exch_warnings target)
  if(MSVC)
    # C4324 only reports the padding that alignas adds, which is its purpose here.
    target_compile_options(${target} PRIVATE /W4 /wd4324 /permissive- /utf-8)
    target_compile_definitions(${target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion)
  endif()
  if(EXCH_WARNINGS_AS_ERRORS)
    target_compile_options(${target} PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/WX,-Werror>)
  endif()
endfunction()

# Engine: no networking, no FIX.
file(GLOB ENGINE_SOURCES CONFIGURE_DEPENDS
  src/matching/*.cpp src/risk/*.cpp src/exchange/*.cpp src/journal/*.cpp src/sim/*.cpp)
add_library(exch_engine STATIC ${ENGINE_SOURCES})
target_include_directories(exch_engine PUBLIC include)
target_link_libraries(exch_engine PUBLIC Threads::Threads PRIVATE nlohmann_json::nlohmann_json)
exch_warnings(exch_engine)

file(GLOB WEB_SOURCES CONFIGURE_DEPENDS src/web/*.cpp)
add_library(exch_web STATIC ${WEB_SOURCES})
target_link_libraries(exch_web PUBLIC exch_engine
  PRIVATE httplib::httplib nlohmann_json::nlohmann_json)
exch_warnings(exch_web)

if(EXCH_BUILD_FIX)
  file(GLOB FIX_SOURCES CONFIGURE_DEPENDS src/fix/*.cpp)
  add_library(exch_fix STATIC ${FIX_SOURCES})
  target_link_libraries(exch_fix PUBLIC exch_engine PRIVATE quickfix_headers)
  exch_warnings(exch_fix)
endif()

add_executable(exchange_server apps/server_main.cpp)
target_link_libraries(exchange_server PRIVATE exch_web)
target_compile_definitions(exchange_server PRIVATE
  EXCH_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
if(EXCH_BUILD_FIX)
  target_link_libraries(exchange_server PRIVATE exch_fix)
  target_compile_definitions(exchange_server PRIVATE EXCH_HAS_FIX=1)
endif()
exch_warnings(exchange_server)

add_executable(exchange_benchmark apps/benchmark.cpp)
target_link_libraries(exchange_benchmark PRIVATE exch_engine)
exch_warnings(exchange_benchmark)

if(EXCH_BUILD_TESTS)
  enable_testing()
  file(GLOB TEST_SOURCES CONFIGURE_DEPENDS tests/unit/*.cpp)
  add_executable(unit_tests ${TEST_SOURCES})
  target_link_libraries(unit_tests PRIVATE exch_web httplib::httplib
    nlohmann_json::nlohmann_json GTest::gtest_main)
  target_compile_definitions(unit_tests PRIVATE EXCH_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
  exch_warnings(unit_tests)
  include(GoogleTest)
  gtest_discover_tests(unit_tests)

  find_package(Python3 COMPONENTS Interpreter)
  if(EXCH_BUILD_FIX AND Python3_FOUND)
    add_test(NAME fix_e2e
      COMMAND ${Python3_EXECUTABLE} -m unittest discover -s tests/e2e -v
      WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(fix_e2e PROPERTIES TIMEOUT 120
      ENVIRONMENT "EXCHANGE_SERVER=$<TARGET_FILE:exchange_server>")
  endif()
endif()
