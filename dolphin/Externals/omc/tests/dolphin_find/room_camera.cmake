# A friend's room from the app, one player on Options > Screen > Standard. Each seat plays it on Wide, on
# Standard, and on Standard with the other player met in the very frame of the match's setup. Before the
# first counted frame the game's memory has to be the same in all three. bo.cpp checks the rest.
foreach(seat host guest)
  unset(wide)
  foreach(screen wide standard late)
    execute_process(COMMAND "${BO}" --camera-${seat} ${screen}
      RESULT_VARIABLE result OUTPUT_VARIABLE out ERROR_VARIABLE log)
    if(NOT result EQUAL 0)
      message(FATAL_ERROR "The room's ${seat} on ${screen}: ${out}${log}")
    endif()
    string(REGEX MATCH "first counted frame: [0-9a-f]+" sum "${out}")
    if(NOT sum)
      message(FATAL_ERROR "The room's ${seat} on ${screen} never came to the first counted frame")
    endif()
    if(NOT DEFINED wide)
      set(wide "${sum}")
    elseif(NOT sum STREQUAL wide)
      message(FATAL_ERROR "The room's ${seat} on ${screen} has another state than on Wide")
    endif()
  endforeach()
endforeach()
# bo.cpp runs the plugin's steps itself. The plugin has to call them at the same points.
if(EXISTS "${GAME}")
  file(READ "${GAME}" code)
  foreach(call "s_origMatchPlayers(mm);\n        wideForVersus();"
      "if (!s_inMatch) wideForVersus();"
      "if (*(const float*)((const u8*)camera + MANAGER_ASPECT) < 1.5f) s_standardCamera = true;"
      "if (MatchCamera::giveBack(s_standardCamera, PPOM::g_block.local.crossPlay, Online::inScene(\"muMenuMain\")))\n            restoreStandardCamera();")
    string(FIND "${code}" "${call}" at)
    if(at EQUAL -1)
      message(FATAL_ERROR "online_match.cpp no longer has: ${call}")
    endif()
  endforeach()
endif()
