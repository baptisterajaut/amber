cmake_minimum_required(VERSION 3.21 FATAL_ERROR)

project(amber-editor LANGUAGES CXX)

# Version: prefer -DAMBER_VERSION, fall back to AMBER_VERSION env var, then "dev".
if(NOT AMBER_VERSION OR AMBER_VERSION STREQUAL "dev")
  if(DEFINED ENV{AMBER_VERSION} AND NOT "$ENV{AMBER_VERSION}" STREQUAL "")
    set(AMBER_VERSION "$ENV{AMBER_VERSION}" CACHE STRING "Application version" FORCE)
  endif()
endif()
set(AMBER_VERSION "${AMBER_VERSION}" CACHE STRING "Application version (pass -DAMBER_VERSION=x.y.z or set AMBER_VERSION env var)")
if(NOT AMBER_VERSION)
  set(AMBER_VERSION "dev")
endif()

option(BUILD_DOXYGEN "Build Doxygen documentation" OFF)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTORCC ON)

set(AMBER_DEFINITIONS -DQT_DEPRECATED_WARNINGS)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake")

# Detect mingw / Windows (target). Fedora's mingw64-cmake toolchain doesn't
# always set CMAKE_SYSTEM_NAME=Windows reliably, so we also pattern-match the
# compiler path. On Windows we skip find_package(OpenGL) entirely — Qt6::OpenGL
# transitively pulls opengl32, and FindOpenGL with GLVND drift in fedora:42's
# mingw64-mesa breaks the configure step.
if(WIN32 OR MINGW OR CMAKE_CXX_COMPILER MATCHES "mingw|w64-")
  set(AMBER_TARGET_WINDOWS TRUE)
else()
  set(AMBER_TARGET_WINDOWS FALSE)
endif()

# Enable RC language up front (Windows target) so that CMake doesn't trigger a
# second configure pass after find_package(Qt6). On Fedora's mingw cross build,
# the second pass loses QT_HOST_PATH_CMAKE_DIR prepending and fails to locate
# Qt6CoreTools.
if(AMBER_TARGET_WINDOWS)
  enable_language(RC)
endif()

if(NOT AMBER_TARGET_WINDOWS)
  if(UNIX AND NOT APPLE AND NOT DEFINED OpenGL_GL_PREFERENCE)
    set(OpenGL_GL_PREFERENCE LEGACY)
  endif()
  find_package(OpenGL REQUIRED)
endif()

if(UNIX AND NOT APPLE AND NOT AMBER_TARGET_WINDOWS)
  find_package(X11 REQUIRED)
  # Optional: lets main.cpp ask a Wayland compositor whether it draws window decorations (#85)
  find_path(WAYLAND_CLIENT_INCLUDE_DIR wayland-client.h)
  find_library(WAYLAND_CLIENT_LIBRARY wayland-client)
endif()

find_package(Qt6 REQUIRED
  COMPONENTS
  Core
  Gui
  GuiPrivate
  Widgets
  Multimedia
  OpenGL
  OpenGLWidgets
  ShaderTools
  ShaderToolsPrivate
  Svg
  LinguistTools
)

find_package(FFMPEG 3.4 REQUIRED
  COMPONENTS
  avutil
  avcodec
  avformat
  avfilter
  swscale
  swresample
)

option(NOFREI0R "Disable Frei0r plugin support" OFF)
if(NOFREI0R)
  list(APPEND AMBER_DEFINITIONS -DNOFREI0R)
endif()

option(NOLADSPA "Disable LADSPA audio plugin support" OFF)
if(NOLADSPA)
  list(APPEND AMBER_DEFINITIONS -DNOLADSPA)
endif()

if(AMBER_TARGET_WINDOWS)
  find_package(OpenColorIO)
  if(OPENCOLORIO_FOUND)
    list(APPEND AMBER_DEFINITIONS -DAMBER_OCIO)
  endif()
endif()

if(NOT DEFINED GIT_HASH)
  if(EXISTS "${CMAKE_SOURCE_DIR}/../.git")
    find_package(Git)
    if(GIT_FOUND)
      execute_process(COMMAND ${GIT_EXECUTABLE} log -1 --format=%h
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}/..
        OUTPUT_VARIABLE GIT_HASH
        OUTPUT_STRIP_TRAILING_WHITESPACE
      )
    endif()
  elseif(UNIX AND NOT APPLE)
    # Fallback for Ubuntu/Launchpad (extracts Git hash from debian/changelog rather than Git repo)
    # (see https://answers.launchpad.net/launchpad/+question/678556)
    execute_process(COMMAND sh -c "grep -Po '(?<=-)(([a-z0-9])\\w+)(?=\\+)' -m 1 changelog"
      WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}/../packaging/debian
      OUTPUT_VARIABLE GIT_HASH
      OUTPUT_STRIP_TRAILING_WHITESPACE
    )
  endif()
