# A fork's build script, as far as OmcKit.cmake sees it. Nothing is compiled: live_switch.cmake only configures it.
cmake_minimum_required(VERSION 3.18)
project(live_switch NONE)
foreach(command target_compile_definitions target_sources target_include_directories target_link_libraries)
  function(${command})
  endfunction()
endforeach()
include(../../../kits/dolphin/OmcKit.cmake)
omc_kit_attach(core)
