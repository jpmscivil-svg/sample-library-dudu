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
  add_compile_options(-fsanitize=${SLD_SAN} -fno-omit-frame-pointer -fno-sanitize-recover=all)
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
  src/scan/Scanner.cpp
  src/scan/WorkerIdentifier.cpp
  src/scan/Follow.cpp
  src/scan/ApplyRunner.cpp
  src/audition/Audition.cpp
  src/store/Db.cpp
  src/store/Stores.cpp
  src/util/MiniJson.cpp
  src/util/Platform.cpp
  src/worker/Ipc.cpp
  src/worker/Preflight.cpp
  src/worker/WorkerHost.cpp
  src/worker/Dispatcher.cpp
  src/facts/ExactFacts.cpp
  src/organise/Roles.cpp
  src/organise/Rule.cpp
  src/organise/Group.cpp
  app/AppModel.cpp
  app/AsyncCount.cpp
  app/Organise.cpp
  app/Health.cpp
  app/Similarity.cpp
  src/similarity/Descriptor.cpp
  app/SavedRoots.cpp
  app/Diagnose.cpp
  ${SLD_REPO_ROOT}/core/src/Sha256.cpp)
target_include_directories(sld_safety PUBLIC src app ${SLD_REPO_ROOT}/core/include)
target_link_libraries(sld_safety PUBLIC sld_sqlite)

if(WIN32)
  target_link_libraries(sld_safety PUBLIC advapi32)
endif()