endif()
list(APPEND AMBER_DEFINITIONS -DAPPVERSION="${AMBER_VERSION}")
if(DEFINED GIT_HASH)
  message("Amber: git hash = " "${GIT_HASH}")
  list(APPEND AMBER_DEFINITIONS -DGITHASH="${GIT_HASH}")
else()
  message("Amber: No git hash defined!")
endif()

find_package(Doxygen)

add_library(amber-engine OBJECT
  # effects/ (not effects/ui/)
  effects/effect.cpp effects/effect.h
  effects/effectfield.cpp effects/effectfield.h
  effects/effectfields.h
  effects/effectgizmo.cpp effects/effectgizmo.h
  effects/effectloaders.cpp effects/effectloaders.h
  effects/effectpresets.cpp effects/effectpresets.h
  effects/effectrow.cpp effects/effectrow.h
  effects/keyframe.cpp effects/keyframe.h
  effects/transition.cpp effects/transition.h
  # effects/fields/
  effects/fields/boolfield.cpp effects/fields/boolfield.h
  effects/fields/buttonfield.cpp effects/fields/buttonfield.h
  effects/fields/colorfield.cpp effects/fields/colorfield.h
  effects/fields/combofield.cpp effects/fields/combofield.h
  effects/fields/curvefield.cpp effects/fields/curvefield.h
  effects/fields/doublefield.cpp effects/fields/doublefield.h
  effects/fields/filefield.cpp effects/fields/filefield.h
  effects/fields/fontfield.cpp effects/fields/fontfield.h
  effects/fields/gradientrampfield.cpp effects/fields/gradientrampfield.h
  effects/fields/labelfield.cpp effects/fields/labelfield.h
  effects/fields/stringfield.cpp effects/fields/stringfield.h
  # effects/internal/
  effects/internal/audionoiseeffect.cpp effects/internal/audionoiseeffect.h
  effects/internal/audiostreamstate.h
  effects/internal/choruseffect.cpp effects/internal/choruseffect.h
  effects/internal/compressoreffect.cpp effects/internal/compressoreffect.h
  effects/internal/cornerpineffect.cpp effects/internal/cornerpineffect.h
  effects/internal/crossdissolvetransition.cpp effects/internal/crossdissolvetransition.h
  effects/internal/cubetransition.h
  effects/internal/delayeffect.cpp effects/internal/delayeffect.h
  effects/internal/dropshadoweffect.cpp effects/internal/dropshadoweffect.h
  effects/internal/exponentialfadetransition.cpp effects/internal/exponentialfadetransition.h
  effects/internal/fillleftrighteffect.cpp effects/internal/fillleftrighteffect.h
  effects/internal/frei0reffect.cpp effects/internal/frei0reffect.h
  effects/internal/gradienteffect.cpp effects/internal/gradienteffect.h
  effects/internal/ladspaeffect.cpp effects/internal/ladspaeffect.h
  effects/internal/limitereffect.cpp effects/internal/limitereffect.h
  effects/internal/linearfadetransition.cpp effects/internal/linearfadetransition.h
  effects/internal/logarithmicfadetransition.cpp effects/internal/logarithmicfadetransition.h
  effects/internal/paneffect.cpp effects/internal/paneffect.h
  effects/internal/parametriceqeffect.cpp effects/internal/parametriceqeffect.h
  effects/internal/progressbareffect.cpp effects/internal/progressbareffect.h
  effects/internal/reverbeffect.cpp effects/internal/reverbeffect.h
  effects/internal/richtexteffect.cpp effects/internal/richtexteffect.h
  effects/internal/shakeeffect.cpp effects/internal/shakeeffect.h
  effects/internal/solideffect.cpp effects/internal/solideffect.h
  effects/internal/srtparser.cpp effects/internal/srtparser.h
  effects/internal/subtitleeffect.cpp effects/internal/subtitleeffect.h
  effects/internal/texteffect.cpp effects/internal/texteffect.h
  effects/internal/timecodeeffect.cpp effects/internal/timecodeeffect.h
  effects/internal/timereffect.cpp effects/internal/timereffect.h
  effects/internal/toneeffect.cpp effects/internal/toneeffect.h
  effects/internal/transformeffect.cpp effects/internal/transformeffect.h
  effects/internal/voideffect.cpp effects/internal/voideffect.h
  effects/internal/volumeeffect.cpp effects/internal/volumeeffect.h
  effects/internal/vsthost.cpp effects/internal/vsthost.h
  effects/internal/internalshaders.qrc
  # rendering/ (not audio_ui)
  rendering/audio.cpp rendering/audio.h
  rendering/batchexport.cpp rendering/batchexport.h
  rendering/renderqueue.cpp rendering/renderqueue.h
  rendering/clipqueue.cpp rendering/clipqueue.h
  rendering/encoderoptions.cpp rendering/encoderoptions.h
  rendering/exportthread.cpp rendering/exportthread.h
  rendering/recordingtap.cpp rendering/recordingtap.h
  rendering/renderfunctions.cpp rendering/renderfunctions.h
  rendering/rhiresourcecache.cpp rendering/rhiresourcecache.h
  rendering/renderthread.cpp rendering/renderthread.h
  # project/ (data model only)
  project/clipboard.cpp project/clipboard.h
  project/clipboard_serializer.cpp project/clipboard_serializer.h
  project/deletionplan.cpp project/deletionplan.h
  project/footage.cpp project/footage.h
  project/loadthread.cpp project/loadthread.h
  project/media.cpp project/media.h
  project/previewgenerator.cpp project/previewgenerator.h
  project/projectelements.h
  project/projectmodel.cpp project/projectmodel.h
  project/projectsaver.cpp project/projectsaver.h
  # global/ (config/projectio/debug)
  global/config.cpp global/config.h
  global/debug.cpp global/debug.h
  global/projectio.cpp global/projectio.h
  # other
  include/ladspa.h
  include/vestige.h
  timeline/mediaimportdata.cpp timeline/mediaimportdata.h
)

