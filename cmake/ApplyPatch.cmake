# Applies PATCH to the git checkout in the current directory. FetchContent repeats its
# patch step whenever CMake configures again, so an applied patch is left alone and an
# older version of it is replaced.
find_package(Git REQUIRED)
set(GIT_APPLY ${GIT_EXECUTABLE} apply --ignore-whitespace)

execute_process(COMMAND ${GIT_APPLY} --reverse --check ${PATCH}
  RESULT_VARIABLE not_applied OUTPUT_QUIET ERROR_QUIET)
if(not_applied)
  execute_process(COMMAND ${GIT_EXECUTABLE} checkout -- .)
  execute_process(COMMAND ${GIT_APPLY} ${PATCH} RESULT_VARIABLE failed)
  if(failed)
    message(FATAL_ERROR "Cannot apply ${PATCH}")
  endif()
endif()
