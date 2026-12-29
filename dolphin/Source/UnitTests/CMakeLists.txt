enable_testing()
add_custom_target(unittests)
add_custom_command(TARGET unittests POST_BUILD COMMAND ${CMAKE_CTEST_COMMAND} "--output-on-failure")

string(APPEND CMAKE_RUNTIME_OUTPUT_DIRECTORY "/Tests")

add_executable(tests EXCLUDE_FROM_ALL UnitTestsMain.cpp StubHost.cpp)
set_target_properties(tests PROPERTIES FOLDER Tests)
target_link_libraries(tests PRIVATE fmt::fmt gtest::gtest core uicommon)
add_test(NAME tests COMMAND tests)
add_custom_command(TARGET tests POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E remove_directory "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/Sys"
  COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_SOURCE_DIR}/Data/Sys" "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/Sys"
)
add_dependencies(unittests tests)

# A program of its own: it needs the online code's one account, rooms and search untouched.
add_executable(yougame_only_test EXCLUDE_FROM_ALL UnitTestsMain.cpp StubHost.cpp
  Core/Online/YouGameOnlyTest.cpp)
target_link_libraries(yougame_only_test PRIVATE fmt::fmt gtest::gtest core uicommon)
if(BO_YOUGAME_ONLY)
  target_compile_definitions(yougame_only_test PRIVATE BO_YOUGAME_ONLY=1)
  # The Ranked offer the app makes is a header of the kit.
  target_include_directories(yougame_only_test PRIVATE $<TARGET_PROPERTY:core,INCLUDE_DIRECTORIES>)
endif()
add_test(NAME yougame_only COMMAND yougame_only_test)

macro(add_dolphin_test target)
  add_library(${target} OBJECT ${ARGN})
  target_link_libraries(${target} PUBLIC fmt::fmt gtest::gtest PRIVATE core uicommon)
  target_link_libraries(tests PRIVATE ${target})
endmacro()

add_subdirectory(Common)
add_subdirectory(Core)
add_subdirectory(InputCommon)
add_subdirectory(VideoCommon)
