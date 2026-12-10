cmake_minimum_required(VERSION 3.16)
project(pipeline_hello C)
add_library(unchanged OBJECT unchanged.c)
add_executable(hello hello.c $<TARGET_OBJECTS:unchanged>)

# Each target compiles one file, so its log proves that file's cache result.
if(CMAKE_C_COMPILER_LAUNCHER)
  foreach(target IN ITEMS hello unchanged)
    set_property(TARGET ${target} PROPERTY C_COMPILER_LAUNCHER
      "${CMAKE_COMMAND};-E;env;CCACHE_STATSLOG=${CMAKE_CURRENT_BINARY_DIR}/${target}.ccache.log;${CMAKE_C_COMPILER_LAUNCHER}")
  endforeach()
endif()
enable_testing()
add_test(NAME hello COMMAND hello)
set_tests_properties(hello PROPERTIES PASS_REGULAR_EXPRESSION "Hello from the workspace!")
