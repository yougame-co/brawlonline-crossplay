# One listing and site for the standalone client and the Qt package. Older
# build trees can have the generic kit's empty listing cached.
if(NOT YOUGAME_GAME_SLUG)
  set(YOUGAME_GAME_SLUG "project-rollback" CACHE STRING "YouGame listing for Brawl Online" FORCE)
elseif(NOT YOUGAME_GAME_SLUG MATCHES "^[a-z0-9-]+$")
  message(FATAL_ERROR "Invalid YouGame listing slug")
endif()
option(YOUGAME_STAGING "Connect standalone launches to YouGame staging" OFF)

# stamp-version.sh stamps this header.
set(bo_user_h "${CMAKE_SOURCE_DIR}/../core/include/BrawlOnline/Online/User.h")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${bo_user_h}")
file(STRINGS "${bo_user_h}" bo_version_line REGEX "^constexpr char APP_VERSION\\[\\] = \"[0-9]")
string(REGEX MATCH "[0-9]+[.][0-9]+[.][0-9]+" bo_version "${bo_version_line}")
if(NOT bo_version)
  message(FATAL_ERROR "Missing Brawl Online APP_VERSION in User.h")
endif()
# What the other player's game is told. User.h holds 0.1.0 until a release is stamped.
set(bo_build_version "${bo_version}")
if(bo_version STREQUAL "0.1.0")
  string(APPEND bo_build_version "-unstamped")
  message(STATUS "Brawl Online has no version stamp: this build calls itself ${bo_build_version}")
endif()
set(OMC_KIT_LINUX_APPDIR ON)

add_subdirectory(AudioCommon)
add_subdirectory(Common)
add_subdirectory(Core)
add_subdirectory(DiscIO)
add_subdirectory(InputCommon)
add_subdirectory(UICommon)
add_subdirectory(VideoCommon)
add_subdirectory(VideoBackends)

if(ENABLE_NOGUI)
  add_subdirectory(DolphinNoGUI)
endif()

if(ENABLE_CLI_TOOL)
  add_subdirectory(DolphinTool)
endif()

if(ENABLE_QT)
  add_subdirectory(DolphinQt)
endif()

if (APPLE OR WIN32)
  add_subdirectory(UpdaterCommon)
endif()

if (APPLE AND ENABLE_AUTOUPDATE)
  add_subdirectory(MacUpdater)
endif()

if (WIN32 AND ENABLE_AUTOUPDATE)
  add_subdirectory(WinUpdater)
endif()

if (APPLE AND ENABLE_QT)
  set(DOLPHIN_MAC_BUNDLE "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/Dolphin.app")

  add_custom_target(build_final_bundle ALL
    COMMAND ${CMAKE_COMMAND} -E remove_directory
    ${DOLPHIN_MAC_BUNDLE}
    
    COMMAND cp -R
    ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/DolphinQt.app
    ${DOLPHIN_MAC_BUNDLE}

    # HACK: The Updater does not support setting the executable bit on new files,
    # so don't use the new executable name, and instead continue to use "Dolphin".
    COMMAND ${CMAKE_COMMAND} -E rename
    ${DOLPHIN_MAC_BUNDLE}/Contents/MacOS/DolphinQt
    ${DOLPHIN_MAC_BUNDLE}/Contents/MacOS/Dolphin

    COMMAND plutil
    -replace CFBundleExecutable -string Dolphin
    ${DOLPHIN_MAC_BUNDLE}/Contents/Info.plist
    
    DEPENDS project-plus-dolphin)
  
  if (ENABLE_AUTOUPDATE)
    add_dependencies(build_final_bundle MacUpdater)

    add_custom_command(TARGET build_final_bundle
      POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory
      "${DOLPHIN_MAC_BUNDLE}/Contents/Helpers"

      COMMAND cp -R
      "$<TARGET_BUNDLE_DIR:MacUpdater>"
      "${DOLPHIN_MAC_BUNDLE}/Contents/Helpers/Dolphin Updater.app")

    if (MACOS_CODE_SIGNING)
      add_custom_command(TARGET build_final_bundle
        POST_BUILD
        COMMAND "${CMAKE_SOURCE_DIR}/Tools/mac-codesign.sh"
        "-t"
        "${MACOS_CODE_SIGNING_IDENTITY}"
        "${DOLPHIN_MAC_BUNDLE}/Contents/Helpers/Dolphin Updater.app")
    endif()
  endif()

  if (MACOS_CODE_SIGNING)
    add_custom_command(TARGET build_final_bundle
      POST_BUILD
      COMMAND "${CMAKE_SOURCE_DIR}/Tools/mac-codesign.sh"
      "-t"
      "-e" "${CMAKE_SOURCE_DIR}/Source/Core/DolphinQt/DolphinEmu$<$<CONFIG:Debug>:Debug>.entitlements"
      "${MACOS_CODE_SIGNING_IDENTITY}"
      "${DOLPHIN_MAC_BUNDLE}")
  endif()
endif()
