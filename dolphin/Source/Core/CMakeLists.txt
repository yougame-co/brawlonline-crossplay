# TEST CARD ONLY, never part of the package: no Brawl Online server, account or launcher. Everything online goes
# through YouGame. The card selects its site below, independently of the cache.
option(BO_YOUGAME_ONLY "Play through YouGame only, with no Brawl Online server" ON)
if(BO_YOUGAME_ONLY)
  set(USE_YOUGAME ON)
  set(YOUGAME_SEARCH ON)
  set(YOUGAME_DIRECT ON)
  if(NOT YOUGAME_SOURCE_DIR)
    set(YOUGAME_SOURCE_DIR "${CMAKE_SOURCE_DIR}/Externals")
  endif()
endif()
include(YouGame.cmake)  # cross-play, off by default
set(BO_YOUGAME_CARD ${BO_YOUGAME_ONLY})
if(BO_YOUGAME_ONLY)
  set(YOUGAME_STAGING ON)
  set(OMC_KIT_ROOM_READY ON)  # START by each player in a 2v2 room, where the site asks for it
  # The YouGame card needs the matching store-free DLL, built below DolphinQt.
  if(NOT YOUGAME_DIR STREQUAL "${CMAKE_SOURCE_DIR}/Externals")
    message(FATAL_ERROR "Build the YouGame card with the bundled YouGame sources")
  endif()
endif()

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

# MSVC loads the shared PCH before these includes. No per-file /D or engine-wide flags.
set(card_dir "${CMAKE_CURRENT_BINARY_DIR}/bo_card")
file(CONFIGURE OUTPUT "${card_dir}/BoYouGameCard.h" CONTENT "#cmakedefine BO_YOUGAME_CARD\n")
set_property(SOURCE
  "${CMAKE_CURRENT_SOURCE_DIR}/Core/Harness/Harness.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Core/Harness/HarnessServer.cpp"
  "${YOUGAME_DIR}/omc/kits/dolphin/OmcKitFind.cpp"
  TARGET_DIRECTORY core APPEND PROPERTY INCLUDE_DIRECTORIES "${card_dir}")
set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/UICommon/CommandLineParse.cpp"
  TARGET_DIRECTORY uicommon APPEND PROPERTY INCLUDE_DIRECTORIES "${card_dir}")
if(BO_YOUGAME_CARD AND TARGET yougame_online)
  target_compile_definitions(yougame_online PRIVATE BO_YOUGAME_CARD)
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
