# Cross-play with other P+ netplay builds, through YouGame (https://yougame.co).
#
# OFF: nothing is downloaded, nothing of it is compiled, and Dolphin is as it was without it.
# ON (here, or with -DUSE_YOUGAME=ON): the libraries below are downloaded once, checked against their
# SHA-256 and built in. -DYOUGAME_SOURCE_DIR=<folder with omc and yougame> builds without network.
# (Not a cached option(): a kept build folder would go on using the old value after a change here.)
if(NOT DEFINED USE_YOUGAME)
  set(USE_YOUGAME OFF)
endif()
if(NOT USE_YOUGAME)
  return()
endif()

# With USE_YOUGAME alone, YouGame is asked for a tournament code or a YouGame room code (Y first) that a
# player types, and a room that a player creates with the default rules is registered there, even if only
# Brawl Online friends join: that lets a friend on another game use its code.

# Searches among strangers (Unranked, Ranked, random 2v2) ask YouGame, too.
# Change it here, or with -DYOUGAME_SEARCH=ON.
if(NOT DEFINED YOUGAME_SEARCH)
  set(YOUGAME_SEARCH OFF)
endif()

# Direct with a connect code finds friends on other games, too. ON sends YouGame the player's own and their
# friend's connect code in every Direct search. Change it here, or with -DYOUGAME_DIRECT=ON.
if(NOT DEFINED YOUGAME_DIRECT)
  set(YOUGAME_DIRECT OFF)
endif()

if(YOUGAME_SOURCE_DIR)
  set(YOUGAME_DIR "${YOUGAME_SOURCE_DIR}")
else()
  include(FetchContent)
  FetchContent_Declare(yougame
    URL https://github.com/yougame-co/yougame-native/releases/download/v0.1.32/yougame-online-0.1.32.tar.gz
    URL_HASH SHA256=9a472f765fd7381c97be7fb2d37d7eb014c542cad0cc9731721147394e8d24cf
    DOWNLOAD_EXTRACT_TIMESTAMP FALSE)  # new files, new dates: a later version is compiled again
  FetchContent_MakeAvailable(yougame)  # the archive has no CMakeLists.txt at its top: only unpacked
  set(YOUGAME_DIR "${yougame_SOURCE_DIR}")
endif()
set(OMC_KIT_YOUGAME_DIR "${YOUGAME_DIR}/yougame")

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