add_subdirectory(core)
add_subdirectory(engine)

target_include_directories(amber-engine PUBLIC ${CMAKE_SOURCE_DIR})
set_target_properties(amber-engine PROPERTIES AUTOMOC ON AUTORCC ON)
target_compile_definitions(amber-engine PUBLIC ${AMBER_DEFINITIONS})

# No Qt6::Widgets / Qt6::OpenGLWidgets here: engine code must build without the QtWidgets include paths (the UI
# lives in UI_SOURCES below and goes through amber::app_ctx).
target_link_libraries(amber-engine PUBLIC
  Qt6::Core Qt6::Gui Qt6::GuiPrivate Qt6::Multimedia Qt6::ShaderToolsPrivate Qt6::Svg
  FFMPEG::avutil FFMPEG::avcodec FFMPEG::avformat FFMPEG::avfilter
  FFMPEG::swscale FFMPEG::swresample
  $<$<AND:$<PLATFORM_ID:Linux>,$<BOOL:${X11_FOUND}>>:${X11_LIBRARIES}>
)

set(UI_SOURCES
  dialogs/aboutdialog.cpp dialogs/aboutdialog.h
  dialogs/actionsearch.cpp dialogs/actionsearch.h
  dialogs/advancedvideodialog.cpp dialogs/advancedvideodialog.h
  dialogs/autocutsilencedialog.cpp dialogs/autocutsilencedialog.h
  dialogs/clippropertiesdialog.cpp dialogs/clippropertiesdialog.h
  dialogs/debugdialog.cpp dialogs/debugdialog.h
  dialogs/demonotice.cpp dialogs/demonotice.h
  dialogs/exportdialog.cpp dialogs/exportdialog.h
  dialogs/exportsavepresetdialog.cpp dialogs/exportsavepresetdialog.h
  dialogs/footagerelinkdialog.cpp dialogs/footagerelinkdialog.h
  dialogs/keyframepropertiesdialog.cpp dialogs/keyframepropertiesdialog.h
  dialogs/loaddialog.cpp dialogs/loaddialog.h
  dialogs/markerpropertiesdialog.cpp dialogs/markerpropertiesdialog.h
  dialogs/mediapropertiesdialog.cpp dialogs/mediapropertiesdialog.h
  dialogs/newsequencedialog.cpp dialogs/newsequencedialog.h
  dialogs/preferencesdialog.cpp dialogs/preferencesdialog.h
  dialogs/proxydialog.cpp dialogs/proxydialog.h
  dialogs/renderqueuedialog.cpp dialogs/renderqueuedialog.h
  dialogs/replaceclipmediadialog.cpp dialogs/replaceclipmediadialog.h
  dialogs/shadertoyimportdialog.cpp dialogs/shadertoyimportdialog.h
  dialogs/speeddialog.cpp dialogs/speeddialog.h
  dialogs/subtitleeditor.cpp dialogs/subtitleeditor.h
  dialogs/texteditdialog.cpp dialogs/texteditdialog.h
  dialogs/welcomedialog.cpp dialogs/welcomedialog.h
  effects/ui/boolfieldwidget.cpp effects/ui/boolfieldwidget.h
  effects/ui/buttonfieldwidget.cpp effects/ui/buttonfieldwidget.h
  effects/ui/colorfieldwidget.cpp effects/ui/colorfieldwidget.h
  effects/ui/combofieldwidget.cpp effects/ui/combofieldwidget.h
  effects/ui/curvefieldwidget.cpp effects/ui/curvefieldwidget.h
  effects/ui/doublefieldwidget.cpp effects/ui/doublefieldwidget.h
  effects/ui/effectfieldwidget.cpp effects/ui/effectfieldwidget.h
  effects/ui/effectfieldwidgetfactory.cpp
  effects/ui/filefieldwidget.cpp effects/ui/filefieldwidget.h
  effects/ui/fontfieldwidget.cpp effects/ui/fontfieldwidget.h
  effects/ui/gradientrampfieldwidget.cpp effects/ui/gradientrampfieldwidget.h
  effects/ui/labelfieldwidget.cpp effects/ui/labelfieldwidget.h
  effects/ui/stringfieldwidget.cpp effects/ui/stringfieldwidget.h
  global/global.cpp global/global.h
  panels/effectcontrols.cpp panels/effectcontrols.h
  panels/grapheditor.cpp panels/grapheditor.h
  panels/panels.cpp panels/panels.h
  panels/project.cpp panels/project.h
  panels/scopespanel.cpp panels/scopespanel.h
  panels/undohistorypanel.cpp panels/undohistorypanel.h
  panels/timeline.cpp panels/timeline_clipboard.cpp panels/timeline_layout.cpp panels/timeline_layout.h panels/timeline_splitting.cpp panels/timeline_ui.cpp panels/timeline.h
  panels/viewer.cpp panels/viewer.h
  project/projectfilter.cpp project/projectfilter.h
  project/proxygenerator.cpp project/proxygenerator.h
  project/sourcescommon.cpp project/sourcescommon.h
  rendering/audio_ui.cpp rendering/audio_ui.h
  timeline/marker.cpp timeline/marker.h timeline/marker_range.cpp timeline/marker_range.h
  ui/appcontextimpl.cpp ui/appcontextimpl.h
  ui/audiomonitor.cpp ui/audiomonitor.h
  ui/blur.cpp ui/blur.h
  ui/checkbox_command.cpp ui/checkbox_command.h
  ui/clickablelabel.cpp ui/clickablelabel.h
  ui/collapsiblewidget.cpp ui/collapsiblewidget.h
  ui/colorlabel.cpp ui/colorlabel.h
  ui/columnedgridlayout.cpp ui/columnedgridlayout.h
  ui/colorbutton.cpp ui/colorbutton.h
  ui/comboboxex.cpp ui/comboboxex.h
  ui/curveeditor.cpp ui/curveeditor.h
  ui/decimalinput.h
  ui/cursors.cpp ui/cursors.h
  ui/effectui.cpp ui/effectui.h
  ui/embeddedfilechooser.cpp ui/embeddedfilechooser.h
  ui/flowlayout.cpp ui/flowlayout.h
  ui/focusfilter.cpp ui/focusfilter.h
  ui/fontcombobox.cpp ui/fontcombobox.h
  ui/gradientrampeditor.cpp ui/gradientrampeditor.h
  ui/graphview.cpp ui/graphview.h
  ui/icons.cpp ui/icons.h
  ui/keyframedrawing.cpp ui/keyframedrawing.h
  ui/keyframenavigator.cpp ui/keyframenavigator.h
  ui/keyframeview.cpp ui/keyframeview.h
  ui/labelslider.cpp ui/labelslider.h
  ui/layoutpresets.cpp ui/layoutpresets.h
  ui/mainwindow.cpp ui/mainwindow.h
  ui/mediaiconservice.cpp ui/mediaiconservice.h
  ui/menu.cpp ui/menu.h
  ui/menuhelper.cpp ui/menuhelper.h
  ui/panel.cpp ui/panel.h
  ui/playbutton.cpp ui/playbutton.h
  ui/rectangleselect.cpp ui/rectangleselect.h
  ui/rulerwidget.cpp ui/rulerwidget.h
  ui/resizablescrollbar.cpp ui/resizablescrollbar.h
  ui/scopewidget.cpp ui/scopewidget.h
  ui/scrollarea.cpp ui/scrollarea.h
  ui/sourceiconview.cpp ui/sourceiconview.h
  ui/sourcetable.cpp ui/sourcetable.h
  ui/styling.cpp ui/styling.h
  ui/texteditex.cpp ui/texteditex.h
  ui/timelineheader.cpp ui/timelineheader.h
  ui/timelinetools.h
  ui/timelinewidget.cpp ui/timelinewidget_ghosts.cpp ui/timelinewidget_menu.cpp ui/timelinewidget_paint.cpp ui/timelinewidget.h
  ui/trackheaderwidget.cpp ui/trackheaderwidget.h
  ui/viewercontainer.cpp ui/viewercontainer.h
  ui/viewerwidget.cpp ui/viewerwidget.h
  ui/viewerwindow.cpp ui/viewerwindow.h
  main.cpp
)

