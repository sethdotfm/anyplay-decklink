# Without the SDK this builds `anyplay-decklink-fake`: the whole helper with fake cards, for the
# tests. With -DDECKLINK_SDK_DIR=/path/to/sdk it also builds the real `anyplay-decklink`.
cmake_minimum_required(VERSION 3.20)
project(anyplay-decklink VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()
# The released file must run on a computer without the Visual C++ runtime.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(DECKLINK_SDK_DIR "" CACHE PATH "Folder of the Blackmagic DeckLink SDK")
set(SANITIZE "" CACHE STRING "A value for -fsanitize, for example address,undefined")

add_compile_definitions(HELPER_VERSION="${PROJECT_VERSION}")
if(MSVC)
  add_compile_options(/W4 /WX /utf-8 /EHsc)
  add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
else()
  add_compile_options(-Wall -Wextra -Werror)
endif()
if(SANITIZE)
  add_compile_options(-fsanitize=${SANITIZE} -fno-sanitize-recover=all)
  add_link_options(-fsanitize=${SANITIZE})
endif()

find_package(Threads REQUIRED)
add_library(core STATIC src/events.cpp src/json.cpp src/media.cpp src/session.cpp src/shm.cpp)
target_include_directories(core PUBLIC src)
target_link_libraries(core PUBLIC Threads::Threads)

add_executable(anyplay-decklink-fake src/main.cpp src/fake_card.cpp)
target_link_libraries(anyplay-decklink-fake PRIVATE core)

if(DECKLINK_SDK_DIR)
  if(WIN32)
    # The Windows SDK has an IDL file, and MIDL makes the header and the ids from it.
    set(SDK_INCLUDE "${DECKLINK_SDK_DIR}/Win/include")
    set(SDK_GENERATED "${CMAKE_BINARY_DIR}/sdk")
    file(MAKE_DIRECTORY "${SDK_GENERATED}")
    set(SDK_SOURCES "${SDK_GENERATED}/DeckLinkAPI_i.c")
    add_custom_command(
      OUTPUT "${SDK_SOURCES}" "${SDK_GENERATED}/DeckLinkAPI.h"
      COMMAND midl /nologo /char signed /env x64 /out "${SDK_GENERATED}" /h DeckLinkAPI.h
              /iid DeckLinkAPI_i.c "${SDK_INCLUDE}/DeckLinkAPI.idl"
      MAIN_DEPENDENCY "${SDK_INCLUDE}/DeckLinkAPI.idl"
      VERBATIM)
    set_source_files_properties(${SDK_SOURCES} PROPERTIES LANGUAGE CXX)
    set(SDK_INCLUDE "${SDK_GENERATED}" "${SDK_INCLUDE}")
    set(SDK_LIBRARIES ole32 oleaut32)
  elseif(APPLE)
    set(SDK_INCLUDE "${DECKLINK_SDK_DIR}/Mac/include")
    set(SDK_SOURCES "${SDK_INCLUDE}/DeckLinkAPIDispatch.cpp")
    set(SDK_LIBRARIES "-framework CoreFoundation")
  else()
    message(FATAL_ERROR "The real helper builds on macOS and Windows only.")
  endif()
  # Our warning rules do not apply to the code of the SDK.
  set_source_files_properties(${SDK_SOURCES} PROPERTIES
    COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/W0,-w>")
  add_executable(anyplay-decklink src/main.cpp src/decklink_card.cpp ${SDK_SOURCES})
  target_include_directories(anyplay-decklink SYSTEM PRIVATE ${SDK_INCLUDE})
  target_link_libraries(anyplay-decklink PRIVATE core ${SDK_LIBRARIES})
endif()

enable_testing()
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_executable(unit tests/unit.cpp src/fake_card.cpp)
target_link_libraries(unit PRIVATE core)
add_test(NAME unit COMMAND unit)
# The protocol tests mostly wait, so `ctest --parallel` runs them in parts.
foreach(part RANGE 3)
  add_test(NAME protocol_${part}
    COMMAND Python3::Interpreter "${CMAKE_SOURCE_DIR}/tests/test_protocol.py"
            $<TARGET_FILE:anyplay-decklink-fake> --part ${part}/4)
  set_tests_properties(protocol_${part} PROPERTIES TIMEOUT 180)
endforeach()
add_test(NAME no_sdk COMMAND Python3::Interpreter "${CMAKE_SOURCE_DIR}/tests/test_no_sdk.py")
if(TARGET anyplay-decklink)
  # Proves the build and the start only. A card needs the manual check in the README.
  add_test(NAME real_hello
    COMMAND Python3::Interpreter "${CMAKE_SOURCE_DIR}/tests/test_real_hello.py"
            $<TARGET_FILE:anyplay-decklink>)
endif()
set_tests_properties(unit no_sdk PROPERTIES TIMEOUT 180)
