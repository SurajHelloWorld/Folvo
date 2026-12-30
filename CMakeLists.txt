cmake_minimum_required(VERSION 3.16)
project(folvo C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

option(FOLVO_BUILD_GTK "Build the GTK4 frontend (folvo-gui)" ON)
option(FOLVO_BUILD_QT  "Build the Qt 6 Quick/QML frontend (folvo-qt)" ON)

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)

pkg_check_modules(MUPDF REQUIRED mupdf)
pkg_check_modules(TESSERACT REQUIRED tesseract)
pkg_check_modules(HARFBUZZ REQUIRED harfbuzz)

# ── libfolvo: Folvo Core rendering & PDF engine (UI-agnostic) ────
add_library(folvo_core STATIC
    src/core/fv_locks.c
    src/core/fv_cache.c
    src/core/fv_doc.c
    src/core/fv_layers.c
    src/core/fv_render.c
    src/core/fv_session.c
    src/core/fv_text.c
    src/core/fv_ocr.c
    src/core/fv_annot.c
    src/core/fv_edit.c
    src/core/fv_state.c
)
set_target_properties(folvo_core PROPERTIES OUTPUT_NAME folvo)

target_include_directories(folvo_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${MUPDF_INCLUDE_DIRS}
    ${TESSERACT_INCLUDE_DIRS}
)

target_compile_options(folvo_core PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)

include(CheckCSourceCompiles)
set(CMAKE_REQUIRED_INCLUDES ${MUPDF_INCLUDE_DIRS})
set(_FOLVO_OLD_TRY_COMPILE_TYPE ${CMAKE_TRY_COMPILE_TARGET_TYPE})
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
check_c_source_compiles("
#include <mupdf/fitz.h>
#include <mupdf/pdf.h>
int main(void) {
    fz_context *ctx = NULL;
    pdf_document *doc = NULL;
    int pages[1] = {0};
    pdf_rearrange_pages(ctx, doc, 1, pages, (pdf_clean_options_structure)0);
    return 0;
}
" FOLVO_MUPDF_REARRANGE_5ARGS)
set(CMAKE_TRY_COMPILE_TARGET_TYPE ${_FOLVO_OLD_TRY_COMPILE_TYPE})
unset(_FOLVO_OLD_TRY_COMPILE_TYPE)
unset(CMAKE_REQUIRED_INCLUDES)

if(FOLVO_MUPDF_REARRANGE_5ARGS)
    target_compile_definitions(folvo_core PRIVATE FOLVO_MUPDF_REARRANGE_5ARGS=1)
endif()

find_library(MUPDF_SHARED_LIB NAMES libmupdf.so HINTS ${MUPDF_LIBRARY_DIRS})
if(MUPDF_SHARED_LIB)
    set(FOLVO_MUPDF_LIBS ${MUPDF_LIBRARIES})
else()
    set(FOLVO_MUPDF_LIBS ${MUPDF_STATIC_LIBRARIES})
endif()

target_link_libraries(folvo_core PUBLIC
    ${FOLVO_MUPDF_LIBS}
    ${HARFBUZZ_LIBRARIES}
    ${TESSERACT_LIBRARIES}
    Threads::Threads
    m
)
target_link_directories(folvo_core PUBLIC
    ${MUPDF_LIBRARY_DIRS}
    ${MUPDF_STATIC_LIBRARY_DIRS}
    ${TESSERACT_LIBRARY_DIRS}
)

# ── folvo: CLI inspector, editor, OCR, and benchmark tool ────────
add_executable(folvo src/cli/main.c)
target_compile_options(folvo PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(folvo PRIVATE folvo_core)

# ── folvo-gui: Folvo desktop PDF reader (GTK4) ───────────────────
if(FOLVO_BUILD_GTK)
    pkg_check_modules(GTK4 REQUIRED gtk4)
    add_executable(folvo-gui src/ui/main.c)
    target_include_directories(folvo-gui PRIVATE ${GTK4_INCLUDE_DIRS})
    target_compile_options(folvo-gui PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
    target_link_libraries(folvo-gui PRIVATE folvo_core ${GTK4_LIBRARIES})
    target_link_directories(folvo-gui PRIVATE ${GTK4_LIBRARY_DIRS})
endif()

# ── folvo-qt: Folvo desktop PDF reader (Qt 6 Quick/QML GPU) ──────
if(FOLVO_BUILD_QT)
    find_package(Qt6 COMPONENTS Quick QuickControls2 QUIET)
    if(Qt6_FOUND)
        add_executable(folvo-qt
            src/qt/main.cpp
            src/qt/PdfViewItem.cpp
            src/qt/PdfViewItem.h
            src/qt/qml.qrc
        )
        set_target_properties(folvo-qt PROPERTIES
            AUTOMOC ON
            AUTORCC ON
            CXX_STANDARD 17
            CXX_STANDARD_REQUIRED ON
        )
        execute_process(
            COMMAND git rev-parse --short HEAD
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
            OUTPUT_VARIABLE FOLVO_GIT_COMMIT
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
        )
        if(NOT FOLVO_GIT_COMMIT)
            set(FOLVO_GIT_COMMIT "unknown")
        endif()
        set(FOLVO_RPM_RELEASE "6.1")
        string(TIMESTAMP FOLVO_BUILD_TIME "%Y%m%d%H%M%S" UTC)
        set(FOLVO_BUILD_ID "folvo-0.1.0-${FOLVO_RPM_RELEASE}-${FOLVO_GIT_COMMIT}-${FOLVO_BUILD_TIME}")
        target_compile_definitions(folvo-qt PRIVATE
            FOLVO_GIT_COMMIT="${FOLVO_GIT_COMMIT}"
            FOLVO_BUILD_ID="${FOLVO_BUILD_ID}"
            FOLVO_RPM_RELEASE="${FOLVO_RPM_RELEASE}"
        )
        target_compile_options(folvo-qt PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
        target_link_libraries(folvo-qt PRIVATE
            folvo_core
            Qt6::Quick
            Qt6::QuickControls2
        )
    else()
        message(STATUS "Qt6 Quick/QuickControls2 not found; skipping folvo-qt")
    endif()
endif()

# ── Tests & Deterministic Benchmarks ─────────────────────────────
add_executable(test_core tests/test_core.c)
target_compile_options(test_core PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(test_core PRIVATE folvo_core)

add_executable(bench_layers tests/bench_layers.c)
target_compile_options(bench_layers PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(bench_layers PRIVATE folvo_core)

add_executable(bench_pan tests/bench_pan.c)
target_compile_options(bench_pan PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(bench_pan PRIVATE folvo_core)
