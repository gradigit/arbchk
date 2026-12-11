FetchContent_Declare(ixwebsocket
  URL https://codeload.github.com/machinezone/IXWebSocket/tar.gz/3d9c87b546f2eb9ac42f4f5d213ea0f191181fe7
  URL_HASH SHA256=40f9f7a95505427aa45352119c39cb407c15a2474ac2ee778d414a89887d3ff7)
FetchContent_MakeAvailable(ixwebsocket)

find_program(ARB_IX_PATCH_EXECUTABLE patch REQUIRED)
set(ix_patched_root "${CMAKE_CURRENT_BINARY_DIR}/ixwebsocket-patched")
function(arb_patch_ix_source file_name patch_name original_hash patched_hash)
  set(ix_patch_file "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/${patch_name}")
  set(ix_source "${ixwebsocket_SOURCE_DIR}/ixwebsocket/${file_name}")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ix_patch_file}" "${ix_source}")
  execute_process(
    COMMAND "${CMAKE_COMMAND}" "-Dinput=${ix_source}" "-Dsource=${ix_patched_root}"
      "-Dfile_name=${file_name}" "-Doriginal_hash=${original_hash}" "-Dpatched_hash=${patched_hash}"
      "-Dpatch_program=${ARB_IX_PATCH_EXECUTABLE}" "-Dpatch_file=${ix_patch_file}"
      -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/ixwebsocket-patch.cmake"
    COMMAND_ERROR_IS_FATAL ANY)

  set_source_files_properties("${ix_source}" TARGET_DIRECTORY ixwebsocket
    PROPERTIES HEADER_FILE_ONLY TRUE)
  target_sources(ixwebsocket PRIVATE "${ix_patched_root}/ixwebsocket/${file_name}")
endfunction()
target_include_directories(ixwebsocket PRIVATE "${ixwebsocket_SOURCE_DIR}/ixwebsocket")

arb_patch_ix_source(IXWebSocketTransport.cpp ixwebsocket-no-redirects.patch
  556b157d19b4e8346a8e0e57b4dc3afb8cfd10da20f3227a98a4cf016bd8848b
  bfdba4e1aa2166f666e6a87d79a3bfb0bf8fb04b806a506270348219cff19778)

if(UNIX)
  arb_patch_ix_source(IXSocketConnect.cpp ixwebsocket-address-race.patch
    19c9371a6c25f2a24505f782661dd8b2558ba111df4891fc5aacc024e2312fd1
    9b83d7ca55c9dc726cdda6ed8007bc77d1fed3088fd5ca4df0bb449813b0b1df)

  if(BUILD_TESTING)
    add_executable(arb-ix-address-test "${CMAKE_CURRENT_LIST_DIR}/ixwebsocket-address-test.cpp")
    target_include_directories(arb-ix-address-test PRIVATE
      "${ix_patched_root}/ixwebsocket" "${ixwebsocket_SOURCE_DIR}/ixwebsocket")
    target_link_libraries(arb-ix-address-test PRIVATE ixwebsocket Threads::Threads)
    arb_test_warnings(arb-ix-address-test)
    add_test(NAME ix-address-fallback COMMAND arb-ix-address-test)
    set_tests_properties(ix-address-fallback PROPERTIES TIMEOUT 10)

    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_executable(arb-ix-redirect-test "${CMAKE_CURRENT_LIST_DIR}/ixwebsocket-redirect-test.cpp")
    target_link_libraries(arb-ix-redirect-test PRIVATE ixwebsocket Threads::Threads)
    arb_test_warnings(arb-ix-redirect-test)
    add_test(NAME ix-redirect-rejection COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_LIST_DIR}/../validation/ixwebsocket_redirect.py" --offline
      WORKING_DIRECTORY "$<TARGET_FILE_DIR:arb-ix-redirect-test>")
    set_tests_properties(ix-redirect-rejection PROPERTIES TIMEOUT 20)
  endif()
endif()
