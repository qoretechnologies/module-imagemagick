cmake_minimum_required(VERSION 3.5...3.31)

project(qore-imagemagick-module)

set(VERSION_MAJOR 1)
set(VERSION_MINOR 2)
set(VERSION_PATCH 2)

set(PROJECT_VERSION "${VERSION_MAJOR}.${VERSION_MINOR}.${VERSION_PATCH}")

if (${CMAKE_VERSION} VERSION_GREATER_EQUAL "3.12.0")
    cmake_policy(SET CMP0074 NEW)

    if (${CMAKE_VERSION} VERSION_GREATER_EQUAL "3.18.0")
        cmake_policy(SET CMP0053 NEW)
    endif()
endif()

cmake_policy(SET CMP0042 NEW)

if (UNIX AND NOT APPLE)
    set(LINUX TRUE)
endif()

include(GNUInstallDirs)

find_package(Qore 2.0 REQUIRED)
find_package(ZLIB REQUIRED)

# Find ImageMagick 7 MagickWand library via pkg-config
include(FindPkgConfig)

# Macro to search for MagickWand 7 .pc files
macro(_find_magickwand)
    pkg_check_modules(MAGICKWAND QUIET MagickWand-7.Q16HDRI)
    if (NOT MAGICKWAND_FOUND)
        pkg_check_modules(MAGICKWAND QUIET MagickWand-7.Q16)
    endif()
    if (NOT MAGICKWAND_FOUND)
        # Try generic name but verify it's IM7
        pkg_check_modules(MAGICKWAND QUIET MagickWand)
        if (MAGICKWAND_FOUND AND MAGICKWAND_VERSION VERSION_LESS "7.0")
            set(MAGICKWAND_FOUND FALSE)
        endif()
    endif()
endmacro()

_find_magickwand()

# If not found, search common non-standard ImageMagick 7 installation paths
if (NOT MAGICKWAND_FOUND)
    set(_IM7_EXTRA_PC_PATHS
        /opt/local/lib/ImageMagick7/lib/pkgconfig   # MacPorts
        /opt/homebrew/opt/imagemagick/lib/pkgconfig  # Homebrew (Apple Silicon)
        /usr/local/opt/imagemagick/lib/pkgconfig     # Homebrew (Intel)
    )
    foreach(_pc_path ${_IM7_EXTRA_PC_PATHS})
        if (IS_DIRECTORY "${_pc_path}")
            file(GLOB _im7_pc_files "${_pc_path}/MagickWand-7*.pc" "${_pc_path}/MagickWand.pc")
            if (_im7_pc_files)
                set(ENV{PKG_CONFIG_PATH} "${_pc_path}:$ENV{PKG_CONFIG_PATH}")
                message(STATUS "Added ${_pc_path} to PKG_CONFIG_PATH for ImageMagick 7 detection")
                _find_magickwand()
                if (MAGICKWAND_FOUND)
                    break()
                endif()
            endif()
        endif()
    endforeach()
endif()

if (NOT MAGICKWAND_FOUND)
    message(FATAL_ERROR "MagickWand 7+ library not found. Install ImageMagick 7 development packages.\n"
        "If ImageMagick 7 is installed in a non-standard location, set PKG_CONFIG_PATH to include\n"
        "the directory containing MagickWand-7.Q16HDRI.pc or MagickWand-7.Q16.pc.")
endif()
if (MAGICKWAND_FOUND AND MAGICKWAND_VERSION VERSION_LESS "7.0")
    message(FATAL_ERROR "ImageMagick 7+ required, found version ${MAGICKWAND_VERSION}. "
        "Install ImageMagick 7 development packages.")
endif()
message(STATUS "Found MagickWand: ${MAGICKWAND_LIBRARIES} (version ${MAGICKWAND_VERSION})")

