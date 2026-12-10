cmake_minimum_required(VERSION 3.21)
project(insv360 VERSION 0.1.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets OpenGL Multimedia LinguistTools)
find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET
  libavformat libavcodec libavutil libswresample)

add_executable(insv360
  src/main.cpp
  src/InsvMetadata.cpp
  src/Stabilizer.cpp
  src/StitchRenderer.cpp
  src/StereoDepth.cpp
  src/FisheyeMask.cpp
  src/ImageFusion.cpp
  src/SeamFinder.cpp
  src/Exporter.cpp
  src/Language.cpp
  src/MainWindow.cpp
  src/AudioPreview.cpp
  src/shaders.qrc
)

qt_add_translations(insv360 TS_FILES translations/insv360_fr.ts RESOURCE_PREFIX "/i18n")

target_link_libraries(insv360 PRIVATE
  Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::Multimedia
  PkgConfig::FFMPEG ${CMAKE_DL_LIBS})
target_compile_definitions(insv360 PRIVATE INSV360_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
if(WIN32)
  target_compile_definitions(insv360 PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

# MNN (https://github.com/alibaba/MNN, Apache 2.0): runs the AI optical flow of the dynamic
# stitching. A CPU-only copy of MNN 3.6.2 is in third_party/MNN and built with insv360
# (patched for GCC 16: no -D__STRICT_ANSI__). -DINSV360_SYSTEM_MNN=ON uses an installed MNN.
option(INSV360_SYSTEM_MNN "Use an installed MNN instead of third_party/MNN" OFF)
if(INSV360_SYSTEM_MNN)
  find_path(MNN_INCLUDE_DIR MNN/Interpreter.hpp)
  find_library(MNN_LIBRARY MNN)
  if(NOT MNN_INCLUDE_DIR OR NOT MNN_LIBRARY)
    message(FATAL_ERROR "MNN introuvable")
  endif()
  target_include_directories(insv360 PRIVATE ${MNN_INCLUDE_DIR})
  target_link_libraries(insv360 PRIVATE ${MNN_LIBRARY})
else()
  set(MNN_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  set(MNN_SEP_BUILD OFF CACHE BOOL "" FORCE)
  set(MNN_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
  set(MNN_BUILD_CONVERTER OFF CACHE BOOL "" FORCE)
  set(MNN_BUILD_DEMO OFF CACHE BOOL "" FORCE)
  set(MNN_BUILD_TEST OFF CACHE BOOL "" FORCE)
  set(MNN_BUILD_BENCHMARK OFF CACHE BOOL "" FORCE)
  set(MNN_BUILD_OPENCV OFF CACHE BOOL "" FORCE)
  set(_insv_std ${CMAKE_CXX_STANDARD})
  set(CMAKE_CXX_STANDARD 17)
  add_subdirectory(third_party/MNN EXCLUDE_FROM_ALL)
  set(CMAKE_CXX_STANDARD ${_insv_std})
  target_include_directories(insv360 PRIVATE ${CMAKE_SOURCE_DIR}/third_party/MNN/include)
  # static MNN registers its operators/backends in static initialisers: keep them all
  target_link_libraries(insv360 PRIVATE -Wl,--whole-archive MNN -Wl,--no-whole-archive)
endif()
target_sources(insv360 PRIVATE src/AiFlow.cpp)
target_compile_definitions(insv360 PRIVATE INSV360_HAVE_MNN)

install(TARGETS insv360 RUNTIME DESTINATION bin)
install(FILES models/aiflow_v4.mnn DESTINATION share/insv360)
