cmake_minimum_required(VERSION 3.25)
project(chart-experiment3 VERSION 0.1.0
    DESCRIPTION "Vulkan chartplotter for NOAA electronic navigational charts"
    HOMEPAGE_URL "https://github.com/bareboat-necessities/chart-experiment3"
    LANGUAGES CXX)

# A plain `cmake -B build` should still produce an optimised chartplotter.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

include(CTest)
include(GNUInstallDirs)
include(FetchContent)
find_package(PkgConfig REQUIRED)
find_package(Vulkan REQUIRED)
find_package(OpenSSL REQUIRED COMPONENTS Crypto)
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)
find_program(GLSLANG_VALIDATOR glslangValidator REQUIRED)
pkg_check_modules(CHART_DATA REQUIRED IMPORTED_TARGET
    gdal>=3.6 geos>=3.10 libcurl>=7.68 libarchive libxml-2.0 cairo libpng)
pkg_check_modules(SDL REQUIRED IMPORTED_TARGET sdl2>=2.0.18)
pkg_check_modules(CATALOGUE REQUIRED IMPORTED_TARGET librsvg-2.0 lua5.4)

# Compile the Chart 1-tested portrayal engine directly from its reviewed revision.
# Experiment 3 owns the Web Mercator tiles, cache, settings and Vulkan renderer.
set(PORTRAYAL_REVISION 6903c1394c865ce932f063c7910ad3a4119e151c)
FetchContent_Declare(experiment2
    GIT_REPOSITORY https://github.com/bareboat-necessities/chart-experiment2.git
    GIT_TAG "${PORTRAYAL_REVISION}"
    SOURCE_SUBDIR cmake/portrayal-source-only)
FetchContent_MakeAvailable(experiment2)
set(PORTRAYAL_SOURCE "${experiment2_SOURCE_DIR}/src")

# Share Experiment 1's raster sampler without building its standalone viewer.
set(RELIEF_REVISION 489b427865371f9c1820612bcf28a2e395e89482)
FetchContent_Declare(experiment1
    GIT_REPOSITORY https://github.com/bareboat-necessities/chart-experiment1.git
    GIT_TAG "${RELIEF_REVISION}"
    SOURCE_SUBDIR cmake/relief-source-only)
FetchContent_MakeAvailable(experiment1)
set(RELIEF_SOURCE "${experiment1_SOURCE_DIR}/src")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
add_compile_options(-Wall -Wextra -Wpedantic)