# Check for deprecated/removed APIs
include(CheckSymbolExists)
set(CMAKE_REQUIRED_INCLUDES ${MAGICKWAND_INCLUDE_DIRS})
set(CMAKE_REQUIRED_LIBRARIES ${MAGICKWAND_LDFLAGS})
set(CMAKE_REQUIRED_FLAGS "${MAGICKWAND_CFLAGS_OTHER}")
check_symbol_exists(MagickReduceNoiseImage "MagickWand/MagickWand.h" HAVE_MAGICK_REDUCE_NOISE_IMAGE)
unset(CMAKE_REQUIRED_FLAGS)
unset(CMAKE_REQUIRED_INCLUDES)
unset(CMAKE_REQUIRED_LIBRARIES)
if (HAVE_MAGICK_REDUCE_NOISE_IMAGE)
    message(STATUS "MagickReduceNoiseImage: found")
else()
    message(STATUS "MagickReduceNoiseImage: not found (removed in IM 7.1+), reduceNoise() will use MagickStatisticImage")
endif()

# Check for C++11.
include(CheckCXXCompilerFlag)
CHECK_CXX_COMPILER_FLAG("-std=c++11" COMPILER_SUPPORTS_CXX11)
if(COMPILER_SUPPORTS_CXX11)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -std=c++11")
else()
    message(FATAL_ERROR "The compiler ${CMAKE_CXX_COMPILER} has no C++11 support. Please use a different C++ compiler.")
endif()

set(QPP_SRC
    src/QC_MagickImage.qpp
    src/QC_MagickDrawing.qpp
)

set(CPP_SRC
    src/imagemagick-module.cpp
    src/QoreMagickImage.cpp
    src/QoreMagickDrawing.cpp
    src/ImageMagickHelper.cpp
    src/ImageMemory.cpp
)

qore_wrap_qpp_value(QPP_SOURCES METALIST QPP_META_SRC DOXLIST QPP_DOX ${QPP_SRC})

set(module_name "imagemagick")

set(QMOD
    qlib/ImageMagickDataProvider
)

set(QORE_DOX_TMPL_SRC
  docs/mainpage.dox.tmpl
    docs/guide-imagemagickcolorspaces.dox.tmpl
    docs/guide-imagemagickcomposite.dox.tmpl
    docs/guide-imagemagickdataprovider.dox.tmpl
    docs/guide-imagemagickerrors.dox.tmpl
    docs/guide-imagemagickfilters.dox.tmpl
    docs/guide-imagemagickformats.dox.tmpl
    docs/guide-imagemagickgravity.dox.tmpl
    docs/guide-imagemagicknoise.dox.tmpl
    docs/guide-imagemagickquickstart.dox.tmpl
    docs/guide-imagemagickreleasenotes.dox.tmpl
    docs/guide-imagemagickreq.dox.tmpl
)

add_library(${module_name} MODULE ${CPP_SRC} ${QPP_SOURCES})

include_directories(${CMAKE_SOURCE_DIR}/src)
target_include_directories(${module_name} PRIVATE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>
    ${MAGICKWAND_INCLUDE_DIRS}
)
target_compile_options(${module_name} PRIVATE ${MAGICKWAND_CFLAGS_OTHER})
if (HAVE_MAGICK_REDUCE_NOISE_IMAGE)
    target_compile_definitions(${module_name} PRIVATE HAVE_MAGICK_REDUCE_NOISE_IMAGE)
endif()

add_custom_target(QORE_INC_FILES DEPENDS ${QORE_INC_SRC})
add_dependencies(${module_name} QORE_INC_FILES)

if (MAGICKWAND_LIBRARY_DIRS)
    target_link_directories(${module_name} PRIVATE ${MAGICKWAND_LIBRARY_DIRS})
endif()
target_link_libraries(${module_name} ${MAGICKWAND_LIBRARIES} ZLIB::ZLIB ${QORE_LIBRARY})

set(MODULE_DOX_INPUT ${CMAKE_CURRENT_BINARY_DIR}/mainpage.dox ${QPP_DOX})

if (DEFINED ENV{DOXYGEN_EXECUTABLE})
    set(DOXYGEN_EXECUTABLE $ENV{DOXYGEN_EXECUTABLE})
endif()

