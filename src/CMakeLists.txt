cmake_minimum_required(VERSION 3.24)
project(DlssTextureFix VERSION 1.0.0 LANGUAGES C CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/out")

set(MINHOOK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/minhook")
add_library(minhook STATIC
  "${MINHOOK_DIR}/src/buffer.c"
  "${MINHOOK_DIR}/src/hook.c"
  "${MINHOOK_DIR}/src/trampoline.c"
  "${MINHOOK_DIR}/src/hde/hde64.c")
target_include_directories(minhook PUBLIC "${MINHOOK_DIR}/include")

add_library(DlssTextureFix SHARED DlssTextureFix.cpp DlssTextureFix.rc)
target_compile_options(DlssTextureFix PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W4 /utf-8 /Zi>)
# The PDB is named without its folder, so that the DLL does not tell where it was built.
target_link_options(DlssTextureFix PRIVATE /DEBUG /OPT:REF /OPT:ICF /PDBALTPATH:%_PDB%)
target_link_libraries(DlssTextureFix PRIVATE minhook dxguid shell32 ole32 version)

add_executable(fix_test FixTest.cpp)
target_compile_options(fix_test PRIVATE /W4 /utf-8)
target_link_options(fix_test PRIVATE /INCREMENTAL:NO)
target_link_libraries(fix_test PRIVATE d3d11 d3dcompiler dxguid)
add_dependencies(fix_test DlssTextureFix)

# The mod folder as it is shipped. The PDB stays in the build folder.
set(PACKAGE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../package/SKSE/Plugins")
add_custom_command(TARGET DlssTextureFix POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory "${PACKAGE_DIR}"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:DlssTextureFix>" "${PACKAGE_DIR}")
