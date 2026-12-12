cmake_minimum_required(VERSION 3.20)
project(opiz13d LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(opiz13d
  src/main.cpp
  src/board.cpp
  src/display.cpp
  src/sensors.cpp
  src/sysinfo.cpp
  src/pages.cpp)
target_compile_options(opiz13d PRIVATE -Wall -Wextra -Wpedantic)
# Fallback font location: the repo's image/fonts, for running from a checkout.
target_compile_definitions(opiz13d PRIVATE
  OPIZ13_FONT_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../image/fonts")

include(GNUInstallDirs)
install(TARGETS opiz13d)
install(FILES ../image/fonts/opiz13-6x8.psf DESTINATION share/opiz13)
install(FILES opiz13d.service DESTINATION lib/systemd/system)

# Off-board preview of the pages (sample data -> PBM images). Not installed.
add_executable(opiz13d-preview tools/preview.cpp src/pages.cpp src/display.cpp)
target_compile_options(opiz13d-preview PRIVATE -Wall -Wextra -Wpedantic)

# Terminal editor for the opiz13-fan curves; --apply restores them at boot.
add_executable(opiz13-fancurve tools/fancurve.cpp)
target_compile_options(opiz13-fancurve PRIVATE -Wall -Wextra -Wpedantic)
install(TARGETS opiz13-fancurve)
install(FILES opiz13-fancurve.service DESTINATION lib/systemd/system)

# Sounds on the buzzers (opiz13-tone): boot/shutdown, console logon/logoff,
# temperature alarm.
add_executable(opiz13-chime tools/chime.cpp)
target_compile_options(opiz13-chime PRIVATE -Wall -Wextra -Wpedantic)
target_compile_definitions(opiz13-chime PRIVATE
  OPIZ13_SOUND_LIB="${CMAKE_INSTALL_FULL_DATADIR}/opiz13/sounds"
  OPIZ13_SOUND_SRC="${CMAKE_CURRENT_SOURCE_DIR}/sounds")
# The library folder is ours alone: clear its tunes first, so options removed
# from sounds/ do not linger in an installed copy.
install(CODE "file(GLOB _old \"\$ENV{DESTDIR}${CMAKE_INSTALL_FULL_DATADIR}/opiz13/sounds/*.tune\")
  if(_old)
    file(REMOVE \${_old})
  endif()")
install(DIRECTORY sounds/ DESTINATION share/opiz13/sounds FILES_MATCHING PATTERN "*.tune")
install(TARGETS opiz13-chime)
install(FILES opiz13-chime.service opiz13-chime-watch.service DESTINATION lib/systemd/system)

# The ten status LEDs (leds-opiz13), each showing its part of the system.
add_executable(opiz13-leds tools/leds.cpp src/board.cpp)
target_compile_options(opiz13-leds PRIVATE -Wall -Wextra -Wpedantic)
install(TARGETS opiz13-leds)
install(FILES opiz13-leds.service DESTINATION lib/systemd/system)
