cmake_minimum_required(VERSION 3.15)
project(ExSiMiGa C)

# ---------------------------------------------------------------------------
# ExSiMiGa - Extremely Simplistic Midi Gate (CLAP)
#
# Builds a headless CLAP plugin: src/exsimiga.c + the vendored CLAP headers in
# clap/include. No external dependencies, no GUI.
#
# Output: a shared library named ExSiMiGa.clap (a .dll on Windows, .so on Linux).
# ---------------------------------------------------------------------------

add_library(ExSiMiGa MODULE src/exsimiga.c)

target_include_directories(ExSiMiGa PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/clap/include)

set_target_properties(ExSiMiGa PROPERTIES
    # CLAP plugins are named *.clap on every platform and carry no "lib" prefix.
    PREFIX ""
    OUTPUT_NAME "ExSiMiGa"
    SUFFIX ".clap"
    POSITION_INDEPENDENT_CODE ON
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    # Hide everything except the clap_entry symbol (CLAP_EXPORT overrides this).
    C_VISIBILITY_PRESET hidden)

# math lib (not needed on Windows / MSVC).
if(NOT WIN32)
    target_link_libraries(ExSiMiGa PRIVATE m)
endif()

# ---------------------------------------------------------------------------
# Install (optional). Copies the built .clap into the build tree's bin/ folder.
# ---------------------------------------------------------------------------
install(TARGETS ExSiMiGa DESTINATION bin)

# ---------------------------------------------------------------------------
# Build tips:
#
#   Linux (gcc):
#     cmake -B build -DCMAKE_BUILD_TYPE=Release
#     cmake --build build
#     # result: build/ExSiMiGa.clap  ->  copy to ~/.clap or /usr/lib/clap
#
#   Windows (MSVC, "x64 Native Tools Command Prompt"):
#     cmake -B build
#     cmake --build build --config Release
#     # result: build/Release/ExSiMiGa.clap  ->  copy to %COMMONPROGRAMFILES%\CLAP
#
#   Windows (MinGW):
#     cmake -B build -G "MinGW Makefiles"
#     cmake --build build
#
# Self-test (logic only, no audio):
#   gcc -std=c11 -I clap/include -DEXSIMIGA_SELFTEST src/exsimiga.c -o exsimiga_test -lm
#   ./exsimiga_test
# ---------------------------------------------------------------------------
