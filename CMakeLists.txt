cmake_minimum_required(VERSION 3.21)
project(brawlhalla_nbot CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(nbot
    src/main.cpp
    src/Config.cpp
    src/Process.cpp
    src/Input.cpp
    src/MemoryAttackDetector.cpp
    src/DodgeController.cpp
    src/Probe.cpp
    src/EntityScan.cpp
    src/EntityAttackDetector.cpp
    src/GamepadInput.cpp
    src/InputForwarder.cpp
    src/NativeKeyboard.cpp
    src/Gui.cpp
    src/Settings.cpp
    src/Visual.cpp
    src/Esp.cpp
    src/Recorder.cpp
    src/As3Input.cpp
    src/DirectionGuard.cpp
    src/MatchTracker.cpp
    src/BotInput.cpp
    src/Bot.cpp
    src/BotWorld.cpp
    src/Sim.cpp
    src/Predict.cpp
    vendor/vigem/src/ViGEmClient.cpp
)

target_include_directories(nbot PRIVATE src vendor/vigem/include)
target_compile_definitions(nbot PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)

if (MSVC)
    target_compile_options(nbot PRIVATE /W4 /permissive- /EHsc /utf-8)
endif()

target_link_libraries(nbot PRIVATE user32 gdi32 winmm setupapi d2d1 dwrite d3d11 dxgi dcomp windowscodecs ole32 dwmapi)

# Test target: end-to-end verification with known offsets/values. Nothing to do with the game.
add_executable(dummy_target tools/dummy_target.cpp)
target_compile_definitions(dummy_target PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
if (MSVC)
    target_compile_options(dummy_target PRIVATE /W4 /permissive- /EHsc /utf-8)
endif()
target_link_libraries(dummy_target PRIVATE winmm)

add_custom_command(TARGET nbot POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/dummy_target.cfg"
            "$<TARGET_FILE_DIR:nbot>/dummy_target.cfg")

# The config file is copied next to the exe.
add_custom_command(TARGET nbot POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/nbot.cfg"
            "$<TARGET_FILE_DIR:nbot>/nbot.cfg")
