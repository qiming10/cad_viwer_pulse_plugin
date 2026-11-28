cmake_minimum_required(VERSION 3.25)
if(POLICY CMP0141)
    cmake_policy(SET CMP0141 NEW)
endif()
if(NOT DEFINED CMAKE_MSVC_DEBUG_INFORMATION_FORMAT)
    set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "Embedded")
endif()
project(PulseCadPreview LANGUAGES CXX)
add_compile_definitions(UNICODE _UNICODE)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(PULSE_SDK_INCLUDE "${CMAKE_CURRENT_LIST_DIR}/third_party/pulse/sdk/native/include"
    CACHE PATH "Path to Pulse native SDK include directory")

if(NOT EXISTS "${PULSE_SDK_INCLUDE}/pulse/preview.h")
    message(FATAL_ERROR "Pulse SDK header not found at ${PULSE_SDK_INCLUDE}/pulse/preview.h")
endif()

# Place DLL, worker EXE, and test binary in the same directory so the plugin locates cad_worker.exe beside itself.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

option(PULSE_CAD_BUILD_TESTS "Build end-to-end plugin ABI & worker tests" ON)
set(PULSE_CAD_ENABLE_OCCT "AUTO" CACHE STRING "Enable OpenCASCADE for STEP/IGES/BREP (AUTO, ON, OFF)")
set_property(CACHE PULSE_CAD_ENABLE_OCCT PROPERTY STRINGS AUTO ON OFF)

set(PULSE_CAD_LOCAL_OCCT_DIR "${CMAKE_CURRENT_LIST_DIR}/third_party/occt-install/cmake")
if(NOT DEFINED OpenCASCADE_DIR AND EXISTS "${PULSE_CAD_LOCAL_OCCT_DIR}/OpenCASCADEConfig.cmake")
    set(OpenCASCADE_DIR "${PULSE_CAD_LOCAL_OCCT_DIR}" CACHE PATH "Local OpenCASCADE CMake directory")
endif()

set(PULSE_CAD_HAS_OCCT 0)
if(NOT PULSE_CAD_ENABLE_OCCT STREQUAL "OFF")
    find_package(OpenCASCADE 7.9.1 EXACT CONFIG QUIET)
    if(NOT OpenCASCADE_FOUND)
        find_package(OpenCASCADE CONFIG QUIET)
    endif()
    if(OpenCASCADE_FOUND)
        set(PULSE_CAD_HAS_OCCT 1)
        message(STATUS "OpenCASCADE found: ${OpenCASCADE_VERSION} (${OpenCASCADE_INCLUDE_DIR})")
    elseif(PULSE_CAD_ENABLE_OCCT STREQUAL "ON")
        message(FATAL_ERROR "PULSE_CAD_ENABLE_OCCT=ON but OpenCASCADE was not found. Run scripts/build_occt.ps1 or set OpenCASCADE_DIR.")
    else()
        message(WARNING "OpenCASCADE not found; building STL-only worker. Run scripts/build_occt.ps1 to install OCCT 7.9.1 locally.")
    endif()
endif()

# ---------------------------------------------------------------------------
# 1. Thin Pulse Native Plugin DLL (zero OCCT dependency, crash-isolated)
# ---------------------------------------------------------------------------
file(GLOB PULSE_PUBLIC_HEADERS CONFIGURE_DEPENDS
    "${PULSE_SDK_INCLUDE}/pulse/*.h"
    "${PULSE_SDK_INCLUDE}/pulse/*.hpp")

add_library(pulse_cad_preview SHARED
    src/plugin/plugin_entry.cpp
    src/common/ipc_protocol.h
)
set_source_files_properties(src/plugin/plugin_entry.cpp PROPERTIES OBJECT_DEPENDS "${PULSE_PUBLIC_HEADERS}")
target_include_directories(pulse_cad_preview PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/src"
    "${PULSE_SDK_INCLUDE}"
)
target_compile_options(pulse_cad_preview PRIVATE /W4 /permissive- /utf-8)
set_target_properties(pulse_cad_preview PROPERTIES
    PREFIX ""
    OUTPUT_NAME "pulse_cad_preview"
)

# ---------------------------------------------------------------------------
# 2. Isolated CAD Worker Executable (STL + OCCT STEP/IGES/BREP + D3D11)
# ---------------------------------------------------------------------------
add_executable(cad_worker WIN32
    src/worker/main.cpp
    src/worker/loaders/stl_loader.cpp
    src/worker/loaders/occt_loader.cpp
    src/worker/renderer/d3d11_renderer.cpp
)
target_include_directories(cad_worker PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/src"
    "${PULSE_SDK_INCLUDE}"
)
target_compile_definitions(cad_worker PRIVATE
    PULSE_CAD_HAS_OCCT=${PULSE_CAD_HAS_OCCT}
)
target_compile_options(cad_worker PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(cad_worker PRIVATE
    d3d11
    d2d1
    dwrite
    dxgi
    dcomp
    d3dcompiler
    comctl32
    uxtheme
    user32
    gdi32
    shell32
)

if(PULSE_CAD_HAS_OCCT)
    target_include_directories(cad_worker PRIVATE "${OpenCASCADE_INCLUDE_DIR}")
    # Support OCCT 7.9.1 modular DE targets (TKDESTEP/TKDEIGES/TKDE/TKXCAF) and legacy targets.
    set(OCCT_CORE_LIBS
        TKernel TKMath TKG2d TKG3d TKGeomBase TKBRep TKGeomAlgo TKTopAlgo
        TKShHealing TKMesh TKLCAF TKCAF TKXCAF TKCDF TKBO TKBool TKPrim
    )
    set(OCCT_LINK_LIBS "")
    foreach(lib IN LISTS OCCT_CORE_LIBS)
        if(TARGET ${lib})
            list(APPEND OCCT_LINK_LIBS ${lib})
        endif()
    endforeach()
    foreach(lib IN ITEMS TKDE TKDESTEP TKDEIGES TKSTEP TKSTEPBase TKSTEPAttr TKSTEP209 TKIGES TKXSBase TKXDESTEP TKXDEIGES)
        if(TARGET ${lib})
            list(APPEND OCCT_LINK_LIBS ${lib})
        endif()
    endforeach()
    message(STATUS "Linking OCCT libraries: ${OCCT_LINK_LIBS}")
    target_link_libraries(cad_worker PRIVATE ${OCCT_LINK_LIBS})
    target_link_options(cad_worker PRIVATE /OPT:REF /OPT:ICF)
endif()

# ---------------------------------------------------------------------------
# 3. End-to-End ABI & Isolated Worker Test
# ---------------------------------------------------------------------------
if(PULSE_CAD_BUILD_TESTS)
    enable_testing()
    add_executable(cad_preview_test
        tests/cad_preview_test.cpp
    )
    target_include_directories(cad_preview_test PRIVATE
        "${CMAKE_CURRENT_LIST_DIR}/src"
        "${PULSE_SDK_INCLUDE}"
    )
    target_compile_definitions(cad_preview_test PRIVATE
        PULSE_CAD_HAS_OCCT=${PULSE_CAD_HAS_OCCT}
    )
    target_compile_options(cad_preview_test PRIVATE /W4 /permissive- /utf-8)
    target_link_libraries(cad_preview_test PRIVATE d3d11 dxgi dcomp)
    add_dependencies(cad_preview_test pulse_cad_preview cad_worker)
    add_test(NAME cad_preview_e2e COMMAND cad_preview_test)
endif()
