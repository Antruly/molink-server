cmake_minimum_required(VERSION 3.20)
project(molink-server VERSION 0.3.6 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# The UDP relay endpoint calls libuv directly. A libuvcpp archive that
# statically links libuv has no uv.lib to link against (Windows), so the
# endpoint is compiled out there.
set(MOLINK_SERVER_HAVE_UDP_RELAY 1)

# libuvcpp with WEBAPP (same dependency as molink-core).
set(MOLINK_UVCPP_PREFIX "" CACHE PATH
  "Unpacked libuvcpp release archive (include/ and lib/, bin/ on Windows)")
if(MOLINK_UVCPP_PREFIX)
  if(NOT EXISTS "${MOLINK_UVCPP_PREFIX}/include/uvcpp/uvcpp_config.h")
    message(FATAL_ERROR
      "MOLINK_UVCPP_PREFIX does not look like a libuvcpp release archive: "
      "${MOLINK_UVCPP_PREFIX}")
  endif()
  add_library(uvcpp_prebuilt SHARED IMPORTED)
  set_target_properties(uvcpp_prebuilt PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${MOLINK_UVCPP_PREFIX}/include")
  if(WIN32)
    find_library(_uvp_implib NAMES uvcpp libuvcpp
      PATHS "${MOLINK_UVCPP_PREFIX}/lib" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    find_file(_uvp_dll NAMES uvcpp.dll libuvcpp.dll
      PATHS "${MOLINK_UVCPP_PREFIX}/bin" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    if(NOT _uvp_implib OR NOT _uvp_dll)
      message(FATAL_ERROR
        "libuvcpp release archive is missing uvcpp.lib or uvcpp.dll")
    endif()
    set_target_properties(uvcpp_prebuilt PROPERTIES
      IMPORTED_IMPLIB "${_uvp_implib}"
      IMPORTED_LOCATION "${_uvp_dll}")
    find_library(_uvp_uv NAMES uv libuv
      PATHS "${MOLINK_UVCPP_PREFIX}/lib" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    if(_uvp_uv)
      set_target_properties(uvcpp_prebuilt PROPERTIES
        INTERFACE_LINK_LIBRARIES "${_uvp_uv}")
    else()
      set(MOLINK_SERVER_HAVE_UDP_RELAY 0)
      message(STATUS
        "molink-server: libuvcpp archive has no uv.lib; UDP relay omitted")
    endif()
  else()
    find_file(_uvp_so NAMES libuvcpp.so libuvcpp.dylib
      PATHS "${MOLINK_UVCPP_PREFIX}/lib" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    if(NOT _uvp_so)
      message(FATAL_ERROR
        "libuvcpp release archive is missing lib/libuvcpp.so")
    endif()
    set_target_properties(uvcpp_prebuilt PROPERTIES
      IMPORTED_LOCATION "${_uvp_so}")
    find_library(_uvp_uv NAMES uv libuv)
    if(_uvp_uv)
      set_target_properties(uvcpp_prebuilt PROPERTIES
        INTERFACE_LINK_LIBRARIES "${_uvp_uv}")
    else()
      set(MOLINK_SERVER_HAVE_UDP_RELAY 0)
      message(STATUS
        "molink-server: system libuv not found; UDP relay omitted")
    endif()
  endif()
  set(UVP_UVCPP_TARGET uvcpp_prebuilt)
  set(_uvp_prefix "${MOLINK_UVCPP_PREFIX}")
else()
find_package(uvcpp 1.7.0 CONFIG QUIET)
if(uvcpp_FOUND)
  set(UVP_UVCPP_TARGET uvcpp::uvcpp)
  get_target_property(_uvp_include_dirs uvcpp::uvcpp INTERFACE_INCLUDE_DIRECTORIES)
  if(_uvp_include_dirs)
    set(_uvp_clean_includes "")
    foreach(_dir ${_uvp_include_dirs})
      if(EXISTS "${_dir}")
        list(APPEND _uvp_clean_includes "${_dir}")
      endif()
    endforeach()
    get_filename_component(_uvp_prefix "${uvcpp_DIR}/../../.." ABSOLUTE)
    if(EXISTS "${_uvp_prefix}/include")
      list(APPEND _uvp_clean_includes "${_uvp_prefix}/include")
    endif()
    set_target_properties(uvcpp::uvcpp PROPERTIES
      INTERFACE_INCLUDE_DIRECTORIES "${_uvp_clean_includes}")
  endif()
else()
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(UVCPP REQUIRED IMPORTED_TARGET "uvcpp>=1.7.0")
  set(UVP_UVCPP_TARGET PkgConfig::UVCPP)
  pkg_check_modules(UVLIB QUIET IMPORTED_TARGET libuv)
  if(UVLIB_FOUND)
    set(UVP_LIBUV_TARGET PkgConfig::UVLIB)
  else()
    find_library(_uvp_uv NAMES uv libuv)
    if(_uvp_uv)
      set(UVP_LIBUV_TARGET "${_uvp_uv}")
    else()
      set(MOLINK_SERVER_HAVE_UDP_RELAY 0)
      message(STATUS
        "molink-server: system libuv not found; UDP relay omitted")
    endif()
  endif()
endif()
endif()

# The admin console, accounts and security policy all live in the database;
# a libuvcpp without the DB module cannot build this server.
get_target_property(_uvp_definitions ${UVP_UVCPP_TARGET} INTERFACE_COMPILE_DEFINITIONS)
if(_uvp_definitions AND NOT "${_uvp_definitions}" MATCHES "UVCPP_DB_ENABLE=1")
  message(FATAL_ERROR
    "molink-server needs libuvcpp built with -DUVCPP_ENABLE_DB=ON "
    "(and the SQLite backend). Rebuild libuvcpp with: "
    "-DUVCPP_ENABLE_DB=ON -DUVCPP_ENABLE_DB_SQLITE=ON "
    "-DUVCPP_DB_SQLITE_FROM_SOURCE=ON")
endif()

# HTTP/3 relay needs the h3 WebSocket header shipped by libuvcpp 1.8.4+.
set(MOLINK_SERVER_HAVE_H3_WS 0)
if(_uvp_prefix AND EXISTS
   "${_uvp_prefix}/include/http3/uvcpp_h3_ws_connection.h")
  set(MOLINK_SERVER_HAVE_H3_WS 1)
endif()

# The QUIC relay needs libuvcpp built with ngtcp2. The macOS CI build of
# libuvcpp has no QUIC headers, so compile the endpoint out there.
set(MOLINK_SERVER_HAVE_QUIC 0)
if(_uvp_prefix AND EXISTS
   "${_uvp_prefix}/include/quic/uvcpp_quic_connection.h")
  set(MOLINK_SERVER_HAVE_QUIC 1)
endif()

find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)

if(MOLINK_SERVER_HAVE_UDP_RELAY)
  set(MOLINK_SERVER_UDP_SOURCE src/relay_udp.cpp)
else()
  set(MOLINK_SERVER_UDP_SOURCE src/relay_udp_stub.cpp)
endif()
if(MOLINK_SERVER_HAVE_QUIC)
  set(MOLINK_SERVER_QUIC_SOURCE src/relay_quic.cpp)
else()
  set(MOLINK_SERVER_QUIC_SOURCE src/relay_quic_stub.cpp)
endif()

add_library(molink_server_core STATIC
  src/util.cpp
  src/logging.cpp
  src/config.cpp
  src/tls.cpp
  src/db/database.cpp
  src/db/migrations.cpp
  src/db/repositories.cpp
  src/db/db_executor.cpp
  src/db/legacy_import.cpp
  src/settings.cpp
  src/settings_cache.cpp
  src/http_common.cpp
  src/device_api.cpp
  src/signaling.cpp
  src/relay.cpp
  src/tunnel.cpp
  src/tunnel_routes.cpp
  src/relay_tcp.cpp
  ${MOLINK_SERVER_QUIC_SOURCE}
  ${MOLINK_SERVER_UDP_SOURCE}
  src/relay_h3.cpp
  src/admin_api.cpp
  src/admin_ui.cpp
  src/runtime.cpp
  src/service.cpp
  src/security/ban_cache.cpp
  src/security/ip.cpp
  src/security/cn_ranges.cpp
  src/security/rate_limiter.cpp
  src/auth/password.cpp
  src/auth/auth_service.cpp
)
target_include_directories(molink_server_core PUBLIC src)
target_compile_definitions(molink_server_core PUBLIC
  MOLINK_SERVER_HAVE_H3_WS=${MOLINK_SERVER_HAVE_H3_WS}
  MOLINK_SERVER_HAVE_QUIC=${MOLINK_SERVER_HAVE_QUIC}
  MOLINK_SERVER_HAVE_UDP_RELAY=${MOLINK_SERVER_HAVE_UDP_RELAY})
target_link_libraries(molink_server_core PUBLIC
  ${UVP_UVCPP_TARGET}
  ${UVP_LIBUV_TARGET}
  OpenSSL::Crypto
  Threads::Threads
)
# libuvcpp's exported target links bare `uv`/`llhttp` names; make the prefix's
# lib directory visible even when it is not a default linker path (macOS ARM).
if(DEFINED _uvp_prefix AND EXISTS "${_uvp_prefix}/lib")
  target_link_directories(molink_server_core PUBLIC "${_uvp_prefix}/lib")
endif()
if(WIN32)
  # windows.h must not define min/max or pull in winsock.h before winsock2.h.
  target_compile_definitions(molink_server_core PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
  # crypt32: OpenSSL's CAPI engine (linked into static libcrypto) uses the
  # Windows certificate store APIs. gdi32: part of OpenSSL's own MinGW link
  # line; harmless when unused.
  target_link_libraries(molink_server_core PUBLIC ws2_32 iphlpapi crypt32 gdi32)
endif()

add_executable(molink-server
  src/main.cpp
)
target_link_libraries(molink-server PRIVATE molink_server_core)

install(TARGETS molink-server RUNTIME DESTINATION bin)

include(CTest)
if(BUILD_TESTING)
  add_executable(molink-server-foundation-test tests/foundation_smoke.cpp)
  target_link_libraries(molink-server-foundation-test PRIVATE molink_server_core)
  add_test(NAME server-foundation COMMAND molink-server-foundation-test)

  add_executable(molink-server-unit-test tests/security_test.cpp)
  target_link_libraries(molink-server-unit-test PRIVATE molink_server_core)
  add_test(NAME server-security COMMAND molink-server-unit-test)

  add_executable(molink-server-repository-test tests/repository_test.cpp)
  target_link_libraries(molink-server-repository-test PRIVATE molink_server_core)
  add_test(NAME server-repositories COMMAND molink-server-repository-test)

  add_executable(molink-server-auth-test tests/auth_test.cpp)
  target_link_libraries(molink-server-auth-test PRIVATE molink_server_core)
  add_test(NAME server-auth COMMAND molink-server-auth-test)

  add_executable(molink-server-signaling-test tests/signaling_test.cpp)
  target_link_libraries(molink-server-signaling-test PRIVATE molink_server_core)
  add_test(NAME server-signaling COMMAND molink-server-signaling-test)

  add_executable(molink-server-device-public-test tests/device_public_test.cpp)
  target_link_libraries(molink-server-device-public-test PRIVATE molink_server_core)
  add_test(NAME server-device-public-hit COMMAND molink-server-device-public-test hit)
  add_test(NAME server-device-public-privacy COMMAND molink-server-device-public-test privacy)
  add_test(NAME server-device-public-missing COMMAND molink-server-device-public-test missing)
  add_test(NAME server-device-public-offline COMMAND molink-server-device-public-test offline)
  add_test(NAME server-device-public-rate-limit COMMAND molink-server-device-public-test rate-limit)

  add_executable(molink-server-device-conflict-test tests/device_conflict_test.cpp)
  target_link_libraries(molink-server-device-conflict-test PRIVATE molink_server_core)
  add_test(NAME server-device-conflict COMMAND molink-server-device-conflict-test conflict)
  add_test(NAME server-device-conflict-egress COMMAND molink-server-device-conflict-test egress)
  add_test(NAME server-device-conflict-no-lan COMMAND molink-server-device-conflict-test no-lan)
endif()

# libuvcpp's shared library needs libllhttp from its own directory and carries
# no RUNPATH of its own; keep an inherited legacy RPATH. The development build
# also points at the libuvcpp prefix so the tests run without LD_LIBRARY_PATH.
if(UNIX AND NOT APPLE)
  set(_uvp_rpath "$ORIGIN:$ORIGIN/../lib")
  if(DEFINED _uvp_prefix AND EXISTS "${_uvp_prefix}/lib")
    string(APPEND _uvp_rpath ":${_uvp_prefix}/lib")
  endif()
  foreach(_exe molink-server molink-server-foundation-test
          molink-server-unit-test molink-server-repository-test
          molink-server-auth-test molink-server-signaling-test
          molink-server-device-public-test
          molink-server-device-conflict-test)
    if(TARGET ${_exe})
      target_link_options(${_exe} PRIVATE "LINKER:--disable-new-dtags"
                                           "LINKER:-rpath,${_uvp_rpath}")
      set_target_properties(${_exe} PROPERTIES
        BUILD_RPATH "${_uvp_rpath}"
        INSTALL_RPATH "$ORIGIN:$ORIGIN/../lib")
    endif()
  endforeach()
endif()
