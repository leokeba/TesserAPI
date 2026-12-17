# test/ holds check.h and the shared cases (and the gitignored secrets.h).
idf_component_register(SRCS "main.cpp" "network.cpp" INCLUDE_DIRS "../..")
# Console filter for the self-test: the empty default (no definition) keeps
# every case; a non-empty value -- idf.py -DHW_TEST_FILTER=<substring> -- runs
# only the cases whose name contains it (check::run's filter, test/check.h).
set(HW_TEST_FILTER "" CACHE STRING "Run only the self-test cases whose name contains this substring")
if(HW_TEST_FILTER)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE HW_TEST_FILTER="${HW_TEST_FILTER}")
endif()
# A test's frame on the main task's 16 KB: at most 7.8 KB in use (esp32, -Og),
# so a test with its fixtures on the stack stops the build, not the board.
# Fixtures add up: one to a test. Measured on esp32 only.
if(IDF_TARGET STREQUAL "esp32")
    target_compile_options(${COMPONENT_LIB} PRIVATE -Werror=frame-larger-than=10240)
endif()
