# Third-party code, pinned. Nothing needs to be installed by hand.
include(FetchContent)
set(FETCHCONTENT_QUIET OFF)

FetchContent_Declare(nlohmann_json
  URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz)

FetchContent_Declare(httplib
  GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git
  GIT_TAG v0.73.0
  GIT_SHALLOW ON)
set(HTTPLIB_REQUIRE_OPENSSL OFF)
set(HTTPLIB_USE_OPENSSL_IF_AVAILABLE OFF)
set(HTTPLIB_USE_ZLIB_IF_AVAILABLE OFF)
set(HTTPLIB_USE_BROTLI_IF_AVAILABLE OFF)
set(HTTPLIB_USE_ZSTD_IF_AVAILABLE OFF)
set(HTTPLIB_INSTALL OFF)

FetchContent_MakeAvailable(nlohmann_json httplib)

if(EXCH_BUILD_TESTS)
  FetchContent_Declare(googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.17.0
    GIT_SHALLOW ON)
  set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)
endif()

if(EXCH_BUILD_FIX)
  # Pinned past v1.15.1, whose headers do not compile as C++17.
  FetchContent_Declare(quickfix
    GIT_REPOSITORY https://github.com/quickfix/quickfix.git
    GIT_TAG 386ce46e917ae494ab6e90b1be90fd421cdbe3f9
    GIT_CONFIG core.autocrlf=false
    PATCH_COMMAND ${CMAKE_COMMAND} -DPATCH=${CMAKE_CURRENT_LIST_DIR}/quickfix.patch
      -P ${CMAKE_CURRENT_LIST_DIR}/ApplyPatch.cmake)
  set(QUICKFIX_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  set(QUICKFIX_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(QUICKFIX_TESTS OFF CACHE BOOL "" FORCE)
  set(QUICKFIX_LIB_OUTPUT_DIR "${CMAKE_BINARY_DIR}/lib" CACHE PATH "" FORCE)
  FetchContent_MakeAvailable(quickfix)

  # In the source tree the public headers live in src/C++; give them the
  # <quickfix/...> layout that an installed copy has.
  set(QUICKFIX_HEADER_DIR "${CMAKE_BINARY_DIR}/quickfix_headers")
  file(COPY "${quickfix_SOURCE_DIR}/src/C++/" DESTINATION "${QUICKFIX_HEADER_DIR}/quickfix"
    FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp")
  add_library(quickfix_headers INTERFACE)
  target_include_directories(quickfix_headers SYSTEM INTERFACE
    "${QUICKFIX_HEADER_DIR}" "${QUICKFIX_HEADER_DIR}/quickfix")
  target_link_libraries(quickfix_headers INTERFACE quickfix)

  # QuickFIX's build also populates <source>/include, which its target exports.
  # Mark that system too, or its warnings fail -Werror builds.
  get_target_property(QUICKFIX_EXPORTED_INCLUDES quickfix INTERFACE_INCLUDE_DIRECTORIES)
  set_target_properties(quickfix PROPERTIES
    INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${QUICKFIX_EXPORTED_INCLUDES}")
endif()
