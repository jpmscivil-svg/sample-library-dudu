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
# SQLite (public domain), provenance-checked against sqlite.org by CI (see third_party/sqlite/README.md)
add_library(sld_sqlite STATIC third_party/sqlite/sqlite3.c)
target_include_directories(sld_sqlite PUBLIC third_party/sqlite)
target_compile_definitions(sld_sqlite PUBLIC SQLITE_THREADSAFE=2 SQLITE_OMIT_LOAD_EXTENSION SQLITE_DEFAULT_FOREIGN_KEYS=1
  SQLITE_TEMP_STORE=3 SQLITE_SECURE_DELETE SQLITE_DQS=0 SQLITE_DEFAULT_WAL_SYNCHRONOUS=2)
if(MSVC)
  target_compile_options(sld_sqlite PRIVATE /W0)
else()
  target_compile_options(sld_sqlite PRIVATE -w)
  find_package(Threads REQUIRED)
  target_link_libraries(sld_sqlite PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
endif()

add_library(sld_safety STATIC
  src/fs/SafeWriter.cpp
  src/store/Db.cpp
  src/store/Stores.cpp
  src/util/MiniJson.cpp
  ${SLD_REPO_ROOT}/core/src/Sha256.cpp)
target_include_directories(sld_safety PUBLIC src ${SLD_REPO_ROOT}/core/include)
target_link_libraries(sld_safety PUBLIC sld_sqlite)

enable_testing()
add_executable(sld_tests tests/TMain.cpp tests/test_safewriter.cpp tests/test_stores.cpp)
target_include_directories(sld_tests PRIVATE tests)
target_link_libraries(sld_tests PRIVATE sld_safety)
add_test(NAME sld_tests COMMAND sld_tests --results sld_tests.jsonl)
