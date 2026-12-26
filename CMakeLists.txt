# ESP-IDF component when built by idf.py, host library + tests otherwise.
set(TESSER_CORE_SRCS
    src/tesser/status.cpp
    src/tesser/platform.cpp
    src/tesser/budget.cpp
    src/tesser/json_writer.cpp
    src/tesser/node.cpp
    src/tesser/call.cpp
    src/tesser/api.cpp
    src/tesser/api_resolve.cpp
    src/tesser/api_render.cpp
    src/tesser/api_patch.cpp
    src/tesser/api_writers.cpp
    src/tesser/fan_out.cpp
    src/tesser/stream_subscriber.cpp
    src/tesser/envelope.cpp
    src/tesser/json_scan.cpp
    src/tesser/line_transport.cpp
    src/tesser/datagram.cpp
    src/tesser/datagram_calls.cpp
    src/tesser/datagram_peers.cpp
    src/tesser/datagram_mounts.cpp
    src/tesser/datagram_server.cpp
    src/tesser/udp_link.cpp
    src/tesser/subscription.cpp
    src/tesser/persistence.cpp
    src/tesser/storage.cpp
    src/tesser/remote.cpp
    src/tesser/remote_relay.cpp
    src/tesser/remote_loopback.cpp
    src/tesser/remote_hooks.cpp
    src/tesser/remote_routes.cpp
    src/tesser/remote_stream.cpp
    src/tesser/remote_upstream.cpp
    src/tesser/client.cpp
    src/tesser/file.cpp
    src/tesser/upload.cpp
    src/tesser/http_checks.cpp
    src/tesser/query_options.cpp)

