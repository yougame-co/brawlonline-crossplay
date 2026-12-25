# The OMC Dolphin kit, for a fork's CMake. After add_subdirectory(Externals/omc):
#   include(Externals/omc/kits/dolphin/OmcKit.cmake)
#   omc_kit_attach(core)        # the target that builds Source/Core/Core
# It adds the kit and its game modules to that target, links libomc (and omc-bpp0-ram, GPL, for the
# Brawl P+ module), and picks the Dolphin memory API the fork has.
# SPDX-License-Identifier: MIT OR Apache-2.0
set(OMC_KIT_DIR ${CMAKE_CURRENT_LIST_DIR})
# With the YouGame library, OmcKitFind compiles yougame.h's implementation and, when the app starts the
# game, passes ClientCaps() to yg_init for controls and stdin Stop. OFF for
# a fork that compiles yougame.h and calls yg_init itself.
option(OMC_KIT_YG_CLIENT "OmcKitFind runs the game's yougame.h client (the app's pads)" ON)
set(YOUGAME_GAME_SLUG "" CACHE STRING "YouGame listing slug for a standalone Dolphin launch")
option(YOUGAME_STAGING "Connect standalone launches to the YouGame Staging app" OFF)
option(OMC_KIT_POOL_FIRST "Prefer YouGame for shared Unranked searches" OFF)
option(OMC_KIT_TEST_EMBED_FOCUS "Report SI samples for the Windows embed integration test" OFF)
option(OMC_KIT_TWO_SEAT "Build the Project+ NoGUI input script for tools/two_seats.py" OFF)
# The YouGame library bundled with this kit, in Externals/yougame. Its number and commit are named only here.
set(OMC_KIT_YOUGAME_NATIVE "0.1.28 (eb2a0ef2993d9d439e584ee2a0b38218efc84c35)")

option(OMC_KIT_V4 "Compile the OMC1 group driver and advertise its wire minor" ON)
# Needs omc's live sender (OmcKitLive.h with LiveCupPolicy) and libcurl in the fork's own target.
option(OMC_KIT_LIVE "Let people watch tournament matches while they are played" OFF)
# A build with online matches either has live viewing or says that it goes without: a switch left OFF in an
# old build folder must not leave it out unnoticed.
option(OMC_KIT_WITHOUT_LIVE "Build the online matches without live viewing" OFF)
option(OMC_KIT_ROOM_READY "Opt into pre-offer readiness with a supporting room SDK" OFF)

# Keep arbitrary cache text out of compiler flags. yg_valid_slug checks
# the complete listing rule (including length) before any probe.
function(_omc_kit_standalone target slug staging)
  if("${slug}" MATCHES "^[a-z0-9-]+$")
    target_compile_definitions(${target} PRIVATE
      YOUGAME_GAME_SLUG="${slug}" YOUGAME_STAGING=$<BOOL:${staging}>)
  endif()
endfunction()

function(_omc_kit_pool_order target)
  if(OMC_KIT_POOL_FIRST)
    target_compile_definitions(${target} PRIVATE OMC_KIT_POOL_FIRST=1)
  endif()
endfunction()