set(DOXYGEN_IMAGE_PATH "${CMAKE_SOURCE_DIR}/docs/images" CACHE STRING "Doxygen image path" FORCE)
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/images")
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/doxygen/qlib/ImageMagickDataProvider")
file(WRITE
    "${CMAKE_BINARY_DIR}/doxygen/qlib/ImageMagickDataProvider/imagemagick-logo.svg.dox.h"
    "/** @file imagemagick-logo.svg.dox.h\n    @brief ImageMagick DataProvider logo file.\n*/\n"
)
list(APPEND MODULE_DOX_INPUT
    ${CMAKE_CURRENT_BINARY_DIR}/guide-imagemagickcolorspaces.dox
    ${CMAKE_CURRENT_BINARY_DIR}/guide-imagemagickcomposite.dox
    ${CMAKE_CURRENT_BINARY_DIR}/guide-imagemagickdataprovider.dox
    ${CMAKE_CURRENT_BINARY_DIR}/guide-imagemagickerrors.dox
    ${CMAKE_CURRENT_BINARY_DIR}/guide-imagemagickfilters.dox
    ${CMAKE_CURRENT_BINARY_DIR}/guide-imagemagickformats.dox
    ${CMAKE_CURRENT_BINARY_DIR}/guide-imagemagickgravity.dox
    ${CMAKE_CURRENT_BINARY_DIR}/guide-imagemagicknoise.dox
    ${CMAKE_CURRENT_BINARY_DIR}/guide-imagemagickquickstart.dox
    ${CMAKE_CURRENT_BINARY_DIR}/guide-imagemagickreleasenotes.dox
    ${CMAKE_CURRENT_BINARY_DIR}/guide-imagemagickreq.dox
)
set(QORE_DOXYGEN_IMAGES
    "${CMAKE_SOURCE_DIR}/qlib/ImageMagickDataProvider/imagemagick-logo.svg"
)
qore_external_binary_module(${module_name} ${PROJECT_VERSION})

qore_dist(${PROJECT_VERSION})

qore_user_modules("${QMOD}")
qore_external_user_module("qlib/ImageMagickDataProvider" "")

# Reconcile the installed i18n catalog root against the fragments these modules
# currently own.  Installing catalogs is otherwise additive: a fragment installed by
# an earlier generation of these sources survives every later install, is still
# discovered, and makes catalog composition fail as soon as the current generation
# describes the same app differently.
#
# This must come after every call above that installs catalogs, both because those
# calls record the fragment set and because install() rules run in declaration order,
# which is what publishes the manifest after the fragments it describes.  Removals are
# scoped to this project, so fragments Qore and other products install into the same
# shared catalog root are untouched.  Guarded because the helper arrived in Qore 2.3.
if (COMMAND qore_finalize_catalog_install)
    qore_finalize_catalog_install()
endif()

# install qpp metadata files
if (COMMAND qore_install_qpp_metadata)
    qore_install_qpp_metadata(${module_name} ${QPP_META_SRC})
else()
    install(FILES ${QPP_META_SRC}
            DESTINATION ${CMAKE_INSTALL_DATADIR}/qore/metadata)
endif()

install(PROGRAMS bin/qimage DESTINATION ${CMAKE_INSTALL_BINDIR})

qore_config_info()

if (DOXYGEN_FOUND)
    qore_wrap_dox(QORE_DOX_SRC ${QORE_DOX_TMPL_SRC})
    add_custom_target(QORE_MOD_DOX_FILES DEPENDS ${QORE_DOX_SRC})
    add_custom_target(IMAGEMAGICK_CHECK_DOX_INPUTS
        COMMAND ${CMAKE_COMMAND}
            "-DDOX_INPUTS=${MODULE_DOX_INPUT}"
            -P "${CMAKE_SOURCE_DIR}/cmake/CheckDoxInputs.cmake"
        COMMENT "Verifying Doxygen input files"
        VERBATIM
    )
    add_dependencies(IMAGEMAGICK_CHECK_DOX_INPUTS ${module_name} QORE_MOD_DOX_FILES)
    add_dependencies(docs-module QORE_MOD_DOX_FILES IMAGEMAGICK_CHECK_DOX_INPUTS)
endif()

# Resolve links between the native API and all companion user modules.
if (DOXYGEN_FOUND)
    qore_binary_module_two_phase_docs(${module_name} "ImageMagickDataProvider")
    if (TARGET docs-module-final)
        add_dependencies(docs-module-final IMAGEMAGICK_CHECK_DOX_INPUTS)
    endif()
endif()
