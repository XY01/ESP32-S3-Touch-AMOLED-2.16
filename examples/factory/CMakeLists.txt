cmake_minimum_required(VERSION 3.16)

# Use the same Brookesia runtime as the standalone launcher example.
set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/../esp-idf/03_esp-brookesia/components/brookesia_core"
)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(amoled_216_factory)

# IDF already remaps __FILE__ in the project directory. Brookesia lives
# outside that directory, so give its log messages a stable relative path.
idf_component_get_property(core_dir brookesia_core COMPONENT_DIR)
idf_component_get_property(core_target brookesia_core COMPONENT_LIB)
target_compile_options(${core_target} PRIVATE "-fmacro-prefix-map=${core_dir}=brookesia_core")

# esp-boost 0.3.x Proto sources require C++23 on the IDF 6.1 compiler.
if(TARGET __idf_espressif__esp-boost)
    target_compile_options(__idf_espressif__esp-boost PRIVATE
        "$<$<COMPILE_LANGUAGE:CXX>:-std=gnu++23>")
endif()

# MicroLink v2.3.0 triggers GCC 15 -Werror=stringop-truncation under -O2
# (CONFIG_COMPILER_OPTIMIZATION_PERF) in intentional bounded strncpy() calls.
if(TARGET __idf_camm2325__microlink)
    target_compile_options(__idf_camm2325__microlink PRIVATE
        "-Wno-error=stringop-truncation")
endif()
