cmake_minimum_required(VERSION 3.22)
# Sample Library Dudu - standalone companion app (library-* branches only). Builds against the pinned Sampler Dudu core
# (../core, read-only, byte-checked against the trial pin by CI) and the pinned JUCE 9.0.6 tree. Nothing here is linked
# into the VST3, and the sampler's own CMakeLists.txt is untouched.
project(SampleLibraryDudu VERSION 0.0.1 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(SLD_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
set(JUCE_DIR "${SLD_REPO_ROOT}/JUCE" CACHE PATH "Pinned JUCE source tree")
option(SLD_WITH_JUCE "Build JUCE-based targets (app, interop host)" ON)
set(SLD_SANITIZE "" CACHE STRING "address;undefined (GCC/Clang only)")

if(MSVC)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  add_compile_options(/W4 /permissive- /utf-8)
else()
  add_compile_options(-Wall -Wextra)
endif()
if(SLD_SANITIZE AND NOT MSVC)
  string(REPLACE ";" "," SLD_SAN "${SLD_SANITIZE}")
  add_compile_options(-fsanitize=${SLD_SAN} -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
  add_link_options(-fsanitize=${SLD_SAN})
endif()

# ---- JUCE-free safety core of the library (filesystem boundary etc.)
add_library(sld_safety STATIC
  src/fs/SafeWriter.cpp
  ${SLD_REPO_ROOT}/core/src/Sha256.cpp)
target_include_directories(sld_safety PUBLIC src ${SLD_REPO_ROOT}/core/include)

enable_testing()
add_executable(sld_tests tests/TMain.cpp tests/test_safewriter.cpp)
target_include_directories(sld_tests PRIVATE tests)
target_link_libraries(sld_tests PRIVATE sld_safety)
add_test(NAME sld_tests COMMAND sld_tests --results sld_tests.jsonl)
