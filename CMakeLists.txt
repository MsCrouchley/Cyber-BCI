cmake_minimum_required(VERSION 3.20)
project(cyber_bci VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(cyber_bci_core INTERFACE)
target_include_directories(cyber_bci_core INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)

if(MSVC)
    target_compile_options(cyber_bci_core INTERFACE /W4 /WX)
else()
    target_compile_options(cyber_bci_core INTERFACE -Wall -Wextra -Wpedantic -Werror)
endif()

add_executable(cyber_bci_sim src/main.cpp)
target_link_libraries(cyber_bci_sim PRIVATE cyber_bci_core)

enable_testing()
add_executable(cyber_bci_tests tests/test_pipeline.cpp)
target_link_libraries(cyber_bci_tests PRIVATE cyber_bci_core)
add_test(NAME cyber_bci_unit_tests COMMAND cyber_bci_tests)

# Host-side Grok triage tool: offline unit tests (stdlib only, no API key needed)
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(NAME grok_triage_tool_tests
             COMMAND ${Python3_EXECUTABLE} -m unittest discover -s tools -p "test_*.py"
             WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
endif()
