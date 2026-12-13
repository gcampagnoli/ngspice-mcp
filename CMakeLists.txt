cmake_minimum_required(VERSION 3.20)
# SPDX-License-Identifier: AGPL-3.0-or-later
project(ngspice_mcp VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()

option(NGSPICE_MCP_USE_SYSTEM_DEPS "Use the installed nlohmann_json instead of downloading it" OFF)
option(NGSPICE_MCP_BUILD_TESTS "Register the tests (need Python 3)" ON)

include(GNUInstallDirs)

if(NGSPICE_MCP_USE_SYSTEM_DEPS)
    find_package(nlohmann_json 3.11 REQUIRED)
else()
    include(FetchContent)
    if(POLICY CMP0135)
        cmake_policy(SET CMP0135 NEW) # extracted files get the extraction time
    endif()
    FetchContent_Declare(nlohmann_json
        URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
        URL_HASH SHA256=d6c65aca6b1ed68e7a182f4757257b107ae403032760ed6ef121c9d55e81757d)
    FetchContent_MakeAvailable(nlohmann_json)
endif()

configure_file(src/version.hpp.in ${CMAKE_CURRENT_BINARY_DIR}/generated/version.hpp @ONLY)

add_executable(ngspice-mcp
    src/main.cpp
    src/server.cpp
    src/netlist.cpp
    src/rawfile.cpp
    src/process.cpp)
target_include_directories(ngspice-mcp PRIVATE src ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_link_libraries(ngspice-mcp PRIVATE nlohmann_json::nlohmann_json)
# POSIX interfaces (fork, mkdtemp, setpgid) with CMAKE_CXX_EXTENSIONS OFF.
target_compile_definitions(ngspice-mcp PRIVATE _POSIX_C_SOURCE=200809L _DEFAULT_SOURCE)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(ngspice-mcp PRIVATE -Wall -Wextra)
endif()

install(TARGETS ngspice-mcp RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES README.md DESTINATION ${CMAKE_INSTALL_DOCDIR})

# Service definition for mcp-proxy-server: installed in its mcp-available.d, enabled with
# "mcp-proxy-services enable ngspice". It runs the installed executable, and simulate_file
# accepts the files the clients upload (proxy__upload).
option(NGSPICE_MCP_PROXY_SERVICE "Install the ngspice service of mcp-proxy-server" ON)
set(NGSPICE_MCP_PROXY_CONFDIR "${CMAKE_INSTALL_FULL_SYSCONFDIR}/mcp-proxy-server" CACHE PATH
    "Configuration directory of mcp-proxy-server")
set(NGSPICE_MCP_PROXY_UPLOAD_DIR "${CMAKE_INSTALL_FULL_LOCALSTATEDIR}/lib/mcp-proxy-server/uploads" CACHE PATH
    "Upload directory of mcp-proxy-server (--root of the service)")
if(NGSPICE_MCP_PROXY_SERVICE)
    set(NGSPICE_MCP_BINARY "${CMAKE_INSTALL_FULL_BINDIR}/ngspice-mcp")
    configure_file(etc/ngspice.json.in ${CMAKE_CURRENT_BINARY_DIR}/ngspice.json @ONLY)
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/ngspice.json
            DESTINATION ${NGSPICE_MCP_PROXY_CONFDIR}/mcp-available.d)
endif()

if(NGSPICE_MCP_BUILD_TESTS)
    enable_testing()
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        # Protocol, rawfile parser and netlist checks against a fake ngspice; the test
        # with the real ngspice runs too when it is installed.
        add_test(NAME ngspice_mcp_test
                 COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_server.py
                         $<TARGET_FILE:ngspice-mcp>)
    else()
        message(WARNING "Python 3 not found: tests disabled")
    endif()
endif()
