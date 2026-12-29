cmake_minimum_required(VERSION 3.22.1)
project(DamzMapEditor64 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(IMGUI_DIR "${CMAKE_SOURCE_DIR}/third_party/imgui")
set(AML_DIR "${CMAKE_SOURCE_DIR}/third_party/aml")

file(READ "${CMAKE_SOURCE_DIR}/catalog/gta_sa_objects.csv" DAMZ_CATALOG_CSV)
configure_file(src/catalog_embedded.cpp.in "${CMAKE_CURRENT_BINARY_DIR}/catalog_embedded.cpp" @ONLY)

add_library(DamzMapEditor64 SHARED
    "${CMAKE_CURRENT_BINARY_DIR}/catalog_embedded.cpp"
    src/catalog.cpp
    src/map_storage.cpp
    src/editor_ui.cpp
    src/main.cpp
)

target_compile_definitions(DamzMapEditor64 PRIVATE DAMZ_EMBEDDED_CATALOG=1)

target_include_directories(DamzMapEditor64 PRIVATE
    src
    ${AML_DIR}
)

if(EXISTS "${IMGUI_DIR}/imgui.cpp")
    target_sources(DamzMapEditor64 PRIVATE
        ${IMGUI_DIR}/imgui.cpp
        ${IMGUI_DIR}/imgui_draw.cpp
        ${IMGUI_DIR}/imgui_tables.cpp
        ${IMGUI_DIR}/imgui_widgets.cpp
        ${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp
    )
    target_include_directories(DamzMapEditor64 PRIVATE
        ${IMGUI_DIR}
        ${IMGUI_DIR}/backends
    )
    target_compile_definitions(DamzMapEditor64 PRIVATE
        DAMZ_HAS_IMGUI=1
        IMGUI_IMPL_OPENGL_ES3
        IMGUI_DISABLE_DEMO_WINDOWS
    )
else()
    target_compile_definitions(DamzMapEditor64 PRIVATE
        DAMZ_HAS_IMGUI=0
    )
endif()

if(EXISTS "${AML_DIR}/mod/amlmod.h")
    target_compile_definitions(DamzMapEditor64 PRIVATE DAMZ_HAS_AML=1)
else()
    target_compile_definitions(DamzMapEditor64 PRIVATE DAMZ_HAS_AML=0)
endif()

target_link_libraries(DamzMapEditor64 PRIVATE
    android
    log
    EGL
    GLESv3
)

target_compile_options(DamzMapEditor64 PRIVATE
    -O2
    -fvisibility=hidden
    -Wall
    -Wextra
)
