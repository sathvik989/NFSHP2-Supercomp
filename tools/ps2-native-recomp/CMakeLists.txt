cmake_minimum_required(VERSION 3.20)
project(ps2-native-recomp CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(PS2_GENERATED "" CACHE PATH "Folder with the C++ generated for a game")
# (H137, NATIVE_ENGINE_PLAN.md "S") the PC's float unit in the PS2's mode across the generated game code: OFF by default (a
# prototype for the lead's decision). The runtime AND the game must be built with it (the guards are the runtime's).
option(PS2_FPMODE "The PC's float unit in the PS2's mode across generated game code (ps2/fpmode.hpp)" OFF)
if(PS2_FPMODE)
    add_compile_definitions(PS2_FPMODE)
endif()
set(PS2_RUNTIME_LIB "" CACHE FILEPATH "libps2runtime.a built earlier from this source tree (scripts/runtime.sh); a game links it instead of compiling the runtime again")
set(PS2_NATIVE_DIR "" CACHE PATH "Folder with a game port's native replacements (runtime/include/ps2/native.hpp), linked into ps2run")
set(PS2_GAME "" CACHE STRING "Which build of the game the native replacements are made for: they see PS2_GAME_<name> (empty: the PS2_GENERATED folder's name, e.g. nfshp2beta)")

# (H145, PS5_PORT.md) the platform under the runner: linux (the PC) or ps5 (a native PS5 title: configured with the payload
# SDK's toolchain file, which sets PS5; built by the game project's ps5/game/build.sh, linked by its link.sh). The PS5 build
# has no tools, no live translators (no compiler on the console), no SDL, no jemalloc; the code sees PS2_PLATFORM_PS5.
if(PS5)
    set(PS2_PLATFORM_DEFAULT "ps5")
else()
    set(PS2_PLATFORM_DEFAULT "linux")
endif()
set(PS2_PLATFORM "${PS2_PLATFORM_DEFAULT}" CACHE STRING "The platform under the runner: linux or ps5")
set(PS2_PS5 OFF)
if(PS2_PLATFORM STREQUAL "ps5")
    set(PS2_PS5 ON)
    add_compile_definitions(PS2_PLATFORM_PS5 PS2_NO_LIVE)
    set(PS2_PS5_VULKAN_INCLUDE "" CACHE PATH "PS5: the folder with vulkan/vulkan.h (the title template's external/)")
    set(PS2_PS5_VOLK_DIR "" CACHE PATH "PS5: the folder with volk.h / volk.c (the Vulkan commands as pointers filled from the driver linked into the title)")
    set(PS2_PS5_LINK "" CACHE FILEPATH "PS5: the script that links, signs and packages the title (ps5/game/link.sh): BUILD_DIR then the objects and archives")
    # Rust for the console: FreeBSD underneath, but a title has no native thread-local storage (the C++ side is built
    # -femulated-tls), so the ready-made x86_64-unknown-freebsd std does not link ("STT_TLS symbol but no PT_TLS segment").
    # The target file says has-thread-local false; std is built from source for it (nightly: -Zbuild-std)
    set(PS2_RUST_TARGET_JSON "" CACHE FILEPATH "PS5: the Rust target file of the crates (the game project's ps5/game/rust/x86_64-sie-ps5-std.json)")
    # (2026-12-24, the PS5 kit) the crates' console archives made once (libps2_shaderc.a, libnfs_rust_assets.a): no cargo, no
    # nightly on the computer that builds the title (the Mac's and Windows' installers)
    set(PS2_RUST_PREBUILT "" CACHE PATH "PS5: a folder with the Rust crates' console archives, used instead of building them")
    get_filename_component(PS2_RUST_TARGET "${PS2_RUST_TARGET_JSON}" NAME_WE)
    set(PS2_PS5_SYSROOT "${CMAKE_SYSROOT}")
endif()
# cargo's arguments and output folder for the platform's Rust target (the PC: the host's, as before)
if(PS2_PS5)
    # a dated nightly, not "nightly": a rustup update must not change how std builds under the PS5 title
    set(PS2_RUST_TOOLCHAIN "nightly-2026-12-14" CACHE STRING "PS5: the rustup toolchain that builds the crates and std (rustup toolchain install <it> --profile minimal --component rust-src)")
    set(PS2_CARGO_TOOLCHAIN +${PS2_RUST_TOOLCHAIN})
    set(PS2_CARGO_TARGET_ARGS -Zbuild-std=std,panic_abort -Zjson-target-spec --target "${PS2_RUST_TARGET_JSON}")
    set(PS2_CARGO_PROFILE_OUT "${PS2_RUST_TARGET}/release")
    # bindgen (native/rust/render's build.rs) reads the C ABI with the console's headers, not the PC's, as FreeBSD's
    set(PS2_CARGO_ENV ${CMAKE_COMMAND} -E env "BINDGEN_EXTRA_CLANG_ARGS=--target=x86_64-unknown-freebsd --sysroot=${PS2_PS5_SYSROOT}")
elseif(WIN32 AND CMAKE_CROSSCOMPILING)  # (cmake/windows.cmake)
    set(PS2_CARGO_TOOLCHAIN "")
    set(PS2_CARGO_TARGET_ARGS --target x86_64-pc-windows-gnullvm)
    set(PS2_CARGO_PROFILE_OUT "x86_64-pc-windows-gnullvm/release")
    set(PS2_CARGO_ENV ${CMAKE_COMMAND} -E env "BINDGEN_EXTRA_CLANG_ARGS=--target=x86_64-w64-mingw32 --sysroot=${PS2_WIN_TOOLS}/llvm-mingw/x86_64-w64-mingw32")
elseif(APPLE AND CMAKE_CROSSCOMPILING)  # (cmake/macos.cmake)
    set(PS2_CARGO_TOOLCHAIN "")
    set(mac_rust x86_64-apple-darwin)
    set(mac_clang x86_64-apple-macos13.0)
    if(PS2_MAC_ARM)
        set(mac_rust aarch64-apple-darwin)
        set(mac_clang arm64-apple-macos13.0)
    endif()
    set(PS2_CARGO_TARGET_ARGS --target ${mac_rust})
    set(PS2_CARGO_PROFILE_OUT "${mac_rust}/release")
    set(PS2_CARGO_ENV ${CMAKE_COMMAND} -E env "BINDGEN_EXTRA_CLANG_ARGS=--target=${mac_clang} -nostdlibinc -isystem ${PS2_MAC_TOOLS}/zig/lib/libc/include/any-darwin-any" MACOSX_DEPLOYMENT_TARGET=13.0)
else()
    set(PS2_CARGO_TOOLCHAIN "")
    set(PS2_CARGO_TARGET_ARGS "")
    set(PS2_CARGO_PROFILE_OUT "release")
    set(PS2_CARGO_ENV "")
endif()

# cargo's output folder, shared by every crate: -DPS2_CARGO_TARGET_DIR=... or the CARGO_TARGET_DIR environment variable at
# configure time; empty: each crate's own target/ beside its Cargo.toml, as before. Always given to cargo as --target-dir,
# so the libraries are where this file looks for them whatever the environment says at build time
if(DEFINED ENV{CARGO_TARGET_DIR} AND NOT "$ENV{CARGO_TARGET_DIR}" STREQUAL "")
    set(PS2_CARGO_TARGET_DIR_DEFAULT "$ENV{CARGO_TARGET_DIR}")
else()
    set(PS2_CARGO_TARGET_DIR_DEFAULT "")
endif()
set(PS2_CARGO_TARGET_DIR "${PS2_CARGO_TARGET_DIR_DEFAULT}" CACHE PATH "cargo's output folder (empty: each crate's target/ in the source tree)")
# the target folder of the crate in <dir>
function(ps2_cargo_target_dir dir out)
    if(PS2_CARGO_TARGET_DIR)
        set(${out} "${PS2_CARGO_TARGET_DIR}" PARENT_SCOPE)
    else()
        set(${out} "${dir}/target" PARENT_SCOPE)
    endif()
endfunction()
# cargo: the one on PATH first (a toolchain set up for this build), then ~/.cargo/bin's
find_program(PS2_CARGO cargo)
if(NOT PS2_CARGO)
    find_program(PS2_CARGO cargo HINTS "$ENV{HOME}/.cargo/bin")
endif()

if(WIN32)
    add_link_options(-static-libgcc -static-libstdc++)
endif()

# The commit a folder's source is at ("abc1234", "+changes" when its working tree differs), for F9's reports (H62). Read at
# configure time; a commit or checkout in that repository (its logs/HEAD) makes ninja configure again.
# A source tree with no repository (a release's archive): -DPS2_COMMIT=<its version> is reported instead and git is not run
# (without it and without git or a repository: "unknown")
set(PS2_COMMIT "" CACHE STRING "The version reported for the source trees (empty: read from git)")
function(ps2_git_commit dir out)
    set(commit "unknown")
    if(PS2_COMMIT)
        set(${out} "${PS2_COMMIT}" PARENT_SCOPE)
        return()
    endif()
    find_package(Git QUIET)
    if(GIT_FOUND AND EXISTS "${dir}")
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${dir}" rev-parse --short HEAD OUTPUT_VARIABLE head
                        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE failed)
        if(NOT failed AND head)
            set(commit "${head}")
            execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${dir}" status --porcelain --untracked-files=no OUTPUT_VARIABLE changes
                            OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
            if(changes)
                set(commit "${commit}+changes")
            endif()
            execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${dir}" rev-parse --path-format=absolute --git-path logs/HEAD
                            OUTPUT_VARIABLE log OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
            if(log AND EXISTS "${log}")
                set_property(DIRECTORY "${CMAKE_SOURCE_DIR}" APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${log}")
            endif()
        endif()
    endif()
    set(${out} "${commit}" PARENT_SCOPE)
endfunction()
ps2_git_commit("${CMAKE_SOURCE_DIR}" PS2_SOURCE_COMMIT)

if(EMSCRIPTEN)
    add_compile_options(-msimd128 -mtail-call -fwasm-exceptions -sWASM_LEGACY_EXCEPTIONS=0 -pthread)
    add_link_options(-msimd128 -mtail-call -fwasm-exceptions -sWASM_LEGACY_EXCEPTIONS=0 -pthread)
endif()

if(NOT EMSCRIPTEN AND NOT PS2_PS5)
    add_executable(eerecomp
        recomp/main.cpp
        recomp/r5900.cpp
        recomp/elf.cpp
        recomp/analysis.cpp
        recomp/codegen.cpp
        recomp/eerecomp_gen.cpp
        recomp/snr2.cpp)
    target_include_directories(eerecomp PRIVATE runtime/include)
    target_compile_options(eerecomp PRIVATE -Wall -Wextra)

    # the IOP's modules -> C++ (H125 step 5, PS2_IOP_RECOMP; scripts/iop_recomp.py runs it into <generated>/iop/)
    add_executable(ioprecomp recomp/ioprecomp.cpp recomp/r5900.cpp)
    target_compile_options(ioprecomp PRIVATE -Wall -Wextra)

    add_executable(vujit_dump recomp/vujit_dump.cpp runtime/src/vu_jit.cpp)
    target_include_directories(vujit_dump PRIVATE runtime/include runtime/src)
    add_executable(vurecomp recomp/vurecomp.cpp recomp/vurecomp_gen.cpp)
    target_include_directories(vurecomp PRIVATE runtime/include)
    target_compile_options(vurecomp PRIVATE -Wall -Wextra)
endif()

if(PS2_RUNTIME_LIB AND NOT EMSCRIPTEN)
    set(PS2_PREBUILT ON)
    set(PS2_API INTERFACE)
    add_library(ps2runtime STATIC IMPORTED)
    set_target_properties(ps2runtime PROPERTIES IMPORTED_LOCATION "${PS2_RUNTIME_LIB}")
else()
    set(PS2_PREBUILT OFF)
    set(PS2_API PUBLIC)
    add_library(ps2runtime STATIC
        runtime/src/memory.cpp
        runtime/src/dispatch.cpp
    runtime/src/native.cpp
        runtime/src/system.cpp
        runtime/src/flight.cpp
        runtime/src/kernel.cpp
        runtime/src/hw.cpp
        runtime/src/cop.cpp
        runtime/src/disc.cpp
        runtime/src/fit_log.cpp
        runtime/src/dmac.cpp
        runtime/src/vif.cpp
        runtime/src/vu_micro.cpp
        runtime/src/vu_jit.cpp
        runtime/src/vu_jit_web.cpp
        runtime/src/live_build.cpp
        runtime/src/vu_live.cpp
        runtime/src/ee_live.cpp
        runtime/src/ipu/ipu.cpp
        runtime/src/gs/gs.cpp
        runtime/src/gs/gif.cpp
        runtime/src/gs/queue.cpp
        runtime/src/gs/raster.cpp
        runtime/src/iop/cpu.cpp
        runtime/src/iop/recomp.cpp
        runtime/src/iop/sample.cpp
        runtime/src/iop/kernel.cpp
        runtime/src/iop/libs.cpp
        runtime/src/iop/hw.cpp
        runtime/src/iop/spu2.cpp
        runtime/src/iop/sio2.cpp
        runtime/src/iop/io.cpp
        runtime/src/iop/cdvd.cpp
        runtime/src/iop/sif.cpp
        runtime/src/iop/cdvdfsv.cpp)
    target_compile_options(ps2runtime PRIVATE -Wall -Wextra)
    # F9 reports (H62): for the one file that writes it - on the whole target every commit built everything again (2026-12-19)
    set_property(SOURCE runtime/src/system.cpp APPEND PROPERTY COMPILE_DEFINITIONS "PS2_SOURCE_COMMIT=\"${PS2_SOURCE_COMMIT}\"")
    if(NOT EMSCRIPTEN AND NOT PS2_PS5)
        # Vector programs the build does not know are compiled while the game runs (runtime/src/vu_live.cpp, docs/vu-live.md): the
        # generator is the one of the vurecomp tool, and the headers its output includes are embedded in the runner.
        target_sources(ps2runtime PRIVATE recomp/vurecomp_gen.cpp)
        # Main processor code that the build does not know is translated, compiled and loaded while the game runs too
        # (runtime/src/ee_live.cpp, docs/ee-live.md): the translator is the one of the eerecomp tool, and the headers its output includes
        # are embedded in the runner as well.
        target_sources(ps2runtime PRIVATE recomp/eerecomp_gen.cpp recomp/codegen.cpp recomp/analysis.cpp recomp/r5900.cpp recomp/elf.cpp recomp/snr2.cpp)
        target_include_directories(ps2runtime PRIVATE recomp)
        set(PS2_LIVE_HEADERS "cpu:Cpu" "fpu:Fpu" "fpu_simd:FpuSimd" "vu:Vu" "vu_ops:VuOps" "memory:Memory" "mmi:Mmi" "generated:Generated" "ee_live_abi:EeLiveAbi")
        # every header an embedded one includes must be embedded too (the live compiler sees only these)
        set(PS2_LIVE_HEADER_NAMES "")
        foreach(entry ${PS2_LIVE_HEADERS})
            string(REGEX REPLACE ":.*" ".hpp" name "${entry}")
            list(APPEND PS2_LIVE_HEADER_NAMES "${name}")
        endforeach()
        foreach(name ${PS2_LIVE_HEADER_NAMES})
            file(STRINGS "${CMAKE_SOURCE_DIR}/runtime/include/ps2/${name}" includes REGEX "^#include \"")
            foreach(line ${includes})
                string(REGEX REPLACE "^#include \"([^\"]+)\".*" "\\1" inc "${line}")
                if(NOT inc IN_LIST PS2_LIVE_HEADER_NAMES)
                    message(FATAL_ERROR "runtime/include/ps2/${name} includes ${inc}, which the live translators do not embed (PS2_LIVE_HEADERS)")
                endif()
            endforeach()
        endforeach()
        foreach(entry ${PS2_LIVE_HEADERS})
            string(REPLACE ":" ";" pair "${entry}")
            list(GET pair 0 hdr)
            list(GET pair 1 sym)
            set(live_hdr "${CMAKE_BINARY_DIR}/live_hdr_${hdr}.cpp")
            add_custom_command(OUTPUT "${live_hdr}"
                COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR}/runtime/include/ps2/${hdr}.hpp -DOUT=${live_hdr} -DNAME=kLiveHdr${sym} -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
                DEPENDS runtime/include/ps2/${hdr}.hpp cmake/embed.cmake)
            target_sources(ps2runtime PRIVATE "${live_hdr}")
        endforeach()
        # the compiler this runner was built with is the last place vu_live.cpp looks for one
        set_property(SOURCE runtime/src/live_build.cpp APPEND PROPERTY COMPILE_DEFINITIONS "PS2_LIVE_DEFAULT_CXX=\"${CMAKE_CXX_COMPILER}\"")
    endif()
