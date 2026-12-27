cmake_minimum_required(VERSION 3.16)
project(sunshine-mhome-watchdog CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_library(mhome_watchdog_core
  src/json.cpp
  src/snapshot.cpp
  src/heartbeat.cpp
)
target_include_directories(mhome_watchdog_core PUBLIC include)
target_compile_options(mhome_watchdog_core PRIVATE -Wall -Wextra)

add_executable(sunshine-mhome-watchdog src/watchdog.cpp)
target_link_libraries(sunshine-mhome-watchdog PRIVATE mhome_watchdog_core)
target_compile_options(sunshine-mhome-watchdog PRIVATE -Wall -Wextra)

enable_testing()
add_executable(test_watchdog tests/test_watchdog.cpp)
target_link_libraries(test_watchdog PRIVATE mhome_watchdog_core)
target_compile_options(test_watchdog PRIVATE -Wall -Wextra)
add_test(NAME watchdog_unit_tests COMMAND test_watchdog)
