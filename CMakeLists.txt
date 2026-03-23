cmake_minimum_required(VERSION 3.19)
project(hyprgroups VERSION "0.1.0")
set(CMAKE_CXX_STANDARD 23)
add_compile_options(-Wall -Wextra -Wno-unused-parameter -Wno-unused-value -Wno-missing-field-initializers -Wno-narrowing)

# nix workaround
if(CMAKE_EXPORT_COMPILE_COMMANDS)
  set(CMAKE_CXX_STANDARD_INCLUDE_DIRECTORIES
      ${CMAKE_CXX_IMPLICIT_INCLUDE_DIRECTORIES})
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(DEPS REQUIRED hyprland pixman-1 libdrm wayland-server xkbcommon pango pangocairo)

add_library(hyprgroups SHARED src/main.cpp src/bar.cpp)
target_include_directories(hyprgroups PRIVATE ${DEPS_INCLUDE_DIRS})

option(HYPRGROUPS_NO_VERSION_CHECK "Disable hyprland version check" FALSE)
if(HYPRGROUPS_NO_VERSION_CHECK)
    target_compile_definitions(hyprgroups PRIVATE HYPRGROUPS_NO_VERSION_CHECK=TRUE)
endif()

include(GNUInstallDirs)
install(TARGETS hyprgroups LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