endif()
if(NOT WIN32 AND NOT EMSCRIPTEN AND NOT PS2_PS5)
    target_link_libraries(ps2runtime ${PS2_API} ${CMAKE_DL_LIBS})  # vu_live.cpp loads libraries with dlopen
endif()
target_include_directories(ps2runtime ${PS2_API} "${CMAKE_CURRENT_SOURCE_DIR}/runtime/include")

# the folder with include/webgpu/webgpu.h and wgpu.h (and lib/libwgpu_native.a for the wgpu build): -DPS2_WGPU_DIR=... or
# the PS2_WGPU_DIR environment variable, else third_party/wgpu-native in the source tree
if(DEFINED ENV{PS2_WGPU_DIR} AND NOT "$ENV{PS2_WGPU_DIR}" STREQUAL "")
    set(PS2_WGPU_DIR_DEFAULT "$ENV{PS2_WGPU_DIR}")
else()
    set(PS2_WGPU_DIR_DEFAULT "${CMAKE_SOURCE_DIR}/third_party/wgpu-native")
endif()
set(PS2_WGPU_DIR "${PS2_WGPU_DIR_DEFAULT}" CACHE PATH "wgpu-native release folder (the Vulkan build needs only its include/ folder)")
# wgpu: wgpu-native; vulkan: the same webgpu.h calls on the runtime's own Vulkan backend (runtime/src/vk, Linux)
set(PS2_GPU_API "wgpu" CACHE STRING "GPU API under the GS backend: wgpu or vulkan")
# the GPU path: the wgpu build links libwgpu_native.a; the Vulkan build uses only the headers
set(PS2_GPU_HEADERS OFF)
if(EXISTS "${PS2_WGPU_DIR}/include/webgpu/webgpu.h" AND EXISTS "${PS2_WGPU_DIR}/include/webgpu/wgpu.h")
    set(PS2_GPU_HEADERS ON)