if(SLD_WITH_JUCE)
  if(NOT EXISTS "${JUCE_DIR}/CMakeLists.txt")
    message(FATAL_ERROR "SLD_WITH_JUCE is ON but JUCE was not found at ${JUCE_DIR}")
  endif()
  add_subdirectory(${JUCE_DIR} juce)
  # The pinned Sampler Dudu core, compiled read-only from ../core (Sha256 is already in sld_safety).
  add_library(sld_core INTERFACE)
  target_include_directories(sld_core INTERFACE ${SLD_REPO_ROOT}/core/include)
  set(SLD_CORE_SRC Md5 Kit Audio Interp Engine Dsp Presets Render SrcAvx)
  foreach(f ${SLD_CORE_SRC})
    target_sources(sld_core INTERFACE ${SLD_REPO_ROOT}/core/src/${f}.cpp)
  endforeach()
  if(MSVC)
    set(SLD_AVX_FLAG /arch:AVX)
  else()
    set(SLD_AVX_FLAG -mavx)
  endif()
  set_source_files_properties(${SLD_REPO_ROOT}/core/src/SrcAvx.cpp PROPERTIES COMPILE_OPTIONS "${SLD_AVX_FLAG}")
  target_compile_definitions(sld_core INTERFACE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_DISPLAY_SPLASH_SCREEN=0
    JUCE_VST3_CAN_REPLACE_VST2=0 SD_VERSION_STRING="0.2.3" JUCE_STANDALONE_APPLICATION=1)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(sld_core INTERFACE -ffp-contract=off)
  endif()
  target_link_libraries(sld_core INTERFACE juce::juce_audio_formats juce::juce_audio_basics juce::juce_core)

  # The product exe. Workers are this exe with --worker <role>; the JUCE build adds the "fingerprint" op (PcmId).
  juce_add_gui_app(SampleLibraryDudu PRODUCT_NAME "SampleLibraryDudu" COMPANY_NAME "Dudu" VERSION 0.0.2)
  target_sources(SampleLibraryDudu PRIVATE app/Main.cpp src/worker/WorkerMain.cpp src/kit/Export.cpp src/kit/Draft.cpp src/kit/Preview.cpp src/kit/Plan.cpp)
  target_include_directories(SampleLibraryDudu PRIVATE app)
  target_compile_definitions(SampleLibraryDudu PRIVATE SLD_WORKER_JUCE=1 JUCE_USE_CURL=0 JUCE_WEB_BROWSER=0 JUCE_APPLICATION_NAME_STRING="Sample Library Dudu"
    JUCE_APPLICATION_VERSION_STRING="0.0.2")
  target_link_libraries(SampleLibraryDudu PRIVATE sld_safety sld_core juce::juce_gui_basics juce::juce_graphics juce::juce_events juce::juce_audio_devices
    juce::juce_recommended_config_flags)
  if(WIN32)
    target_link_libraries(SampleLibraryDudu PRIVATE shell32)
  endif()
  if(UNIX AND NOT APPLE)
    # Linux is CI-only (the product targets Windows): no audio backend, so no ALSA/JACK build dependency. The shell
    # reports "no audio device"; audition decode and the player are tested without a device.
    target_compile_definitions(SampleLibraryDudu PRIVATE JUCE_ALSA=0 JUCE_JACK=0)
  endif()
  # C-4: no network code in the product exe. JUCE compiles each module as one translation unit, so unreferenced code
  # (juce_core's sockets / WinINet URL streams) is only dropped with function-level linking + dead-code removal.
  if(MSVC)
    target_compile_options(SampleLibraryDudu PRIVATE /Gy /Gw)
    target_link_options(SampleLibraryDudu PRIVATE /OPT:REF /OPT:ICF)
  else()
    target_compile_options(SampleLibraryDudu PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(SampleLibraryDudu PRIVATE -Wl,--gc-sections)
  endif()

  # JUCE-side tests: assets, validator, exports, T-ASSET-1; interop T-L04a/b with the pinned VST3 binary (Windows).
  juce_add_console_app(sld_juce_tests PRODUCT_NAME "sld_juce_tests")
  target_sources(sld_juce_tests PRIVATE tests/TMain.cpp tests/juce/JuceUtil.cpp tests/juce/test_export.cpp tests/juce/test_interop.cpp tests/juce/test_scan_worker.cpp tests/juce/test_scan_facts.cpp tests/juce/test_scan_corpus.cpp tests/juce/test_audition.cpp tests/juce/test_scan_mutation.cpp tests/juce/test_public_corpus.cpp tests/juce/test_worker_memory.cpp tests/juce/test_review_r11_juce.cpp tests/juce/test_review_r20_juce.cpp tests/Corpus.cpp
    tests/juce/test_facts_worker.cpp tests/juce/test_l0c_kit.cpp tests/juce/test_l0c_preview.cpp tests/juce/test_l0c_facts.cpp tests/juce/test_l0c_plan.cpp tests/juce/test_l0d_similarity_juce.cpp tests/juce/test_review_b2_juce.cpp tests/juce/test_review_b3_juce.cpp tests/juce/test_review_b4_juce.cpp tests/juce/test_review_b5_juce.cpp tests/juce/test_g2a_shutdown.cpp tests/juce/test_g2a_count.cpp src/kit/Export.cpp src/kit/Draft.cpp src/kit/Preview.cpp src/kit/Plan.cpp)
  target_include_directories(sld_juce_tests PRIVATE tests tests/juce)
  add_dependencies(sld_juce_tests SampleLibraryDudu)
  target_compile_definitions(sld_juce_tests PRIVATE SLD_PRODUCT_EXE="$<TARGET_FILE:SampleLibraryDudu>")
  target_link_libraries(sld_juce_tests PRIVATE sld_safety sld_core juce::juce_recommended_config_flags)
  # Full library session for the file-write / socket monitors (tools/write_monitor.py).
  juce_add_console_app(sld_fullrun PRODUCT_NAME "sld_fullrun")
  target_sources(sld_fullrun PRIVATE tests/fullrun/FullRun.cpp tests/fullrun/N19B.cpp src/kit/Export.cpp src/kit/Draft.cpp src/kit/Preview.cpp src/kit/Plan.cpp)
  target_link_libraries(sld_fullrun PRIVATE sld_safety sld_core juce::juce_recommended_config_flags)
  if(WIN32)
    target_compile_definitions(sld_juce_tests PRIVATE SLD_VST3_HOST=1 JUCE_PLUGINHOST_VST3=1 JUCE_PLUGINHOST_AU=0 JUCE_PLUGINHOST_LADSPA=0
      JUCE_PLUGINHOST_LV2=0 JUCE_USE_CURL=0)
    target_link_libraries(sld_juce_tests PRIVATE juce::juce_audio_processors juce::juce_events juce::juce_gui_basics)
  else()
    target_compile_definitions(sld_juce_tests PRIVATE SLD_VST3_HOST=0)
  endif()
else()
  # JUCE-free product exe (sanitizer CI): no fingerprint op.
  add_executable(SampleLibraryDudu app/MainStub.cpp src/worker/WorkerMain.cpp)
  target_link_libraries(SampleLibraryDudu PRIVATE sld_safety)
endif()
# Test worker: the same worker code plus adversarial ops; never shipped.
add_executable(sld_testworker tests/TestWorkerMain.cpp src/worker/WorkerMain.cpp)
target_compile_definitions(sld_testworker PRIVATE SLD_WORKER_TEST_OPS=1)
target_link_libraries(sld_testworker PRIVATE sld_safety)

enable_testing()
add_executable(sld_tests tests/TMain.cpp tests/test_safewriter.cpp tests/test_stores.cpp tests/test_preflight.cpp tests/test_worker.cpp tests/test_facts.cpp tests/test_appmodel.cpp tests/test_n11.cpp tests/test_n13.cpp tests/test_n15.cpp tests/test_n17.cpp tests/test_adversarial_n16.cpp tests/test_adversarial_n18.cpp tests/test_adversarial_n18r3.cpp tests/test_adversarial_n18r4.cpp tests/test_scanner.cpp tests/test_identity.cpp tests/test_corpus.cpp tests/test_n11_trace.cpp tests/test_n19.cpp tests/test_d15.cpp tests/test_review_r1.cpp tests/test_review_r2.cpp tests/test_review_r3.cpp tests/test_review_r4.cpp tests/test_review_r5.cpp tests/test_review_r6.cpp tests/test_review_r7.cpp tests/test_review_r8.cpp tests/test_review_r9.cpp tests/test_review_r10.cpp tests/test_review_r11.cpp tests/test_review_r12.cpp tests/test_review_r13.cpp tests/test_review_r14.cpp tests/test_review_r15.cpp tests/test_review_r16.cpp tests/test_review_r17.cpp tests/test_review_r18.cpp tests/test_review_r19.cpp tests/test_review_r20.cpp tests/test_n20_bounded.cpp tests/test_review_r21.cpp tests/test_review_r22.cpp tests/test_review_r23.cpp tests/test_review_r24.cpp tests/test_review_r25.cpp tests/test_review_r26.cpp tests/test_review_r27.cpp tests/test_n22_large.cpp tests/test_n22_restart.cpp tests/test_review_r28.cpp tests/test_review_r29.cpp tests/test_review_r30.cpp tests/test_review_r31.cpp tests/test_l0c_life.cpp tests/test_l0c_backup.cpp tests/test_l0c_organise.cpp tests/test_l0c_identity.cpp tests/test_l0c_lint.cpp tests/test_l0c_group.cpp tests/test_l0c_health.cpp tests/test_l0d_similarity.cpp tests/test_l0d_settings.cpp tests/test_review_b2.cpp tests/test_review_b3.cpp tests/test_review_b4.cpp tests/test_review_b5.cpp tests/test_review_b6.cpp tests/test_review_b7.cpp tests/Corpus.cpp tests/FaultVfs.cpp)
add_dependencies(sld_tests SampleLibraryDudu sld_testworker)
target_compile_definitions(sld_tests PRIVATE SLD_PRODUCT_EXE="$<TARGET_FILE:SampleLibraryDudu>" SLD_TEST_WORKER_EXE="$<TARGET_FILE:sld_testworker>")
target_include_directories(sld_tests PRIVATE tests)
target_link_libraries(sld_tests PRIVATE sld_safety)
# L0b WP7: budget measurements on a synthetic library through the product AppModel and real workers
add_executable(sld_bench tools/bench/Bench.cpp tests/Corpus.cpp)
target_include_directories(sld_bench PRIVATE app tests)
target_link_libraries(sld_bench PRIVATE sld_safety)
if(WIN32)
  target_link_libraries(sld_bench PRIVATE psapi)
endif()
add_test(NAME sld_tests COMMAND sld_tests --results sld_tests.jsonl)
