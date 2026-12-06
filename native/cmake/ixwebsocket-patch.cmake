# Patch a build-local copy of the exact pinned IX source.
set(output "${source}/ixwebsocket/${file_name}")
file(SHA256 "${input}" input_hash)
if(NOT input_hash STREQUAL original_hash AND NOT input_hash STREQUAL patched_hash)
  message(FATAL_ERROR "Unexpected IXWebSocket source before applying ${patch_file}")
endif()
if(EXISTS "${output}")
  file(SHA256 "${output}" current_hash)
  if(current_hash STREQUAL patched_hash)
    return()
  endif()
endif()

configure_file("${input}" "${output}" COPYONLY)
if(input_hash STREQUAL patched_hash)
  return()
endif()
execute_process(
  COMMAND "${patch_program}" -p1 -i "${patch_file}"
  WORKING_DIRECTORY "${source}"
  RESULT_VARIABLE patch_result)
file(SHA256 "${output}" current_hash)
if(NOT patch_result STREQUAL "0" OR NOT current_hash STREQUAL patched_hash)
  message(FATAL_ERROR "Could not apply the pinned IXWebSocket patch ${patch_file}")
endif()
