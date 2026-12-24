# The PS5 game built on any computer (2026-12-24, the PS5 kit: the lead's option A). The payload SDK's own toolchain file
# goes through bash wrappers (bin/prospero-clang ...: Linux's bash, its llvm-config, unquoted paths); this one calls an
# LLVM's clang directly with the flags those wrappers add, so the same file serves Linux, the Mac (the official LLVM 21.1.8)
# and Windows (llvm-mingw's clang). Only compiling: the title is linked by ps5/game/link.sh.
#
#   -DCMAKE_TOOLCHAIN_FILE=<this> -DPS5_SDK=<the payload SDK's folder> -DPS5_LLVM=<an LLVM's folder: bin/clang ...>
#
# The flags: bin/prospero-clang's (-target x86_64-sie-ps5, -fno-stack-protector -fno-plt -femulated-tls,
# -fdenormal-fp-math=ieee); the search order its clang uses on Linux: target/include/c++/v1 (C++), the compiler's own
# headers, target/include, target/include_common.

set(PS5_SDK "" CACHE PATH "The PS5 payload SDK's folder (target/, ldscripts/)")
set(PS5_LLVM "" CACHE PATH "An LLVM with clang, llvm-ar, llvm-ranlib (bin/)")
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES PS5_SDK PS5_LLVM)   # (CMake's own test projects need them too)
if(NOT PS5_SDK OR NOT PS5_LLVM)
    message(FATAL_ERROR "ps5_kit.cmake: set PS5_SDK and PS5_LLVM")
endif()
set(PS5 TRUE)
set(PROSPERO TRUE)
set(CMAKE_SYSTEM_NAME FreeBSD)
set(CMAKE_SYSTEM_VERSION 9)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(CMAKE_CROSSCOMPILING 1)
if(CMAKE_HOST_WIN32)
    set(ps5_exe ".exe")
else()
    set(ps5_exe "")
endif()
set(CMAKE_C_COMPILER "${PS5_LLVM}/bin/clang${ps5_exe}")
set(CMAKE_CXX_COMPILER "${PS5_LLVM}/bin/clang++${ps5_exe}")
set(CMAKE_ASM_COMPILER "${PS5_LLVM}/bin/clang${ps5_exe}")
set(CMAKE_AR "${PS5_LLVM}/bin/llvm-ar${ps5_exe}" CACHE FILEPATH "")
set(CMAKE_RANLIB "${PS5_LLVM}/bin/llvm-ranlib${ps5_exe}" CACHE FILEPATH "")
set(CMAKE_C_COMPILER_TARGET x86_64-sie-ps5)
set(CMAKE_CXX_COMPILER_TARGET x86_64-sie-ps5)
set(CMAKE_ASM_COMPILER_TARGET x86_64-sie-ps5)
set(CMAKE_SYSROOT "${PS5_SDK}/target")
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)   # (no test program is linked: the title's link is link.sh's)
# bin/prospero-clang / prospero-clang++'s calls exactly, in their order (so the objects are the wrappers' own, byte for byte):
# their flags, then the build's, then --sysroot <SDK> last (it wins over CMake's --sysroot=<SDK>/target)
set(ps5_head "-fvisibility-nodllstorageclass=default -isysroot \"${PS5_SDK}\"")
set(ps5_tail "-fno-stack-protector -fno-plt -femulated-tls -fdenormal-fp-math=ieee")
# (in the compile rules, not *_FLAGS_INIT: a build that passes its own CMAKE_CXX_FLAGS - ours: the float flags - makes CMake
# drop the _INIT ones, and the PS5's header paths with them: 274 units without <cstdint>, the first try 2026-12-24)
set(CMAKE_C_COMPILE_OBJECT "<CMAKE_C_COMPILER> ${ps5_head} -isystem \"${PS5_SDK}/target/include\" ${ps5_tail} <DEFINES> <INCLUDES> <FLAGS> --sysroot \"${PS5_SDK}\" -o <OBJECT> -c <SOURCE>")
set(CMAKE_CXX_COMPILE_OBJECT "<CMAKE_CXX_COMPILER> ${ps5_head} -stdlib++-isystem \"${PS5_SDK}/target/include/c++/v1\" ${ps5_tail} -frtti -fexceptions <DEFINES> <INCLUDES> <FLAGS> --sysroot \"${PS5_SDK}\" -o <OBJECT> -c <SOURCE>")
set(CMAKE_ASM_COMPILE_OBJECT "<CMAKE_ASM_COMPILER> ${ps5_head} ${ps5_tail} <DEFINES> <INCLUDES> <FLAGS> --sysroot \"${PS5_SDK}\" -o <OBJECT> -c <SOURCE>")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
set(CMAKE_POSITION_INDEPENDENT_CODE ON CACHE BOOL "")
set(BUILD_SHARED_LIBS OFF CACHE INTERNAL "")