endif()
if(PS2_GPU_API STREQUAL "vulkan" AND NOT EMSCRIPTEN AND NOT PS2_GPU_HEADERS)
    message(FATAL_ERROR "PS2_GPU_API=vulkan needs webgpu.h and wgpu.h in ${PS2_WGPU_DIR}/include/webgpu (set PS2_WGPU_DIR)")
endif()
if(EMSCRIPTEN OR (PS2_GPU_API STREQUAL "vulkan" AND PS2_GPU_HEADERS) OR EXISTS "${PS2_WGPU_DIR}/lib/libwgpu_native.a")
    set(PS2_GS_WGSL "${CMAKE_BINARY_DIR}/gs_wgsl.cpp")
    add_custom_command(OUTPUT "${PS2_GS_WGSL}"
        COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR}/runtime/src/gs/gpu/gs.wgsl -DOUT=${PS2_GS_WGSL} -DNAME=kGsShader -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS runtime/src/gs/gpu/gs.wgsl cmake/embed.cmake)
    set(PS2_BLIT_WGSL "${CMAKE_BINARY_DIR}/blit_wgsl.cpp")
    add_custom_command(OUTPUT "${PS2_BLIT_WGSL}"
        COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR}/runtime/src/gs/gpu/blit.wgsl -DOUT=${PS2_BLIT_WGSL} -DNAME=kBlitShader -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS runtime/src/gs/gpu/blit.wgsl cmake/embed.cmake)
    if(NOT PS2_PREBUILT)
        target_sources(ps2runtime PRIVATE runtime/src/gs/gpu/gpu.cpp "${PS2_GS_WGSL}" "${PS2_BLIT_WGSL}")
    endif()
    target_compile_definitions(ps2runtime ${PS2_API} PS2_GPU)
    if(EMSCRIPTEN)
        target_compile_options(ps2runtime PUBLIC --use-port=emdawnwebgpu)
        target_link_options(ps2runtime PUBLIC --use-port=emdawnwebgpu)
    else()
        if(NOT PS2_PREBUILT)
            target_include_directories(ps2runtime PRIVATE "${PS2_WGPU_DIR}/include")
        endif()
        if(PS2_GPU_API STREQUAL "vulkan")
            # the webgpu.h calls on our own Vulkan backend (runtime/src/vk): no wgpu; shaders through naga (Rust, built by cargo)
            if(NOT PS2_PS5)
                # the headers: CMAKE_PREFIX_PATH's include/vulkan first (a Vulkan-Headers folder), or -DVulkan_INCLUDE_DIR=...;
                # the loader: its development link libvulkan.so, else the run-time libvulkan.so.1 every PC with a
                # Vulkan driver has (no development package needed)
                find_library(Vulkan_LIBRARY NAMES vulkan libvulkan.so.1)
                find_package(Vulkan REQUIRED)
            endif()
            set(PS2_SHADERC_DIR "${CMAKE_SOURCE_DIR}/runtime/src/vk/shaderc")
            # one copy in cargo's target folder (PS2_CARGO_TARGET_DIR), shared by the runtime and the game builds
            if(PS2_RUST_PREBUILT)
                set(PS2_SHADERC_LIB "${PS2_RUST_PREBUILT}/libps2_shaderc.a")
                add_custom_target(ps2_shaderc)
            else()
            ps2_cargo_target_dir("${PS2_SHADERC_DIR}" PS2_SHADERC_TARGET)
            set(PS2_SHADERC_LIB "${PS2_SHADERC_TARGET}/${PS2_CARGO_PROFILE_OUT}/libps2_shaderc.a")
            if(NOT PS2_CARGO)
                set(PS2_CARGO cargo)
            endif()
            add_custom_command(OUTPUT "${PS2_SHADERC_LIB}"
                COMMAND ${PS2_CARGO_ENV} "${PS2_CARGO}" ${PS2_CARGO_TOOLCHAIN} build --release --offline --locked ${PS2_CARGO_TARGET_ARGS} --target-dir "${PS2_SHADERC_TARGET}" --manifest-path "${PS2_SHADERC_DIR}/Cargo.toml"
                DEPENDS "${PS2_SHADERC_DIR}/Cargo.toml" "${PS2_SHADERC_DIR}/src/lib.rs" "${PS2_SHADERC_DIR}/build.rs" "${PS2_SHADERC_DIR}/Cargo.lock"
                COMMENT "naga shader compiler (cargo)")
            add_custom_target(ps2_shaderc DEPENDS "${PS2_SHADERC_LIB}")
            endif()
            if(NOT PS2_PREBUILT)
                add_dependencies(ps2runtime ps2_shaderc)
                target_sources(ps2runtime PRIVATE runtime/src/vk/webgpu_vk.cpp)
            endif()
            if(PS2_PS5)
                # no loader on the console: the driver is linked into the title, the commands are volk's pointers (every unit
                # that includes ps2/vk_platform.hpp or vulkan.h sees them through the forced include)
                target_include_directories(ps2runtime ${PS2_API} "${PS2_PS5_VULKAN_INCLUDE}" "${PS2_PS5_VOLK_DIR}")
                target_compile_definitions(ps2runtime ${PS2_API} VK_NO_PROTOTYPES)
                # (quoted: a folder with a space, as the Mac installer's, 2026-12-24)
                target_compile_options(ps2runtime ${PS2_API} "SHELL:-include \"${PS2_PS5_VOLK_DIR}/volk.h\"")
            elseif(WIN32)
                target_link_libraries(ps2runtime ${PS2_API} "${PS2_SHADERC_LIB}" Vulkan::Vulkan ws2_32 userenv ntdll bcrypt synchronization pthread m)
            else()
                target_link_libraries(ps2runtime ${PS2_API} "${PS2_SHADERC_LIB}" Vulkan::Vulkan dl pthread m)
            endif()
        elseif(WIN32)
            target_link_libraries(ps2runtime ${PS2_API} "${PS2_WGPU_DIR}/lib/libwgpu_native.a" ws2_32 userenv ntdll synchronization pthread m)
        else()
            target_link_libraries(ps2runtime ${PS2_API} "${PS2_WGPU_DIR}/lib/libwgpu_native.a" dl pthread m)
        endif()
        if(APPLE AND NOT PS2_GPU_API STREQUAL "vulkan")  # (wgpu's; the Vulkan backend needs MoltenVK alone)
            target_link_libraries(ps2runtime ${PS2_API} "-framework Metal" "-framework QuartzCore" "-framework Foundation" "-framework CoreFoundation" "-framework IOKit" "-framework IOSurface" objc)
        endif()
    endif()
