# A renewal is silent even if Native happens to report a phase event.
execute_process(COMMAND "${BO}" --room-renew RESULT_VARIABLE result ERROR_VARIABLE log)
if(NOT result EQUAL 0 OR log MATCHES "Another host|abc123|KFQB|Library-only notice")
  message(FATAL_ERROR "A routine room renewal interrupted the host or logged a warning")
endif()
# The host gets a fixed log line only. No alias, player name or library text.
execute_process(COMMAND "${BO}" --code-shared RESULT_VARIABLE result ERROR_VARIABLE log)
string(REGEX MATCHALL "Another host has the same room code[.] Brawl Online room stays open[.]" warnings "${log}")
list(LENGTH warnings count)
if(NOT result EQUAL 0 OR NOT count EQUAL 2
   OR log MATCHES "abc123|KFQB|Example#123|Library-only notice")
  message(FATAL_ERROR "Missing or unsafe private room collision log")
endif()