set(AMBER_RESOURCES
  cursors/cursors.qrc
  icons/icons.qrc
)

set(AMBER_EFFECTS
  effects/shaders/alphaadjust.frag
  effects/shaders/alphaadjust.xml
  effects/shaders/alpha_mask.frag
  effects/shaders/alpha_mask.xml
  effects/shaders/boxblur.frag
  effects/shaders/boxblur.xml
  effects/shaders/bulge.frag
  effects/shaders/bulge.xml
  effects/shaders/chromakey.frag
  effects/shaders/chromakey.xml
  effects/shaders/chromaticaberration.frag
  effects/shaders/chromaticaberration.xml
  effects/shaders/colorcorrection.frag
  effects/shaders/colorcorrection.xml
  effects/shaders/colorize.frag
  effects/shaders/colorize.xml
  effects/shaders/colorsel.frag
  effects/shaders/colorsel.xml
  effects/shaders/common.frag
  effects/shaders/common.vert
  effects/shaders/crop.frag
  effects/shaders/crop.xml
  effects/shaders/crossstitch.frag
  effects/shaders/crossstitch.xml
  effects/shaders/curves.frag
  effects/shaders/curves.xml
  effects/shaders/denoise.frag
  effects/shaders/denoise.xml
  effects/shaders/despill.frag
  effects/shaders/despill.xml
  effects/shaders/directionalblur.frag
  effects/shaders/directionalblur.xml
  effects/shaders/emboss.frag
  effects/shaders/emboss.xml
  effects/shaders/findedges.frag
  effects/shaders/findedges.xml
  effects/shaders/fisheye.frag
  effects/shaders/fisheye.xml
  effects/shaders/flip.frag
  effects/shaders/flip.xml
  effects/shaders/gaussianblur.frag
  effects/shaders/gaussianblur.xml
  effects/shaders/glow.frag
  effects/shaders/glow.xml
  effects/shaders/highlightcircle.frag
  effects/shaders/highlightcircle.xml
  effects/shaders/huesatbri.frag
  effects/shaders/huesatbri.xml
  effects/shaders/invert.frag
  effects/shaders/invert.xml
  effects/shaders/lenscorrection.frag
  effects/shaders/lenscorrection.xml
  effects/shaders/levels.frag
  effects/shaders/levels.xml
  effects/shaders/liftgammagain.frag
  effects/shaders/liftgammagain.xml
  effects/shaders/lumakey.frag
  effects/shaders/lumakey.xml
  effects/shaders/lut.frag
  effects/shaders/lut.xml
  effects/shaders/noise.frag
  effects/shaders/noise.xml
  effects/shaders/pixelate.frag
  effects/shaders/pixelate.xml
  effects/shaders/posterize.frag
  effects/shaders/posterize.xml
  effects/shaders/privacy_mask.frag
  effects/shaders/privacy_mask.xml
  effects/shaders/radialblur.frag
  effects/shaders/radialblur.xml
  effects/shaders/ripple.frag
  effects/shaders/ripple.xml
  effects/shaders/sphere.frag
  effects/shaders/sphere.xml
  effects/shaders/swirl.frag
  effects/shaders/swirl.xml
  effects/shaders/threshold.frag
  effects/shaders/threshold.xml
  effects/shaders/tile.frag
  effects/shaders/tile.xml
  effects/shaders/tint.frag
  effects/shaders/tint.xml
  effects/shaders/toonify.frag
  effects/shaders/toonify.xml
  effects/shaders/sharpen.frag
  effects/shaders/sharpen.xml
  effects/shaders/turbulentdisplacement.frag
  effects/shaders/turbulentdisplacement.xml
  effects/shaders/vignette.frag
  effects/shaders/vignette.xml
  effects/shaders/volumetriclight.frag
  effects/shaders/volumetriclight.xml
  effects/shaders/wave.frag
  effects/shaders/wave.xml
)

