# The finished library, as players get it, must not have the test build's addresses (src/dev_site.hpp):
#   cmake -DLIBRARY=<yougame_online.dll, libyougame_online.so or .dylib> -P dev_site_absent.cmake
# It asks for no build option on purpose: a library made with YOUGAME_DEV_SITE fails here, however it came about.
if(NOT LIBRARY OR NOT EXISTS "${LIBRARY}" OR IS_DIRECTORY "${LIBRARY}")
  message(FATAL_ERROR "Name the finished library with -DLIBRARY=<file>: '${LIBRARY}'")
endif()
# A wrong or packed file must not pass.
file(STRINGS "${LIBRARY}" ours REGEX "yougame_online_match" LIMIT_COUNT 1)
if(NOT ours)
  message(FATAL_ERROR "This isn't the YouGame library: ${LIBRARY}")
endif()
file(STRINGS "${LIBRARY}" found REGEX "127\\.0\\.0\\.1:32[24]1")
if(found)
  message(FATAL_ERROR "This library reaches a site on the player's own computer: ${LIBRARY}")
endif()
message(STATUS "No test build addresses: ${LIBRARY}")
