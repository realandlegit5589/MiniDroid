# Software OpenGL ES 1.1 / 2.0 driver for the stock Galaxy S3 (Android 4.1)
# firmware, built from SwiftShader's legacy GLES front end with the Subzero
# JIT (ARM32).  Produces the three libraries Android 4.1's EGL loader expects
# for an egl.cfg entry "0 1 swiftshader":
#   libEGL_swiftshader.so  libGLESv1_CM_swiftshader.so  libGLESv2_swiftshader.so
#
# Configure with the NDK r23 toolchain (API 16, armeabi-v7a); see
# scripts/build-gles.sh.
cmake_minimum_required(VERSION 3.13)
project(minidroid_gles C CXX)

set(SWIFTSHADER_DIR "" CACHE PATH "SwiftShader checkout (commit 77edad29)")
set(JB_SYSTEM_CORE_INCLUDE "" CACHE PATH "Android 4.1 system/core/include")
set(JB_LIBHARDWARE_INCLUDE "" CACHE PATH "Android 4.1 hardware/libhardware/include")

# --- SwiftShader's JIT: Reactor (Subzero back end) + subzero + marl --------
# The SwiftShader top-level CMake always configures LLVM 10; only the pieces
# needed for the Subzero ARM32 JIT are added here.
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(ARCH "arm")
set(SWIFTSHADER_COMPILE_OPTIONS -Wno-unused-parameter -Wno-implicit-fallthrough)
set(WARNINGS_AS_ERRORS "")
set(THIRD_PARTY_DIR ${SWIFTSHADER_DIR}/third_party)
set(MARL_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(MARL_THIRD_PARTY_DIR ${THIRD_PARTY_DIR})

add_subdirectory(${THIRD_PARTY_DIR}/llvm-subzero llvm-subzero EXCLUDE_FROM_ALL)
# llvm-subzero's own CMake adds no config headers for Android: use
# SwiftShader's Android set, with config.h overridden for bionic API 16
# (no futimens, futimes or posix_fallocate).
target_include_directories(llvm-subzero BEFORE PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/llvm-subzero-config)
target_include_directories(llvm-subzero PUBLIC
    ${THIRD_PARTY_DIR}/llvm-subzero/build/Android/include)
add_subdirectory(${THIRD_PARTY_DIR}/subzero subzero EXCLUDE_FROM_ALL)
add_subdirectory(${THIRD_PARTY_DIR}/marl marl EXCLUDE_FROM_ALL)
add_subdirectory(${SWIFTSHADER_DIR}/src/Reactor Reactor EXCLUDE_FROM_ALL)

set(SS ${SWIFTSHADER_DIR}/src)

set(COMMON_SRCS
    Common/Configurator.cpp Common/CPUID.cpp Common/DebugAndroid.cpp
    Common/GrallocAndroid.cpp Common/Half.cpp Common/Math.cpp Common/Memory.cpp
    Common/Resource.cpp Common/SharedLibrary.cpp Common/Socket.cpp
    Common/Thread.cpp Common/Timer.cpp
    Main/Config.cpp Main/FrameBuffer.cpp Main/FrameBufferAndroid.cpp
    Main/SwiftConfig.cpp
    Renderer/Blitter.cpp Renderer/Clipper.cpp Renderer/Color.cpp
    Renderer/Context.cpp Renderer/ETC_Decoder.cpp Renderer/Matrix.cpp
    Renderer/PixelProcessor.cpp Renderer/Plane.cpp Renderer/Point.cpp
    Renderer/QuadRasterizer.cpp Renderer/Renderer.cpp Renderer/Sampler.cpp
    Renderer/SetupProcessor.cpp Renderer/Surface.cpp Renderer/TextureStage.cpp
    Renderer/Vector.cpp Renderer/VertexProcessor.cpp
    Shader/Constants.cpp Shader/PixelPipeline.cpp Shader/PixelProgram.cpp
    Shader/PixelRoutine.cpp Shader/PixelShader.cpp Shader/SamplerCore.cpp
    Shader/SetupRoutine.cpp Shader/Shader.cpp Shader/ShaderCore.cpp
    Shader/VertexPipeline.cpp Shader/VertexProgram.cpp Shader/VertexRoutine.cpp
    Shader/VertexShader.cpp
    OpenGL/common/Image.cpp OpenGL/common/Object.cpp OpenGL/common/MatrixStack.cpp
)
list(TRANSFORM COMMON_SRCS PREPEND ${SS}/)

file(GLOB COMPILER_SRCS
    ${SS}/OpenGL/compiler/preprocessor/*.cpp
    ${SS}/OpenGL/compiler/*.cpp)
list(FILTER COMPILER_SRCS EXCLUDE REGEX "ossource_win\\.cpp$")

set(EGL_SRCS Config.cpp Display.cpp Surface.cpp libEGL.cpp main.cpp)
list(TRANSFORM EGL_SRCS PREPEND ${SS}/OpenGL/libEGL/)

set(GLESV2_SRCS
    Buffer.cpp Context.cpp Device.cpp Fence.cpp Framebuffer.cpp
    IndexDataManager.cpp libGLESv2.cpp libGLESv3.cpp main.cpp entry_points.cpp
    Program.cpp Query.cpp Renderbuffer.cpp ResourceManager.cpp Shader.cpp
    Texture.cpp TransformFeedback.cpp utilities.cpp VertexArray.cpp
    VertexDataManager.cpp)
list(TRANSFORM GLESV2_SRCS PREPEND ${SS}/OpenGL/libGLESv2/)

set(GLESCM_SRCS
    Buffer.cpp Context.cpp Device.cpp Framebuffer.cpp IndexDataManager.cpp
    libGLES_CM.cpp main.cpp Renderbuffer.cpp ResourceManager.cpp Texture.cpp
    utilities.cpp VertexDataManager.cpp)
list(TRANSFORM GLESCM_SRCS PREPEND ${SS}/OpenGL/libGLES_CM/)

set(GLES_DEFINES
    ANDROID_PLATFORM_SDK_VERSION=16
    HAVE_SYS_UIO_H
    _GNU_SOURCE __STDC_LIMIT_MACROS __STDC_CONSTANT_MACROS __STDC_FORMAT_MACROS
    NO_SANITIZE_FUNCTION=
    ANGLE_DISABLE_TRACE
    EGLAPI= GL_API= GL_APICALL=
    EGL_EGLEXT_PROTOTYPES GL_GLEXT_PROTOTYPES
)
set(GLES_INCLUDES
    ${CMAKE_CURRENT_SOURCE_DIR}/compat
    ${SS} ${SS}/OpenGL ${SWIFTSHADER_DIR}/include
    ${JB_SYSTEM_CORE_INCLUDE} ${JB_LIBHARDWARE_INCLUDE}
)
set(GLES_OPTIONS
    -Wno-implicit-fallthrough -Wno-unused-parameter -Wno-unused-local-typedef
    -Wno-sign-promo -Wno-non-virtual-dtor -Wno-format -Wno-deprecated-declarations
    -fomit-frame-pointer -ffunction-sections -fdata-sections
)

function(gles_target t)
    target_compile_definitions(${t} PRIVATE ${GLES_DEFINES} ${ARGN})
    target_include_directories(${t} PRIVATE ${GLES_INCLUDES})
    target_compile_options(${t} PRIVATE ${GLES_OPTIONS})
    set_target_properties(${t} PROPERTIES POSITION_INDEPENDENT_CODE ON)
endfunction()

add_library(sw_common STATIC ${COMMON_SRCS})
gles_target(sw_common LOG_TAG="swiftshader")
target_link_libraries(sw_common PUBLIC ReactorSubzero)

add_library(sw_compiler STATIC ${COMPILER_SRCS})
gles_target(sw_compiler LOG_TAG="swiftshader_compiler")

# libcutils / libhardware exist on every Android device but not in the NDK:
# link against stand-ins with the same sonames (stubs/), never installed.
add_library(cutils SHARED stubs/cutils.c)
add_library(hardware SHARED stubs/hardware.c)
set_target_properties(cutils hardware PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/stubs)
set(JB_LIBS hardware cutils -llog -ldl)

add_library(EGL_swiftshader SHARED ${EGL_SRCS})
gles_target(EGL_swiftshader LOG_TAG="libEGL_swiftshader")
target_link_libraries(EGL_swiftshader PRIVATE sw_common ${JB_LIBS}
    -Wl,--version-script=${SS}/OpenGL/libEGL/libEGL.lds -Wl,--gc-sections)

add_library(GLESv2_swiftshader SHARED ${GLESV2_SRCS})
gles_target(GLESv2_swiftshader LOG_TAG="libGLESv2_swiftshader")
target_link_libraries(GLESv2_swiftshader PRIVATE sw_compiler sw_common ${JB_LIBS}
    -Wl,--version-script=${SS}/OpenGL/libGLESv2/libGLESv2.lds -Wl,--gc-sections)

add_library(GLESv1_CM_swiftshader SHARED ${GLESCM_SRCS})
gles_target(GLESv1_CM_swiftshader LOG_TAG="libGLES_CM_swiftshader")
target_link_libraries(GLESv1_CM_swiftshader PRIVATE sw_common ${JB_LIBS}
    -Wl,--version-script=${SS}/OpenGL/libGLES_CM/libGLES_CM.lds -Wl,--gc-sections)

# --- "minidroid" dispatch driver (shim/shim.c) -----------------------------
# Trampolines that bind to libGLES_android in SurfaceFlinger/bootanimation
# and to SwiftShader elsewhere; egl.cfg names this driver.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
enable_language(ASM)
foreach(api EGL GLESv1_CM GLESv2)
    string(TOLOWER ${api} syms)
    set(tramp ${CMAKE_CURRENT_BINARY_DIR}/trampolines_${api}.S)
    add_custom_command(OUTPUT ${tramp}
        COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/shim/gen_trampolines.py
                ${CMAKE_CURRENT_SOURCE_DIR}/shim/${syms}.syms ${tramp}
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shim/gen_trampolines.py
                ${CMAKE_CURRENT_SOURCE_DIR}/shim/${syms}.syms)
    add_library(${api}_minidroid SHARED shim/shim.c ${tramp})
    target_compile_definitions(${api}_minidroid PRIVATE SHIM_API=${api})
    set_source_files_properties(${tramp} PROPERTIES COMPILE_OPTIONS "-marm")
    target_link_libraries(${api}_minidroid PRIVATE cutils -llog -ldl)
endforeach()