qt_add_translation(AMBER_QM_FILES
  ts/amber_ar.ts
  ts/amber_bs.ts
  ts/amber_cs.ts
  ts/amber_de.ts
  ts/amber_es.ts
  ts/amber_fr.ts
  ts/amber_it.ts
  ts/amber_ru.ts
  ts/amber_sr.ts
  ts/amber_id.ts
  ts/amber_tr.ts
  ts/amber_pt-BR.ts
  ts/amber_uk.ts
  ts/amber_zh-CN.ts
  ts/amber_zh-TW.ts
)

set(AMBER_TARGET "amber-editor")
if(APPLE)
  set(AMBER_TARGET "Amber")
endif()

# Windows: embed icon + version info via resources.rc, parse AMBER_VERSION into MAJOR/MINOR/PATCH
# for VS_VERSION_INFO. Falls back to 0.0.0 for "dev" or unparseable versions.
if(AMBER_TARGET_WINDOWS)
  string(REGEX MATCH "^([0-9]+)\\.([0-9]+)\\.([0-9]+)" _AMBER_VER_MATCH "${AMBER_VERSION}")
  if(CMAKE_MATCH_1)
    set(AMBER_VER_MAJOR "${CMAKE_MATCH_1}")
    set(AMBER_VER_MINOR "${CMAKE_MATCH_2}")
    set(AMBER_VER_PATCH "${CMAKE_MATCH_3}")
  else()
    set(AMBER_VER_MAJOR 0)
    set(AMBER_VER_MINOR 0)
    set(AMBER_VER_PATCH 0)
  endif()

  set(WINRES_DIR "${CMAKE_BINARY_DIR}/winres")
  configure_file(
    "${CMAKE_SOURCE_DIR}/../packaging/windows/version.h.in"
    "${WINRES_DIR}/version.h"
    @ONLY
  )
  file(COPY
    "${CMAKE_SOURCE_DIR}/../packaging/windows/resources.rc"
    "${CMAKE_SOURCE_DIR}/../packaging/windows/amber.ico"
    "${CMAKE_SOURCE_DIR}/../packaging/windows/olive_ove.ico"
    DESTINATION "${WINRES_DIR}"
  )
  list(APPEND AMBER_RESOURCES "${WINRES_DIR}/resources.rc")
