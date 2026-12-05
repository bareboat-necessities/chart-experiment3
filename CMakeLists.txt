cmake_minimum_required(VERSION 3.25)
project(chart-experiment3 VERSION 0.1.0 LANGUAGES CXX)

include(CTest)
include(GNUInstallDirs)
find_package(PkgConfig REQUIRED)
find_package(Vulkan REQUIRED)
find_package(OpenSSL REQUIRED COMPONENTS Crypto)
find_package(ZLIB REQUIRED)
find_program(GLSLANG_VALIDATOR glslangValidator REQUIRED)
pkg_check_modules(CHART_DATA REQUIRED IMPORTED_TARGET
    gdal>=3.6 geos>=3.10 libcurl libarchive)
pkg_check_modules(SDL REQUIRED IMPORTED_TARGET sdl2>=2.0.18)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
add_compile_options(-Wall -Wextra -Wpedantic)

set(SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/shaders")
foreach(STAGE vert frag)
    set(SPV "${SHADER_DIR}/chart.${STAGE}.spv")
    set(HEADER "${SHADER_DIR}/chart_${STAGE}_spv.hpp")
    set(INPUT "${CMAKE_CURRENT_SOURCE_DIR}/shaders/chart.${STAGE}")
    add_custom_command(
        OUTPUT "${HEADER}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${SHADER_DIR}"
        COMMAND "${GLSLANG_VALIDATOR}" -V --target-env vulkan1.0 -o "${SPV}" "${INPUT}"
        COMMAND "${CMAKE_COMMAND}" "-DINPUT=${SPV}" "-DOUTPUT=${HEADER}"
            "-DSYMBOL=chart_${STAGE}_spv" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_spirv.cmake"
        DEPENDS "${INPUT}" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_spirv.cmake"
        BYPRODUCTS "${SPV}"
        VERBATIM)
    list(APPEND SHADER_HEADERS "${HEADER}")
endforeach()

add_library(chart-data STATIC src/cache.cpp src/enc.cpp src/noaa.cpp src/navigation.cpp src/charts.cpp)
target_include_directories(chart-data PUBLIC src)
target_link_libraries(chart-data PRIVATE PkgConfig::CHART_DATA OpenSSL::Crypto ZLIB::ZLIB)

# A change to geometry, portrayal, projection or on-disk format invalidates cached meshes.
set(CACHE_INPUTS src/chart.hpp src/cache.cpp src/enc.cpp)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CACHE_INPUTS})
foreach(INPUT IN LISTS CACHE_INPUTS)
    file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/${INPUT}" INPUT_HASH)
    string(APPEND CACHE_INPUT_HASHES "${INPUT_HASH}")
endforeach()
string(SHA256 CACHE_VERSION "${CACHE_INPUT_HASHES}")
string(SUBSTRING "${CACHE_VERSION}" 0 16 CACHE_VERSION)
target_compile_definitions(chart-data PRIVATE "CHART_CACHE_VERSION=\"${CACHE_VERSION}\"")

add_executable(chartplotter src/main.cpp src/renderer.cpp ${SHADER_HEADERS})
target_include_directories(chartplotter PRIVATE "${SHADER_DIR}")
target_link_libraries(chartplotter PRIVATE chart-data Vulkan::Vulkan PkgConfig::SDL)

install(TARGETS chartplotter RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

if(BUILD_TESTING)
    add_executable(chart-tests tests/chart_tests.cpp)
    target_link_libraries(chart-tests PRIVATE chart-data)
    add_test(NAME chart-tests COMMAND chart-tests)
endif()