if(ESP_PLATFORM)
    # The UART driver moved out of "driver" in ESP-IDF 5.3.
    if(IDF_VERSION_MAJOR GREATER 5 OR (IDF_VERSION_MAJOR EQUAL 5 AND IDF_VERSION_MINOR GREATER_EQUAL 3))
        set(TESSER_UART_REQ esp_driver_uart)
    else()
        set(TESSER_UART_REQ driver)
    endif()
    # The USB-Serial-JTAG driver component appeared in ESP-IDF 5.3
    # (before that it was part of "driver", without the calls the transport
    # needs); the transport compiles to nothing there and on chips
    # without the port.
    if(IDF_VERSION_MAJOR GREATER 5 OR (IDF_VERSION_MAJOR EQUAL 5 AND IDF_VERSION_MINOR GREATER_EQUAL 3))
        set(TESSER_USJ_REQ esp_driver_usb_serial_jtag)
    else()
        set(TESSER_USJ_REQ "")
    endif()
    set(TESSER_SRCS ${TESSER_CORE_SRCS}
        src/tesser/transports/console_log.cpp
        src/tesser/transports/uart_transport.cpp
        src/tesser/transports/usb_serial_jtag_transport.cpp
        src/tesser/transports/http_server.cpp
        src/tesser/transports/http_request.cpp
        src/tesser/transports/http_websocket.cpp
        src/tesser/transports/http_streams.cpp
        src/tesser/transports/http_async.cpp
        src/tesser/transports/http_files.cpp
        src/tesser/transports/http_mdns.cpp
        src/tesser/transports/udp_transport.cpp)
    set(TESSER_REQS ${TESSER_UART_REQ} ${TESSER_USJ_REQ} esp_http_server)
    # The NowTP transport is built when a NowTP component is part of the build.
    idf_build_get_property(TESSER_BUILD_COMPONENTS BUILD_COMPONENTS)
    set(TESSER_NOWTP "")
    foreach(c ${TESSER_BUILD_COMPONENTS})
        if(c MATCHES "(^|__)nowtp$" OR c STREQUAL "NowTP")
            set(TESSER_NOWTP ${c})
        endif()
    endforeach()
    if(TESSER_NOWTP)
        list(APPEND TESSER_SRCS src/tesser/transports/nowtp_transport.cpp)
    endif()
    # HttpServer::advertise() uses mDNS when the application has the
    # espressif/mdns component.
    set(TESSER_MDNS "")
    foreach(c ${TESSER_BUILD_COMPONENTS})
        if(c MATCHES "(^|__)mdns$")
            set(TESSER_MDNS ${c})
        endif()
    endforeach()
    # The Bluetooth transport compiles to nothing unless the application
    # enables NimBLE. "bt" is always a requirement: requirements are resolved
    # before the configuration is known, and without BT it builds nothing.
    list(APPEND TESSER_SRCS src/tesser/transports/ble_transport.cpp)
    idf_component_register(
        SRCS ${TESSER_SRCS}
        INCLUDE_DIRS "src"
        REQUIRES ${TESSER_REQS}
        PRIV_REQUIRES log esp_timer lwip esp_netif nvs_flash bt)
    # These files build as one unit each: split, -Os inlines differently in
    # each, for about 1 KB of flash per group (docs/DESIGN.md section 16).
    set(TESSER_HTTP_UNIT http_server http_request http_websocket http_streams http_async http_files http_mdns)
    list(TRANSFORM TESSER_HTTP_UNIT PREPEND src/tesser/transports/)
    list(TRANSFORM TESSER_HTTP_UNIT APPEND .cpp)
    # The query's decisions live apart (host-tested and fuzzed, query_options.cpp)
    # but build with the transport that drives them: one unit, so the move costs
    # no flash.
    list(APPEND TESSER_HTTP_UNIT src/tesser/query_options.cpp)
    set_source_files_properties(${TESSER_HTTP_UNIT} PROPERTIES UNITY_GROUP http)
    set_source_files_properties(src/tesser/api.cpp src/tesser/api_resolve.cpp src/tesser/api_render.cpp
                                src/tesser/api_patch.cpp src/tesser/api_writers.cpp PROPERTIES UNITY_GROUP api)
    set_target_properties(${COMPONENT_LIB} PROPERTIES UNITY_BUILD ON UNITY_BUILD_MODE GROUP
                          UNITY_BUILD_CODE_BEFORE_INCLUDE "#define TESSER_UNITY_BUILD 1")
    if(TESSER_NOWTP)
        # Requirements are resolved before the component list is known, so
        # NowTP is linked here rather than listed in REQUIRES.
        idf_component_get_property(TESSER_NOWTP_LIB ${TESSER_NOWTP} COMPONENT_LIB)
        target_link_libraries(${COMPONENT_LIB} PUBLIC ${TESSER_NOWTP_LIB})
        target_compile_definitions(${COMPONENT_LIB} PUBLIC TESSER_HAVE_NOWTP=1)
    endif()
    if(TESSER_MDNS)
        idf_component_get_property(TESSER_MDNS_LIB ${TESSER_MDNS} COMPONENT_LIB)
        target_link_libraries(${COMPONENT_LIB} PRIVATE ${TESSER_MDNS_LIB})
        target_compile_definitions(${COMPONENT_LIB} PRIVATE TESSER_HAVE_MDNS=1)
    endif()
    return()
endif()

cmake_minimum_required(VERSION 3.16)
project(tesserapi CXX)

option(TESSER_BUILD_TESTS "Build host-side tests" ON)
option(TESSER_SANITIZE "Build tests with ASan/UBSan" ON)
option(TESSER_FUZZ "Build the libFuzzer harnesses in test/fuzz (clang)" OFF)