endif()

if(PS2_GENERATED)
    file(GLOB PS2_UNITS CONFIGURE_DEPENDS "${PS2_GENERATED}/*.cpp")
    add_library(ps2game STATIC ${PS2_UNITS})
    if(PS2_FPMODE)  # (H137) the generated game code's float operations in their PS2-mode forms (ps2/fpmode.hpp)
        target_compile_definitions(ps2game PRIVATE PS2_FPMODE_UNIT)
    endif()
    target_include_directories(ps2game PRIVATE "${PS2_GENERATED}")
    target_link_libraries(ps2game PUBLIC ps2runtime)
    target_compile_options(ps2game PRIVATE -Wno-unused-label -Wno-unused-variable)
    # line tables only (no change to the code): profiler samples map to unit lines, and those to the game's functions
    # through the L_<address> labels (scripts/guest_profile.py in the game project)
    option(PS2_GAME_LINE_TABLES "Line tables for the generated game code" ON)
    if(PS2_GAME_LINE_TABLES AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(ps2game PRIVATE -gline-tables-only)
    endif()

    if(EMSCRIPTEN)
        set(PS2_WEB_ELF "" CACHE FILEPATH "Game executable preloaded as /game/core.elf")
        set(PS2_WEB_BOOT_FILE "" CACHE FILEPATH "Text file holding the argv[0] the game sees, preloaded as /game/boot.txt")
        set(PS2_WEB_PATCHES "" CACHE FILEPATH "Patch list the runtime writes into memory, preloaded as /game/patches.txt")
        add_executable(ps2web host/web.cpp)
        if(PS2_WEB_BOOT_FILE)
            target_link_options(ps2web PRIVATE "SHELL:--preload-file \"${PS2_WEB_BOOT_FILE}@/game/boot.txt\"")
        endif()
        if(PS2_WEB_PATCHES)
            target_link_options(ps2web PRIVATE "SHELL:--preload-file \"${PS2_WEB_PATCHES}@/game/patches.txt\"")
        endif()
        target_link_libraries(ps2web PRIVATE ps2game ps2runtime)
        target_link_options(ps2web PRIVATE --profiling-funcs -sJSPI -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=268435456 -sPTHREAD_POOL_SIZE=2 -sALLOW_TABLE_GROWTH=1 -lidbfs.js -sSTACK_SIZE=16777216 -sENVIRONMENT=web
            -sEXPORTED_FUNCTIONS=_main,_ps2web_pad,_ps2web_pad_connected,_ps2web_resize,_ps2web_gpu_ms,_ps2web_frames,_ps2web_primitives,_ps2web_audio_ring,_ps2web_audio_queued_ms,_ps2web_idle_ms,_ps2web_vu_interpreted,_ps2web_quick_state,_ps2web_video_options,_ps2web_stream
            -sEXPORTED_RUNTIME_METHODS=callMain,addRunDependency,removeRunDependency,HEAPU8,ENV
            --shell-file ${CMAKE_SOURCE_DIR}/web/shell.html --preload-file ${PS2_WEB_ELF}@/game/core.elf)
        set_target_properties(ps2web PROPERTIES SUFFIX ".html" LINK_DEPENDS ${CMAKE_SOURCE_DIR}/web/shell.html)
        return()
    endif()

    if(PS2_PS5)
        # objects only: the title is linked by the game project's script (the driver's archive, the console's CRT, signing)
        add_library(ps2run OBJECT host/main.cpp)
    else()
        if(APPLE)
            add_executable(ps2run host/launch_mac.cpp host/main.cpp)  # (launch_mac.cpp FIRST: initialisers run in link order)
        else()
            add_executable(ps2run host/main.cpp)
        endif()
    endif()
    # ONE START-UP FOR THE PC AND THE CONSOLE (host/launch.hpp, 2026-12-15): the switches first, the console's conditions
    # on the PC (NFS_CONSOLE_SIM), the start-up report. The path calls and getenv go through it on both (the console's
    # link: ps5/game/link.sh's --wrap list; the PC's here)
    if(NOT EMSCRIPTEN AND NOT WIN32 AND NOT APPLE)
        target_sources(ps2run PRIVATE host/launch.cpp host/audit.cpp)
        if(NOT PS2_PLATFORM STREQUAL "ps5")
            foreach(name getenv fopen open stat lstat mkdir rmdir unlink remove rename truncate utimes chmod realpath chdir getcwd opendir access readlink open64 fopen64 stat64 lstat64)
                target_link_options(ps2run PRIVATE "LINKER:--wrap=${name}")
            endforeach()
        endif()
    endif()
    # the IOP's modules recompiled from the user's disc (scripts/iop_recomp.py; never committed): straight into the executable,
    # they register themselves from static initialisers (runtime/src/iop/recomp.hpp)
    file(GLOB PS2_IOP_UNITS CONFIGURE_DEPENDS "${PS2_GENERATED}/iop/*.cpp")
    if(PS2_IOP_UNITS)
        target_sources(ps2run PRIVATE ${PS2_IOP_UNITS})
        set_source_files_properties(${PS2_IOP_UNITS} PROPERTIES COMPILE_OPTIONS "-Wno-unused-label;-Wno-unused-variable")
        target_include_directories(ps2run PRIVATE "${CMAKE_SOURCE_DIR}/runtime/src")
    endif()
    if(TARGET ps2_shaderc)
        add_dependencies(ps2run ps2_shaderc)
    endif()
    # jemalloc as the allocator when the machine has it (PS2_JEMALLOC=OFF: glibc's): first on the link line, so its malloc /
    # free are the ones every library resolves, as LD_PRELOAD's. The 16-car night race (2026-12-13): the game thread 15.4 ->
    # 14.5 ms a frame, frames over 17.5 ms 28 % -> 20 %
    # Where it is looked for: a static libjemalloc.a in CMAKE_PREFIX_PATH first; then, with PS2_JEMALLOC_SYSTEM (ON), the
    # system's library as before. Not found: glibc's allocator, no error
    option(PS2_JEMALLOC "Link ps2run with jemalloc when it is installed" ON)
    option(PS2_JEMALLOC_SYSTEM "Also look for jemalloc in the system's folders" ON)
    if(PS2_JEMALLOC AND UNIX AND NOT APPLE AND NOT PS2_PS5)
        find_library(PS2_JEMALLOC_LIB NAMES libjemalloc.a NO_CMAKE_ENVIRONMENT_PATH NO_SYSTEM_ENVIRONMENT_PATH NO_CMAKE_SYSTEM_PATH)
        if(NOT PS2_JEMALLOC_LIB AND PS2_JEMALLOC_SYSTEM)
            find_library(PS2_JEMALLOC_LIB NAMES jemalloc libjemalloc.so.2)
        endif()
        if(PS2_JEMALLOC_LIB)
            target_link_libraries(ps2run PRIVATE -Wl,--no-as-needed "${PS2_JEMALLOC_LIB}" -Wl,--as-needed)
            if(PS2_JEMALLOC_LIB MATCHES "\\.a$")
                target_link_libraries(ps2run PRIVATE pthread dl m)  # what the static library needs
            endif()
            message(STATUS "ps2run: jemalloc ${PS2_JEMALLOC_LIB}")
        else()
            message(STATUS "ps2run: no jemalloc found, the C library's allocator")
        endif()
    endif()
    target_link_libraries(ps2run PRIVATE ps2game ps2runtime)
    if(PS2_NATIVE_DIR)
        # Straight into the executable, not a static library: the handlers register themselves from static initialisers.
        file(GLOB_RECURSE PS2_NATIVE_SOURCES CONFIGURE_DEPENDS "${PS2_NATIVE_DIR}/*.cpp")
        target_sources(ps2run PRIVATE ${PS2_NATIVE_SOURCES})
        # line tables for the port's own code too (H132: a profiler's samples in compose_draw by source line; no change to the code)
        if(PS2_GAME_LINE_TABLES AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            set_source_files_properties(${PS2_NATIVE_SOURCES} PROPERTIES COMPILE_OPTIONS "-gline-tables-only")
        endif()
        target_include_directories(ps2run PRIVATE "${PS2_NATIVE_DIR}")
        if(PS2_PS5)
            set(PS2_PS5_ZLIB_INCLUDE "" CACHE PATH "PS5: the folder with zlib.h (the archive goes on the link script's line)")
            target_include_directories(ps2run PRIVATE "${PS2_PS5_ZLIB_INCLUDE}")
        endif()
        if(PS2_PS5)
            target_link_libraries(ps2run PRIVATE z)  # (native/gt3_body.cpp: GT4's colours, zlib-compressed in the car files)
        else()
            # zlib as a package: CMAKE_PREFIX_PATH's comes first (a static libz.a there is linked as it is);
            # -DZLIB_USE_STATIC_LIBS=ON takes only a static one
            find_package(ZLIB REQUIRED)
            target_link_libraries(ps2run PRIVATE ZLIB::ZLIB)
        endif()
        set(PS2_GAME_NAME "${PS2_GAME}")
        if(NOT PS2_GAME_NAME)
            get_filename_component(PS2_GAME_NAME "${PS2_GENERATED}" NAME)
        endif()
        target_compile_definitions(ps2run PRIVATE PS2_GAME=${PS2_GAME_NAME} PS2_GAME_${PS2_GAME_NAME}=1)
        # (fast regions: hot pieces of the recompiled code compiled again as tight native functions, written into the
        # generated folder by the game project's scripts/fast_regions.py; the native side calls them only when there)
        if(EXISTS "${PS2_GENERATED}/fast_regions.cpp")
            target_compile_definitions(ps2run PRIVATE PS2_FAST_REGIONS=1)
        endif()
        ps2_git_commit("${PS2_NATIVE_DIR}" PS2_NATIVE_COMMIT)  # the game port's repository, for F9 reports (H62)
        set_property(SOURCE "${PS2_NATIVE_DIR}/report_lines.cpp" APPEND PROPERTY COMPILE_DEFINITIONS "PS2_NATIVE_COMMIT=\"${PS2_NATIVE_COMMIT}\"" "PS2_SOURCE_COMMIT=\"${PS2_SOURCE_COMMIT}\"")
        # a game port's Rust crate (NFSHP2: native/rust_assets, H24), built by cargo when there is one and cargo is found;
        # the port's code sees NFS_RUST_ASSETS_BUILT then
        if(EXISTS "${PS2_NATIVE_DIR}/rust_assets/Cargo.toml" AND (PS2_CARGO OR PS2_RUST_PREBUILT))
            set(PS2_RUST_ASSETS_DIR "${PS2_NATIVE_DIR}/rust_assets")
            ps2_cargo_target_dir("${PS2_RUST_ASSETS_DIR}" PS2_RUST_ASSETS_TARGET)
            set(PS2_RUST_ASSETS_LIB "${PS2_RUST_ASSETS_TARGET}/${PS2_CARGO_PROFILE_OUT}/libnfs_rust_assets.a")
            if(PS2_RUST_PREBUILT)
                set(PS2_RUST_ASSETS_LIB "${PS2_RUST_PREBUILT}/libnfs_rust_assets.a")
            endif()
            # (H131: with the renderer crate it depends on, native/rust/render, and the C ABI that crate is generated from)
            file(GLOB_RECURSE PS2_RUST_ASSETS_SOURCES CONFIGURE_DEPENDS "${PS2_RUST_ASSETS_DIR}/src/*.rs" "${PS2_NATIVE_DIR}/rust/render/src/*.rs"
                 "${PS2_NATIVE_DIR}/rust/render/build.rs" "${PS2_NATIVE_DIR}/rust/render/Cargo.toml" "${PS2_NATIVE_DIR}/render_abi.h")
            if(PS2_RUST_PREBUILT)
                add_custom_target(ps2_rust_assets)
            else()
            add_custom_command(OUTPUT "${PS2_RUST_ASSETS_LIB}"
                COMMAND ${PS2_CARGO_ENV} "${PS2_CARGO}" ${PS2_CARGO_TOOLCHAIN} build --release --offline --locked ${PS2_CARGO_TARGET_ARGS} --target-dir "${PS2_RUST_ASSETS_TARGET}" --manifest-path "${PS2_RUST_ASSETS_DIR}/Cargo.toml"
                DEPENDS "${PS2_RUST_ASSETS_DIR}/Cargo.toml" ${PS2_RUST_ASSETS_SOURCES}
                COMMENT "game port's Rust crate (cargo)")
            add_custom_target(ps2_rust_assets DEPENDS "${PS2_RUST_ASSETS_LIB}")
            endif()
            add_dependencies(ps2run ps2_rust_assets)
            target_link_libraries(ps2run PRIVATE "${PS2_RUST_ASSETS_LIB}" $<$<NOT:$<BOOL:${WIN32}>>:dl> pthread)
            # H42: the Rust presenter's entry points are only weakly referenced by the runtime (a build without the crate
            # keeps the C++ presenter), and a weak reference does not pull an archive member: asked for by name
            # (the Vulkan build only: the device side it calls, ps2vk_*, is the Vulkan backend's)
            if(PS2_GPU_API STREQUAL "vulkan")
                foreach(sym nfs_present_configure nfs_present_picture nfs_present_blend_picture nfs_present_every_refresh nfs_present_display_timing
                        nfs_present_blend_alphas nfs_present_blend_target nfs_r_stage_post nfs_r_stage_wait)
                    if(APPLE)
                        target_link_options(ps2run PRIVATE "LINKER:-u,_${sym}")
                    else()
                        target_link_options(ps2run PRIVATE "LINKER:--undefined=${sym}")
                    endif()
                endforeach()
            endif()
            target_compile_definitions(ps2run PRIVATE NFS_RUST_ASSETS_BUILT=1)
        endif()
        if(EXISTS "${PS2_WGPU_DIR}/include")
            target_include_directories(ps2run PRIVATE "${PS2_WGPU_DIR}/include")  # ps2/gpu_access.hpp
        endif()
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
        target_sources(ps2run PRIVATE host/profile.cpp)
        target_compile_definitions(ps2run PRIVATE PS2_PROFILE)
    elseif(WIN32 AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
        target_sources(ps2run PRIVATE host/profile_win.cpp)
        target_compile_definitions(ps2run PRIVATE PS2_PROFILE)
        target_link_libraries(ps2run PRIVATE winmm)
    endif()
    if(WIN32)
        target_link_libraries(ps2run PRIVATE iphlpapi ws2_32)  # (LAN play: ps2/sockets.hpp - the network connections' list, Winsock)
        list(APPEND CMAKE_PREFIX_PATH "${CMAKE_SOURCE_DIR}/third_party/sdl2")
        set(SDL2_NO_MWINDOWS ON)
    endif()
    if(APPLE AND PS2_MAC_TOOLS)  # (SDL's own framework, from its disk image)
        set(sdl "${PS2_MAC_TOOLS}/sdl2/SDL2")
        add_library(SDL2::SDL2 INTERFACE IMPORTED)
        target_include_directories(SDL2::SDL2 INTERFACE "${PS2_MAC_TOOLS}/prefix/include/SDL2" "${PS2_MAC_TOOLS}/prefix/include")  # (the framework's Headers, copied: they include <SDL2/...>)
        target_link_options(SDL2::SDL2 INTERFACE "-F${sdl}" "SHELL:-framework SDL2")
        set(SDL2_FOUND TRUE)
    else()
        # PS2_SDL2_STATIC=ON: SDL2 is required and linked as its static library (SDL2::SDL2-static: a static-only SDL 2.32
        # install, as the one in CMAKE_PREFIX_PATH, has no shared one); OFF: SDL2::SDL2 when found, as before
        option(PS2_SDL2_STATIC "Require SDL2 and link its static library" OFF)
        if(PS2_SDL2_STATIC AND NOT PS2_PS5)
            find_package(SDL2 REQUIRED)
            if(NOT TARGET SDL2::SDL2-static)
                message(FATAL_ERROR "PS2_SDL2_STATIC=ON: SDL2's package in ${SDL2_DIR} has no static library (SDL2::SDL2-static)")
            endif()
            set(PS2_SDL2_TARGET SDL2::SDL2-static)
        elseif(NOT PS2_PS5)
            find_package(SDL2 QUIET)
        endif()
    endif()
    if(NOT PS2_SDL2_TARGET)
        set(PS2_SDL2_TARGET SDL2::SDL2)
    endif()
    if(PS2_PS5)
        # (H145) the title: every object and archive handed to the game project's link script, which writes eboot.bin
        # the console's host (host/ps5.cpp) in window.cpp's place, with the PC's sound pipe; the console's own calls (klog,
        # the pad, the sound output, the exit) are the title template's platform.c, compiled from where it is
        set(PS2_PS5_PLATFORM_DIR "" CACHE PATH "PS5: the folder with the title template's platform.c / platform.h (ps5/src)")
        enable_language(C)
        target_sources(ps2run PRIVATE host/ps5.cpp host/stretch.cpp "${PS2_PS5_PLATFORM_DIR}/platform.c" "${PS2_PS5_VOLK_DIR}/volk.c")
        set_source_files_properties("${PS2_PS5_PLATFORM_DIR}/platform.c" PROPERTIES COMPILE_OPTIONS "-std=c11;-O2;-w")
        target_include_directories(ps2run PRIVATE "${PS2_PS5_PLATFORM_DIR}")
        target_compile_definitions(ps2run PRIVATE PS2_WINDOW)
        set_source_files_properties("${PS2_PS5_VOLK_DIR}/volk.c" PROPERTIES LANGUAGE CXX COMPILE_OPTIONS "-w;-x;c++")
        set(PS2_PS5_ARCHIVES $<TARGET_FILE:ps2game> $<TARGET_FILE:ps2runtime> "${PS2_SHADERC_LIB}")
        if(PS2_RUST_ASSETS_LIB)
            list(APPEND PS2_PS5_ARCHIVES "${PS2_RUST_ASSETS_LIB}")
        endif()
        add_custom_command(OUTPUT "${CMAKE_BINARY_DIR}/eboot.elf"
            COMMAND bash "${PS2_PS5_LINK}" "${CMAKE_BINARY_DIR}" "$<TARGET_OBJECTS:ps2run>" ${PS2_PS5_ARCHIVES}
            DEPENDS ps2run "$<TARGET_OBJECTS:ps2run>" ps2game ps2runtime ${PS2_PS5_ARCHIVES} "${PS2_PS5_LINK}"
            COMMAND_EXPAND_LISTS VERBATIM)
        add_custom_target(title DEPENDS "${CMAKE_BINARY_DIR}/eboot.elf")
    elseif(SDL2_FOUND AND NOT EMSCRIPTEN)
        target_sources(ps2run PRIVATE host/window.cpp host/keymap.cpp host/stretch.cpp)
        target_compile_definitions(ps2run PRIVATE PS2_WINDOW)
        target_link_libraries(ps2run PRIVATE ${PS2_SDL2_TARGET})
        if(APPLE)
            target_sources(ps2run PRIVATE host/flight_mac.cpp)
        endif()
        # (2026-12-26) the installed game's start window and the safe problem report (host/launcher.cpp, host/safe_report.cpp): Dear
        # ImGui (third_party/imgui, MIT) on SDL2's own renderer (after the lines above: release-dev's 0003-sdl2-static.patch fits them)
        set_property(SOURCE host/launcher.cpp APPEND PROPERTY COMPILE_DEFINITIONS "PS2_SOURCE_COMMIT=\"${PS2_SOURCE_COMMIT}\"")  # (the version it shows)
        target_sources(ps2run PRIVATE host/launcher.cpp host/safe_report.cpp third_party/imgui/imgui.cpp third_party/imgui/imgui_draw.cpp
                       third_party/imgui/imgui_tables.cpp third_party/imgui/imgui_widgets.cpp third_party/imgui/backends/imgui_impl_sdl2.cpp
                       third_party/imgui/backends/imgui_impl_sdlrenderer2.cpp)
        target_include_directories(ps2run PRIVATE third_party/imgui)
        if(WIN32)
            enable_language(RC)
            target_sources(ps2run PRIVATE host/flight_win.cpp host/launch_win.cpp host/windows.rc)
            # the program's icon (Explorer, the taskbar, a shortcut): PS2_WIN_ICON, else the game's resources/icon/*.ico beside its
            # native folder (NFSHP2: resources/icon/nfshp2.ico, 16 - 256 px; the lead 2026-12-24)
            set(PS2_WIN_ICON "" CACHE FILEPATH "The program's .ico (default: <native dir>/../resources/icon/*.ico)")
            set(ps2_icon "${PS2_WIN_ICON}")
            if(NOT ps2_icon AND PS2_NATIVE_DIR)
                file(GLOB ps2_icons "${PS2_NATIVE_DIR}/../resources/icon/*.ico")
                if(ps2_icons)
                    list(SORT ps2_icons)
                    list(GET ps2_icons 0 ps2_icon)
                endif()
            endif()
            if(ps2_icon AND EXISTS "${ps2_icon}")
                file(TO_CMAKE_PATH "${ps2_icon}" ps2_icon)
                file(WRITE "${CMAKE_BINARY_DIR}/ps2_icon.rc" "1 ICON \"${ps2_icon}\"\n")
                target_sources(ps2run PRIVATE "${CMAKE_BINARY_DIR}/ps2_icon.rc")
            endif()
            if(PS2_WIN_TOOLS)  # (the one DLL of the compiler's the program needs)
                add_custom_command(TARGET ps2run POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different "${PS2_WIN_TOOLS}/llvm-mingw/x86_64-w64-mingw32/bin/libwinpthread-1.dll" $<TARGET_FILE_DIR:ps2run>)
            endif()
            add_custom_command(TARGET ps2run POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:SDL2::SDL2> $<TARGET_FILE_DIR:ps2run>)
            # Microsoft's shader compiler for Direct3D 12 (scripts/fetch_dxc.sh): used when the two DLLs sit next to ps2run.exe,
            # FXC otherwise. Not shipped with the source: each PC downloads it.
            foreach(dxc_dll dxcompiler.dll dxil.dll)
                if(EXISTS "${CMAKE_SOURCE_DIR}/third_party/dxc/${dxc_dll}")
                    add_custom_command(TARGET ps2run POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_SOURCE_DIR}/third_party/dxc/${dxc_dll}" $<TARGET_FILE_DIR:ps2run>)
                endif()
            endforeach()
            # A window (GUI) program, so a double-click or a shortcut opens no console window (-mwindows; SDL2_NO_MWINDOWS above
            # keeps SDL's own package from adding it). The entry point still reaches main() in host/main.cpp, which gives stdout
            # and stderr back: a pipe or file of the parent as it is, else the console of the parent, else NUL.
            set_target_properties(ps2run PROPERTIES WIN32_EXECUTABLE ON)
        endif()
        # the game controller path tested with SDL's virtual controllers, no game needed: ninja -C build/native-<game> ps2padtest
        add_executable(ps2padtest EXCLUDE_FROM_ALL host/pad_test.cpp host/window.cpp host/keymap.cpp host/stretch.cpp)
        target_include_directories(ps2padtest PRIVATE runtime/src)
        target_link_libraries(ps2padtest PRIVATE ps2runtime ${PS2_SDL2_TARGET})
    endif()
endif()
