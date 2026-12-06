FetchContent_Declare(ixwebsocket
  URL https://codeload.github.com/machinezone/IXWebSocket/tar.gz/3d9c87b546f2eb9ac42f4f5d213ea0f191181fe7
  URL_HASH SHA256=40f9f7a95505427aa45352119c39cb407c15a2474ac2ee778d414a89887d3ff7)
FetchContent_MakeAvailable(ixwebsocket)

if(UNIX)
  find_program(ARB_IX_PATCH_EXECUTABLE patch REQUIRED)
  set(ix_patch_file "${CMAKE_CURRENT_LIST_DIR}/ixwebsocket-address-race.patch")
  set(ix_source "${ixwebsocket_SOURCE_DIR}/ixwebsocket/IXSocketConnect.cpp")
  set(ix_patched_root "${CMAKE_CURRENT_BINARY_DIR}/ixwebsocket-patched")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ix_patch_file}" "${ix_source}")
  execute_process(
    COMMAND "${CMAKE_COMMAND}" "-Dinput=${ix_source}" "-Dsource=${ix_patched_root}"
      "-Dpatch_program=${ARB_IX_PATCH_EXECUTABLE}" "-Dpatch_file=${ix_patch_file}"
      -P "${CMAKE_CURRENT_LIST_DIR}/ixwebsocket-patch.cmake"
    COMMAND_ERROR_IS_FATAL ANY)

  set_source_files_properties("${ix_source}" TARGET_DIRECTORY ixwebsocket
    PROPERTIES HEADER_FILE_ONLY TRUE)
  target_sources(ixwebsocket PRIVATE "${ix_patched_root}/ixwebsocket/IXSocketConnect.cpp")
  target_include_directories(ixwebsocket PRIVATE "${ixwebsocket_SOURCE_DIR}/ixwebsocket")

  if(BUILD_TESTING)
    add_executable(arb-ix-address-test "${CMAKE_CURRENT_LIST_DIR}/ixwebsocket-address-test.cpp")
    target_include_directories(arb-ix-address-test PRIVATE
      "${ix_patched_root}/ixwebsocket" "${ixwebsocket_SOURCE_DIR}/ixwebsocket")
    target_link_libraries(arb-ix-address-test PRIVATE ixwebsocket Threads::Threads)
    add_test(NAME ix-address-fallback COMMAND arb-ix-address-test)
    set_tests_properties(ix-address-fallback PROPERTIES TIMEOUT 10)
  endif()
endif()