function(omc_kit_attach target)
  _omc_kit_pool_order(${target})
  if(WIN32 AND OMC_KIT_TEST_EMBED_FOCUS)
    target_compile_definitions(${target} PRIVATE OMC_KIT_TEST_EMBED_FOCUS=1)
  endif()
  target_compile_definitions(${target} PRIVATE OMC_KIT_V4=$<BOOL:${OMC_KIT_V4}>)
  if(OMC_KIT_LIVE)
    target_compile_definitions(${target} PRIVATE OMC_KIT_LIVE=1)
  endif()
  if(OMC_KIT_TWO_SEAT)
    target_compile_definitions(${target} PRIVATE OMC_KIT_TWO_SEAT=1)
  endif()
  file(GLOB omc_kit_profiles CONFIGURE_DEPENDS ${OMC_KIT_DIR}/profiles/*.cpp)
  # OmcKitMenu: a game's own online menu on the kit (OmcKitMenu.h); it needs only OmcKitFind's API,
  # so it builds with or without the YouGame library.
  target_sources(${target} PRIVATE ${OMC_KIT_DIR}/OmcKit.cpp ${OMC_KIT_DIR}/OmcKitMenu.cpp
    ${OMC_KIT_DIR}/OmcKitPoolYouGame.cpp
    ${omc_kit_profiles})
  target_include_directories(${target} PRIVATE ${OMC_KIT_DIR})
  # GPL helpers the modules share (gpl/, GPL-2.0-or-later like the modules that use them): the Wii SD
  # card's gameplay fingerprint, read with the fork's File::IOFile (Common/IOFile.h, Dolphin since 2020).
  if(EXISTS ${PROJECT_SOURCE_DIR}/Source/Core/Common/IOFile.h)
    target_sources(${target} PRIVATE ${OMC_KIT_DIR}/gpl/CardFat.cpp ${OMC_KIT_DIR}/gpl/CardFingerprint.cpp)
    target_compile_definitions(${target} PRIVATE OMC_KIT_CARD=1)
    # Orca's IOFile has SharedAccess::ReadWrite; upstream Dolphin's Default already lets others write.
    file(STRINGS ${PROJECT_SOURCE_DIR}/Source/Core/Common/IOFile.h omc_kit_rw REGEX "^[ \t]*ReadWrite,")
    if(omc_kit_rw)
      target_compile_definitions(${target} PRIVATE OMC_KIT_CARD_RW=1)
    endif()
  endif()
  # Find on YouGame (OmcKitFind) when the YouGame online library's headers are there:
  # OMC_KIT_YOUGAME_DIR, else <fork>/Externals/yougame (yougame.h and online/yougame_online.h).
  if(NOT OMC_KIT_YOUGAME_DIR)
    set(OMC_KIT_YOUGAME_DIR ${PROJECT_SOURCE_DIR}/Externals/yougame)
  endif()
  # The library ships online/yougame_online.h; a fork that vendored the headers flat (Orca) works too.
  # Only SDK headers reach the core, through forwarding headers in the build tree: the
  # library's folder itself never goes on the include path (its top holds VERSION, which a
  # case-insensitive disk hands to every `#include <version>`).
  set(online_h "")
  if(EXISTS ${OMC_KIT_YOUGAME_DIR}/online/yougame_online.h)
    set(online_h ${OMC_KIT_YOUGAME_DIR}/online/yougame_online.h)
  elseif(EXISTS ${OMC_KIT_YOUGAME_DIR}/yougame_online.h)
    set(online_h ${OMC_KIT_YOUGAME_DIR}/yougame_online.h)
  endif()
  if(OMC_KIT_LIVE AND NOT online_h)
    message(FATAL_ERROR "OMC kit: OMC_KIT_LIVE is ON, but there is no YouGame library in ${OMC_KIT_YOUGAME_DIR}. "
      "Without it there are no tournament matches, live viewing or shared replays. Use the Externals/yougame "
      "that came with this kit.")
  endif()
  if(online_h AND NOT OMC_KIT_LIVE AND NOT OMC_KIT_WITHOUT_LIVE)
    message(FATAL_ERROR "OMC kit: this build would leave out live viewing (OMC_KIT_LIVE is OFF; an old build "
      "folder may remember it). Set it ON and link libcurl, or pass -DOMC_KIT_WITHOUT_LIVE=ON to go without.")
  endif()
  if(online_h)
    # A library older than the kit's: stop here with the fix, not with a page of compile errors.
    file(STRINGS ${OMC_KIT_YOUGAME_DIR}/yougame.h omc_kit_pads REGEX "yg_pads_latest[ \t]*\\(")
    file(STRINGS ${OMC_KIT_YOUGAME_DIR}/yougame.h omc_kit_watch REGEX "on_replay_request")
    file(STRINGS ${OMC_KIT_YOUGAME_DIR}/yougame.h omc_kit_claim REGEX "yg_replay_claim[ \t]*\\(")
    file(STRINGS ${OMC_KIT_YOUGAME_DIR}/yougame.h omc_kit_read REGEX "yg_replay_read[ \t]*\\(")
    file(STRINGS ${online_h} omc_kit_root REGEX "yg_online_replay_root[ \t]*\\(")
    if(NOT omc_kit_pads OR NOT omc_kit_watch OR NOT omc_kit_claim OR NOT omc_kit_read OR NOT omc_kit_root)
      message(FATAL_ERROR "OMC kit: the YouGame library in ${OMC_KIT_YOUGAME_DIR} is older than the version "
        "bundled here, ${OMC_KIT_YOUGAME_NATIVE}, which the kit needs (pads and replay requests). Use the "
        "Externals/yougame that came with this kit.")
    endif()
    if(OMC_KIT_V4)
      file(STRINGS "${online_h}" omc_kit_mesh REGEX "take_omc1")
      if(NOT omc_kit_mesh)
        message(FATAL_ERROR "OMC1 needs yougame_online.h with v4 calls. Use the version bundled here, ${OMC_KIT_YOUGAME_NATIVE}, or configure -DOMC_KIT_V4=OFF.")
      endif()
    endif()
    if(OMC_KIT_V4 AND OMC_KIT_YG_CLIENT)
      # YG_VERSION is unchanged. Recognize the old all-or-nothing parser in vendored headers.
      file(STRINGS ${OMC_KIT_YOUGAME_DIR}/yougame.h omc_kit_old_caps REGEX "yg_config[.]caps holds something other than names")
      if(omc_kit_old_caps)
        message(WARNING "OMC kit: this yougame.h drops all capabilities on omc1:0. Update "
          "${OMC_KIT_YOUGAME_DIR} to the version bundled here, ${OMC_KIT_YOUGAME_NATIVE}, for controllers and stdin Stop.")
      endif()
    endif()
    set(fwd ${CMAKE_CURRENT_BINARY_DIR}/omc_kit_yougame)
    if(OMC_KIT_LINUX_APPDIR AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
      # linuxdeploy puts the linked dependency in usr/lib. Use its existing
      # handle only, never search for or load a library by an unqualified name.
      # Adapt the build-tree forwarding header, leaving the vendored SDK intact.
      file(READ "${online_h}" sdk)
      string(REPLACE [[dlopen("$ORIGIN/libyougame_online.so", RTLD_NOW | RTLD_LOCAL)]]
                     [[dlopen("libyougame_online.so", RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD)]]
                     appdir_sdk "${sdk}")
      if(appdir_sdk STREQUAL sdk)
        message(FATAL_ERROR "Review the Linux AppDir loader for this YouGame SDK")
      endif()
      file(CONFIGURE OUTPUT ${fwd}/yougame_online.h CONTENT "@appdir_sdk@" @ONLY)
    else()
      file(CONFIGURE OUTPUT ${fwd}/yougame_online.h CONTENT "#include \"${online_h}\"\n")
    endif()
    file(CONFIGURE OUTPUT ${fwd}/yougame.h CONTENT "#include \"${OMC_KIT_YOUGAME_DIR}/yougame.h\"\n")
    target_sources(${target} PRIVATE ${OMC_KIT_DIR}/OmcKitFind.cpp ${OMC_KIT_DIR}/OmcKitPool.cpp)
    get_filename_component(online_dir "${online_h}" DIRECTORY)
    # YouGame Native added host start to the existing room-command API without
    # changing its ABI or capability macro. Older SDKs start automatically.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${online_h}")
    file(STRINGS "${online_h}" omc_kit_room_start REGEX [=[yg_online_room_command\("start"]=])
    file(STRINGS ${OMC_KIT_YOUGAME_DIR}/yougame.h omc_kit_report REGEX "int yg_set_feedback_match[ \t]*\\(")
    if(omc_kit_report)
      target_compile_definitions(${target} PRIVATE OMC_KIT_FEEDBACK_MATCH=1)
    endif()
    if(omc_kit_room_start)
      target_compile_definitions(${target} PRIVATE OMC_KIT_ROOM_START=1)
    endif()
    if(OMC_KIT_ROOM_READY)
      target_compile_definitions(${target} PRIVATE OMC_KIT_ROOM_READY=1)
    endif()
    file(STRINGS "${online_h}" omc_kit_pool REGEX "yg_online_pool[ \t]*\\(")
    if(omc_kit_pool AND EXISTS "${online_dir}/yougame_pool.hpp")
      file(CONFIGURE OUTPUT ${fwd}/yougame_pool.hpp CONTENT
        "#include \"yougame_online.h\"\n#include \"${online_dir}/yougame_pool.hpp\"\n")
      target_compile_definitions(${target} PRIVATE OMC_KIT_YG_POOL=1)
    endif()
    target_include_directories(${target} SYSTEM PRIVATE ${fwd})
    target_link_libraries(${target} PRIVATE ${CMAKE_DL_LIBS})
    if(OMC_KIT_YG_CLIENT)
      target_compile_definitions(${target} PRIVATE OMC_KIT_YG_CLIENT=1)
      _omc_kit_standalone(${target} "${YOUGAME_GAME_SLUG}" "${YOUGAME_STAGING}")
      if(WIN32)
        target_link_libraries(${target} PRIVATE advapi32 shell32 ole32)  # yougame.h's implementation
      endif()
    else()
      target_compile_definitions(${target} PRIVATE OMC_KIT_YG_CLIENT=0)
    endif()
  else()
    # No library: Find says so and the rest of the kit (Play by code, the Qt menu) still links.
    target_sources(${target} PRIVATE ${OMC_KIT_DIR}/OmcKitFindNone.cpp)
  endif()
  target_link_libraries(${target} PRIVATE omc)
  if(TARGET omc-bpp0-ram)
    target_link_libraries(${target} PRIVATE omc-bpp0-ram)
  endif()
  # Dolphin since 2023 has Core::System and the CPUThreadGuard; older forks the global PowerPC state.
  if(EXISTS ${PROJECT_SOURCE_DIR}/Source/Core/Core/System.h)
    target_compile_definitions(${target} PRIVATE OMC_KIT_DOLPHIN_GUARD=1)
  else()
    target_compile_definitions(${target} PRIVATE OMC_KIT_DOLPHIN_GUARD=0)
  endif()
  # The list of modules, written here so the linker keeps each one (OMC_KIT_PROFILE in OmcProfile.h).
  set(decl "")
  set(rows "")
  foreach(p ${omc_kit_profiles})
    get_filename_component(n ${p} NAME_WE)
    string(APPEND decl "::OmcKit::Profile* omc_kit_make_${n}();\n")
    string(APPEND rows "  {\"${n}\", omc_kit_make_${n}},\n")
  endforeach()
  list(LENGTH omc_kit_profiles count)
  set(list_cpp ${CMAKE_CURRENT_BINARY_DIR}/OmcKitProfiles.cpp)
  file(CONFIGURE OUTPUT ${list_cpp} CONTENT "// Written by OmcKit.cmake.\n#include \"OmcProfile.h\"\n${decl}namespace OmcKit\n{\nextern const ProfileEntry omc_kit_profiles[] = {\n${rows}  {nullptr, nullptr}};\nextern const int omc_kit_profile_count = ${count};\n}\n")
  target_sources(${target} PRIVATE ${list_cpp})
endfunction()