endif()

add_executable(${AMBER_TARGET}
  ${UI_SOURCES}
  ${AMBER_RESOURCES}
  ${AMBER_EFFECTS}
  ${AMBER_QM_FILES}
)

# Windows GUI subsystem: WIN32_EXECUTABLE only activates when CMake's WIN32 var
# is TRUE, which it isn't reliably on Fedora's mingw64 toolchain. Add -mwindows
# to the linker explicitly so the exe doesn't spawn a console window. Qt6::Core
# transitively links Qt6::EntryPoint which provides the WinMain → main shim.
if(AMBER_TARGET_WINDOWS)
  set_target_properties(${AMBER_TARGET} PROPERTIES WIN32_EXECUTABLE TRUE)
  target_link_options(${AMBER_TARGET} PRIVATE -mwindows)
endif()

target_link_libraries(${AMBER_TARGET} PRIVATE
  amber-engine
  $<$<NOT:$<BOOL:${AMBER_TARGET_WINDOWS}>>:OpenGL::GL>
  Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets Qt6::Svg
  $<$<AND:$<PLATFORM_ID:Linux>,$<BOOL:${X11_FOUND}>>:${X11_LIBRARIES}>
)

if(AMBER_TARGET_WINDOWS AND OPENCOLORIO_FOUND)
  target_link_libraries(${AMBER_TARGET} PRIVATE OpenColorIO)
