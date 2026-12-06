# Patch a build-local copy of the exact pinned IX source.
set(socket_source "${source}/ixwebsocket/IXSocketConnect.cpp")
set(original_hash 19c9371a6c25f2a24505f782661dd8b2558ba111df4891fc5aacc024e2312fd1)
set(patched_hash 9b83d7ca55c9dc726cdda6ed8007bc77d1fed3088fd5ca4df0bb449813b0b1df)
file(SHA256 "${input}" input_hash)
if(NOT input_hash STREQUAL original_hash AND NOT input_hash STREQUAL patched_hash)
  message(FATAL_ERROR "Unexpected IXWebSocket source before applying the TCP address race patch")
endif()
if(EXISTS "${socket_source}")
  file(SHA256 "${socket_source}" current_hash)
  if(current_hash STREQUAL patched_hash)
    return()
  endif()
endif()

configure_file("${input}" "${socket_source}" COPYONLY)
if(input_hash STREQUAL patched_hash)
  return()
endif()
execute_process(
  COMMAND "${patch_program}" -p1 -i "${patch_file}"
  WORKING_DIRECTORY "${source}"
  RESULT_VARIABLE patch_result)
file(SHA256 "${socket_source}" current_hash)
if(NOT patch_result STREQUAL "0" OR NOT current_hash STREQUAL patched_hash)
  message(FATAL_ERROR "Could not apply the pinned IXWebSocket TCP address race patch")
endif()