include(FetchContent)
FetchContent_Declare(arduinojson
    URL https://github.com/bblanchon/ArduinoJson/archive/refs/tags/v7.4.3.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP ON)
FetchContent_GetProperties(arduinojson)
if(NOT arduinojson_POPULATED)
    FetchContent_Populate(arduinojson)
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_library(tesser_core ${TESSER_CORE_SRCS})
target_include_directories(tesser_core PUBLIC src)
target_include_directories(tesser_core SYSTEM PUBLIC ${arduinojson_SOURCE_DIR}/src)
set_target_properties(tesser_core PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(tesser_core PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror -fno-exceptions -fno-rtti)
# Consumers must be built with -fno-rtti too: without this export a
# no-options consumer fails to link with
# "undefined reference to `typeinfo for tesser::Node'", which names
# neither the cause nor the option. (-fno-exceptions and the warnings
# stay PRIVATE: they are not part of the library's contract.)
target_compile_options(tesser_core INTERFACE -fno-rtti)

if(TESSER_BUILD_TESTS)
    enable_testing()
    add_executable(tesser_tests test/test_main.cpp)
    target_link_libraries(tesser_tests PRIVATE tesser_core)
    target_include_directories(tesser_tests PRIVATE test)
    set_target_properties(tesser_tests PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
    target_compile_options(tesser_tests PRIVATE -Wall -Wextra -Werror -fno-exceptions -fno-rtti)
    if(TESSER_SANITIZE)
        foreach(t tesser_core tesser_tests)
            target_compile_options(${t} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
            target_link_options(${t} PRIVATE -fsanitize=address,undefined)
        endforeach()
    endif()
    add_test(NAME tesser_tests COMMAND tesser_tests)

    # core_export_probe: a consumer that links tesser_core and sets no
    # compile options of its own (no -fno-rtti, -fno-exceptions or warnings).
    # Only the sanitizer flags tesser_core itself is built with are mirrored,
    # as for hash_probe below. If tesser_core does not export -fno-rtti this
    # fails to link with "undefined reference to `typeinfo for tesser::Node'".
    add_executable(core_export_probe test/core_export_probe.cpp)
    target_link_libraries(core_export_probe PRIVATE tesser_core)
    target_include_directories(core_export_probe PRIVATE test)
    set_target_properties(core_export_probe PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
    if(TESSER_SANITIZE)
        target_compile_options(core_export_probe PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
        target_link_options(core_export_probe PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME core_export_probe COMMAND core_export_probe)

    # Python host tests (test/test_*_timeout.py and friends) return 0/1
    # and import modules from test/, so they run as CTest cases from the
    # source root: plain `ctest` -- hence `tk check --quick` and CI's
    # host-tests job -- then exercises the guards, not just pyflakes.
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME python_e2e_timeout_check
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/test_python_e2e_timeout_check.py)
        set_tests_properties(python_e2e_timeout_check
            PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} TIMEOUT 30)
        add_test(NAME python_timeout_e2e_ws
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/test_python_timeout_e2e_ws.py)
        set_tests_properties(python_timeout_e2e_ws
            PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} TIMEOUT 30)
        # The remaining standalone Python host tests: each fakes a link
        # that dies mid-run and returns 0/1, so it registers directly
        # (no driver needed). The slowest take ~11 s on this box, hence
        # a 60 s timeout; `ctest -j` runs them in parallel.
        foreach(script
                test_arduino_staging_cache.py
                test_e2e_gateway_timeout.py
                test_e2e_nowtp_timeout.py
                test_e2e_routes_timeout.py
                test_e2e_udp_timeout.py
                test_e2e_udp_runtimeerror.py
                test_e2e_udp_call_runtimeerror.py
                test_e2e_nowtp_relay_runtimeerror.py
                test_run_files_timeout.py
                test_run_bssid_pin_backtoback.py)
            get_filename_component(stem ${script} NAME_WE)
            add_test(NAME python_${stem}
                COMMAND ${Python3_EXECUTABLE}
                        ${CMAKE_CURRENT_SOURCE_DIR}/test/${script})
            set_tests_properties(python_${stem}
                PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
                           TIMEOUT 60)
        endforeach()
    endif()

    # Timing probe for Handler::hashHex (test/tools/hash_probe.cpp): a tool,
    # not a test -- timing is machine-dependent, so no ctest case. -O2 so the
    # numbers mean something; run it from a -DTESSER_SANITIZE=OFF build.
    add_executable(hash_probe test/tools/hash_probe.cpp)
    target_link_libraries(hash_probe PRIVATE tesser_core)
    target_include_directories(hash_probe PRIVATE test)
    set_target_properties(hash_probe PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
    target_compile_options(hash_probe PRIVATE -O2 -Wall -Wextra -Werror -fno-exceptions -fno-rtti)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU")
        # gcc's -O2 false positives from ArduinoJson 7.4.3's iterator code
        # (see the host-o2 note in .github/workflows/ci.yml).
        target_compile_options(hash_probe PRIVATE -Wno-maybe-uninitialized)
    endif()
    if(TESSER_SANITIZE)
        # tesser_core is instrumented under the default configure; the probe
        # links it, so it needs the runtime too (timing runs use a
        # -DTESSER_SANITIZE=OFF build, as CI does for -O2).
        target_compile_options(hash_probe PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
        target_link_options(hash_probe PRIVATE -fsanitize=address,undefined)
    endif()
endif()

if(TESSER_FUZZ)
    add_subdirectory(test/fuzz)
endif()