endif()

if(WAYLAND_CLIENT_INCLUDE_DIR AND WAYLAND_CLIENT_LIBRARY)
  target_include_directories(${AMBER_TARGET} PRIVATE ${WAYLAND_CLIENT_INCLUDE_DIR})
  target_link_libraries(${AMBER_TARGET} PRIVATE ${WAYLAND_CLIENT_LIBRARY})
  target_compile_definitions(${AMBER_TARGET} PRIVATE AMBER_HAS_WAYLAND_CLIENT=1)
elseif(UNIX AND NOT APPLE AND NOT AMBER_TARGET_WINDOWS)
  message(STATUS "wayland-client not found: no Wayland window decoration check (#85)")
endif()

# Link-time optimization for Release builds (recovers overhead from function decomposition). On amber-engine too:
# its objects make up most of the executable, and LTO across the whole program saves ~360 KiB.
include(CheckIPOSupported)
check_ipo_supported(RESULT ipo_supported OUTPUT ipo_error)
if(ipo_supported)
  set_property(TARGET ${AMBER_TARGET} amber-engine PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
endif()

# Binary size: Release builds everything at -Os except the per-frame / per-sample hot paths below, which keep -O3
# (at -O2 or -Os the audio DSP, scopes and CPU text-shadow blur loops run 30-65 % slower). New hot loop: add its file.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(${AMBER_TARGET} PRIVATE $<$<CONFIG:Release>:-Os>)
  target_compile_options(amber-engine PRIVATE $<$<CONFIG:Release>:-Os>)
  get_target_property(_amber_hot amber-engine SOURCES)
  list(APPEND _amber_hot ${UI_SOURCES})
  list(FILTER _amber_hot INCLUDE REGEX "(^|/)(core/(audiodsp|audio|audiometer|scopes|alpha|blur|curves|gradientramp)|rendering/(audio|audio_ui|renderfunctions|renderthread|exportthread|recordingtap|rhiresourcecache)|engine/(cacher|cacher_video|cacher_audio|clip|sequence)|effects/(effect|transition|keyframe|effectrow|effectfield)|effects/internal/[a-z0-9]+|ui/(viewerwidget|timelinewidget_paint|scopewidget|audiomonitor))\\.cpp$")
  set_source_files_properties(${_amber_hot} PROPERTIES COMPILE_OPTIONS $<$<CONFIG:Release>:-O3>)
  # MinGW GCC (12-14 at least) ICEs in binds_to_current_def_p when linking -Os objects with LTO: GCC PR 106103.
  # -Os enables ctor/dtor decloning, which triggers it; turning only that off keeps the rest of -Os + LTO.
  if(AMBER_TARGET_WINDOWS AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(${AMBER_TARGET} PRIVATE $<$<CONFIG:Release>:-fno-declone-ctor-dtor>)
    target_compile_options(amber-engine PRIVATE $<$<CONFIG:Release>:-fno-declone-ctor-dtor>)
  endif()
endif()

# Test suite (only when not cross-compiling)
if(NOT CMAKE_CROSSCOMPILING)
  enable_testing()
  add_subdirectory(tests)
endif()

qt_add_shaders(amber-engine "amber_shaders"
  PREFIX "/shaders"
  GLSL "150"
  BASE "rendering/shaders"
  FILES
    rendering/shaders/common.vert
    rendering/shaders/passthrough.frag
    rendering/shaders/yuv2rgb.frag
    rendering/shaders/blending.frag
    rendering/shaders/premultiply.frag
    rendering/shaders/dropshadow.frag
)

# Copy shader effects next to the binary so dev builds find them
add_custom_command(TARGET ${AMBER_TARGET} POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${AMBER_TARGET}>/effects"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${AMBER_EFFECTS} "$<TARGET_FILE_DIR:${AMBER_TARGET}>/effects"
  WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
  COMMENT "Copying shader effects to build directory"
)

file(GLOB AMBER_EXPORT_PRESETS "${CMAKE_CURRENT_SOURCE_DIR}/exportpresets/*")
add_custom_command(TARGET ${AMBER_TARGET} POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${AMBER_TARGET}>/exportpresets"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${AMBER_EXPORT_PRESETS} "$<TARGET_FILE_DIR:${AMBER_TARGET}>/exportpresets"
  COMMENT "Copying export presets to build directory"
)

if(APPLE)
  target_compile_definitions(${AMBER_TARGET} PRIVATE GL_SILENCE_DEPRECATION)
endif()

set(CMAKE_INCLUDE_CURRENT_DIR ON)

if(DOXYGEN_FOUND AND BUILD_DOXYGEN)
  set(DOXYGEN_PROJECT_NAME "Amber")
  set(DOXYGEN_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/docs")
  set(DOXYGEN_EXTRACT_ALL "YES")
  set(DOXYGEN_EXTRACT_PRIVATE "YES")
  doxygen_add_docs(docs ALL ${UI_SOURCES})
endif()

if(UNIX AND NOT APPLE)
  install(TARGETS ${AMBER_TARGET} RUNTIME DESTINATION bin)
  install(FILES ${AMBER_EFFECTS} DESTINATION share/amber-editor/effects)
  install(FILES ${AMBER_EXPORT_PRESETS} DESTINATION share/amber-editor/exportpresets)
  install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/../LICENSE DESTINATION share/amber-editor)
  install(FILES ${CMAKE_SOURCE_DIR}/../packaging/linux/org.ambervideoeditor.Amber.desktop DESTINATION share/applications)
  install(FILES ${CMAKE_SOURCE_DIR}/../packaging/linux/org.ambervideoeditor.Amber.appdata.xml DESTINATION share/metainfo)
  install(FILES ${CMAKE_SOURCE_DIR}/../packaging/linux/org.ambervideoeditor.Amber.xml DESTINATION share/mime/packages)
  install(FILES ${CMAKE_SOURCE_DIR}/../packaging/linux/icons/16x16/org.ambervideoeditor.Amber.png DESTINATION share/icons/hicolor/16x16/apps)
  install(FILES ${CMAKE_SOURCE_DIR}/../packaging/linux/icons/32x32/org.ambervideoeditor.Amber.png DESTINATION share/icons/hicolor/32x32/apps)
  install(FILES ${CMAKE_SOURCE_DIR}/../packaging/linux/icons/48x48/org.ambervideoeditor.Amber.png DESTINATION share/icons/hicolor/48x48/apps)
  install(FILES ${CMAKE_SOURCE_DIR}/../packaging/linux/icons/64x64/org.ambervideoeditor.Amber.png DESTINATION share/icons/hicolor/64x64/apps)
  install(FILES ${CMAKE_SOURCE_DIR}/../packaging/linux/icons/128x128/org.ambervideoeditor.Amber.png DESTINATION share/icons/hicolor/128x128/apps)
  install(FILES ${CMAKE_SOURCE_DIR}/../packaging/linux/icons/256x256/org.ambervideoeditor.Amber.png DESTINATION share/icons/hicolor/256x256/apps)
  install(FILES ${CMAKE_SOURCE_DIR}/../packaging/linux/icons/512x512/org.ambervideoeditor.Amber.png DESTINATION share/icons/hicolor/512x512/apps)
  install(FILES ${CMAKE_SOURCE_DIR}/../packaging/linux/icons/16x16/application-vnd.olive-project.png DESTINATION share/icons/hicolor/16x16/mimetypes)
  install(FILES ${CMAKE_SOURCE_DIR}/../packaging/linux/icons/32x32/application-vnd.olive-project.png DESTINATION share/icons/hicolor/32x32/mimetypes)
  install(FILES ${CMAKE_SOURCE_DIR}/../packaging/linux/icons/48x48/application-vnd.olive-project.png DESTINATION share/icons/hicolor/48x48/mimetypes)
  install(FILES ${CMAKE_SOURCE_DIR}/../packaging/linux/icons/64x64/application-vnd.olive-project.png DESTINATION share/icons/hicolor/64x64/mimetypes)
  install(FILES ${CMAKE_SOURCE_DIR}/../packaging/linux/icons/128x128/application-vnd.olive-project.png DESTINATION share/icons/hicolor/128x128/mimetypes)
  install(FILES ${CMAKE_SOURCE_DIR}/../packaging/linux/icons/256x256/application-vnd.olive-project.png DESTINATION share/icons/hicolor/256x256/mimetypes)
  install(FILES ${CMAKE_SOURCE_DIR}/../packaging/linux/icons/512x512/application-vnd.olive-project.png DESTINATION share/icons/hicolor/512x512/mimetypes)
  install(FILES ${AMBER_QM_FILES} DESTINATION share/amber-editor/ts)
endif()