set(SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/shaders")
foreach(SHADER chart.vert chart.frag raster.vert raster.frag relief.vert relief.frag)
    string(REPLACE "." "_" SYMBOL "${SHADER}")
    set(SPV "${SHADER_DIR}/${SHADER}.spv")
    set(HEADER "${SHADER_DIR}/${SYMBOL}_spv.hpp")
    set(INPUT "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${SHADER}")
    add_custom_command(
        OUTPUT "${HEADER}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${SHADER_DIR}"
        COMMAND "${GLSLANG_VALIDATOR}" -V --target-env vulkan1.0 -o "${SPV}" "${INPUT}"
        COMMAND "${CMAKE_COMMAND}" "-DINPUT=${SPV}" "-DOUTPUT=${HEADER}"
            "-DSYMBOL=${SYMBOL}_spv" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_spirv.cmake"
        DEPENDS "${INPUT}" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_spirv.cmake"
        BYPRODUCTS "${SPV}"
        VERBATIM)
    list(APPEND SHADER_HEADERS "${HEADER}")
endforeach()

add_library(chart-data STATIC
    "${PORTRAYAL_SOURCE}/enc.cpp" "${PORTRAYAL_SOURCE}/safety_edges.cpp"
    "${PORTRAYAL_SOURCE}/point_portrayal.cpp" "${PORTRAYAL_SOURCE}/portrayal.cpp"
    "${PORTRAYAL_SOURCE}/chart1_patterns.cpp" "${PORTRAYAL_SOURCE}/chart1_instructions.cpp"
    "${PORTRAYAL_SOURCE}/palette.cpp" "${PORTRAYAL_SOURCE}/portrayal_dates.cpp"
    "${PORTRAYAL_SOURCE}/download.cpp" "${PORTRAYAL_SOURCE}/feature_info.cpp"
    "${RELIEF_SOURCE}/elevation_raster.cpp" "${RELIEF_SOURCE}/terrain.cpp" "${RELIEF_SOURCE}/enc_features.cpp"
    src/catalogue.cpp
    src/cache.cpp src/enc.cpp src/enc_signals.cpp src/enc_text.cpp src/noaa.cpp src/noaa_catalog.cpp src/noaa_raster.cpp
    src/navigation.cpp src/charts.cpp src/png_snapshot.cpp src/enc_relief.cpp src/relief_loader.cpp src/relief_mesh.cpp
    src/relief_coast.cpp
    src/gdal_registration.cpp src/preparation_pool.cpp)
target_include_directories(chart-data PUBLIC src "${PORTRAYAL_SOURCE}" PRIVATE "${RELIEF_SOURCE}")
set_source_files_properties(src/catalogue.cpp PROPERTIES COMPILE_DEFINITIONS
    "EXPERIMENT2_ENC_HEADER=\"${PORTRAYAL_SOURCE}/enc.hpp\"")
# These pinned sources still register GDAL on each call. Use the same one-time
# registration as the local preparation code when compiling them for this app.
set_source_files_properties("${PORTRAYAL_SOURCE}/enc.cpp" "${RELIEF_SOURCE}/elevation_raster.cpp"
    "${RELIEF_SOURCE}/terrain.cpp" PROPERTIES COMPILE_DEFINITIONS "GDALAllRegister=chartRegisterGdalDrivers")
target_link_libraries(chart-data PRIVATE PkgConfig::CHART_DATA PkgConfig::CATALOGUE OpenSSL::Crypto Threads::Threads ZLIB::ZLIB)

# Bump the mesh generation when the stored format, projection or portrayal changes.
set(CACHE_VERSION "s57-catalogue-2-${PORTRAYAL_REVISION}")
target_compile_definitions(chart-data PRIVATE "CHART_CACHE_VERSION=\"${CACHE_VERSION}\"")
# Bump the relief mesh generation when relief sampling or meshing changes.
target_compile_definitions(chart-data PRIVATE "RELIEF_MESH_VERSION=\"relief-mesh-1-${RELIEF_REVISION}\"")

add_library(chart-renderer STATIC src/renderer.cpp ${SHADER_HEADERS})
target_include_directories(chart-renderer PRIVATE "${SHADER_DIR}")
target_link_libraries(chart-renderer PUBLIC chart-data Threads::Threads Vulkan::Vulkan PkgConfig::SDL)

add_executable(chartplotter src/main.cpp src/background_loader.cpp src/noaa_view_loader.cpp)
target_link_libraries(chartplotter PRIVATE chart-renderer)

install(TARGETS chartplotter RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

set(CPACK_GENERATOR DEB)
set(CPACK_PACKAGE_CONTACT "Bareboat Necessities <mgrouch@users.noreply.github.com>")
set(CPACK_PACKAGING_INSTALL_PREFIX "/usr")
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_DEBIAN_PACKAGE_SECTION science)
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_PACKAGE_DEPENDS "ca-certificates, fonts-dejavu-core")
set(CPACK_DEBIAN_PACKAGE_RECOMMENDS "mesa-vulkan-drivers")
include(CPack)

if(BUILD_TESTING)
    add_executable(chart-tests tests/chart_tests.cpp)
    target_link_libraries(chart-tests PRIVATE chart-data)
    add_test(NAME chart-tests COMMAND chart-tests)
    add_executable(enc-signals-tests tests/enc_signals_tests.cpp)
    target_link_libraries(enc-signals-tests PRIVATE chart-data PkgConfig::CHART_DATA)
    add_test(NAME enc-signals-tests COMMAND enc-signals-tests)
    add_executable(relief-tests tests/relief_tests.cpp)
    target_link_libraries(relief-tests PRIVATE chart-data PkgConfig::CHART_DATA)
    add_test(NAME relief-tests COMMAND relief-tests)
    add_executable(relief-render-tests tests/relief_render_tests.cpp)
    target_link_libraries(relief-render-tests PRIVATE chart-renderer)
    add_executable(preparation-pool-tests tests/preparation_pool_tests.cpp)
    target_link_libraries(preparation-pool-tests PRIVATE chart-data Threads::Threads)
    add_test(NAME preparation-pool-tests COMMAND preparation-pool-tests)
    set_tests_properties(preparation-pool-tests PROPERTIES TIMEOUT 15)
endif()
