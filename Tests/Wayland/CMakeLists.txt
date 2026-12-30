# `ipr_wayland_smoke`: IPR layer trees on a layer-shell panel and an xdg-shell window of a running
# compositor. Not a CTest: run-nested.sh starts an isolated one. Skipped where its inputs are missing.
find_program(WAYLAND_SCANNER wayland-scanner)
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(WAYLAND_CLIENT QUIET IMPORTED_TARGET wayland-client)
    pkg_get_variable(WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)
endif()
set(IPR_LAYER_SHELL_XML "${PROJECT_SOURCE_DIR}/../../Platform/Linux/protocols/wlr-layer-shell-unstable-v1.xml"
    CACHE FILEPATH "The wlr-layer-shell-unstable-v1 protocol file")
if(NOT WAYLAND_SCANNER OR NOT WAYLAND_CLIENT_FOUND OR NOT WAYLAND_PROTOCOLS_DIR OR NOT EXISTS "${IPR_LAYER_SHELL_XML}")
    message(STATUS "ipr_wayland_smoke is not built: it needs wayland-scanner, wayland-client, wayland-protocols and IPR_LAYER_SHELL_XML")
    return()
endif()

enable_language(C)
set(protocol_sources)
foreach(xml
    "${WAYLAND_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml"
    "${WAYLAND_PROTOCOLS_DIR}/stable/viewporter/viewporter.xml"
    "${WAYLAND_PROTOCOLS_DIR}/staging/fractional-scale/fractional-scale-v1.xml"
    "${IPR_LAYER_SHELL_XML}"
)
    get_filename_component(name "${xml}" NAME_WE)
    set(output "${CMAKE_CURRENT_BINARY_DIR}/${name}")
    add_custom_command(
        OUTPUT "${output}.h" "${output}.c"
        COMMAND "${WAYLAND_SCANNER}" client-header "${xml}" "${output}.h"
        COMMAND "${WAYLAND_SCANNER}" private-code "${xml}" "${output}.c"
        DEPENDS "${xml}"
        VERBATIM
    )
    list(APPEND protocol_sources "${output}.h" "${output}.c")
endforeach()

add_executable(ipr_wayland_smoke WaylandSmoke.cpp ${protocol_sources})
target_include_directories(ipr_wayland_smoke PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(ipr_wayland_smoke PRIVATE IPRVulkan PkgConfig::WAYLAND_CLIENT)
target_compile_options(ipr_wayland_smoke PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall>)
set_target_properties(ipr_wayland_smoke PROPERTIES CXX_EXTENSIONS OFF)
