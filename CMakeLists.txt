cmake_minimum_required(VERSION 3.30)

project(HellTech LANGUAGES CXX C)

# ============================================================================
# Guards
# ============================================================================

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Only 64-bit builds are supported.")
endif()

if(NOT WIN32)
    message(FATAL_ERROR "HellTech is Windows-only.")
endif()

# ============================================================================
# Build configurations
# ============================================================================

get_property(IS_MULTI_CONFIG GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(IS_MULTI_CONFIG)
    set(CMAKE_CONFIGURATION_TYPES "Debug;Release;RelWithDebInfo" CACHE STRING "" FORCE)
else()
    if(NOT CMAKE_BUILD_TYPE)
        set(CMAKE_BUILD_TYPE "Debug" CACHE STRING "Build type" FORCE)
    endif()
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS "Debug;Release;RelWithDebInfo")
endif()

# ============================================================================
# Language standards
# ============================================================================

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(CMAKE_DISABLE_PRECOMPILE_HEADERS ON)

# ============================================================================
# Output directories
#   bin/<Config>/  — executables + PDBs
#   bin/SpirV/     — compiled shaders (written by run_dxc_compile.bat / glslangValidator)
#   build/         — all intermediates (CMake binary dir; pass -B build at configure time)
# ============================================================================

foreach(_cfg Debug Release RelWithDebInfo)
    string(TOUPPER ${_cfg} _CFG)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_${_CFG} "${CMAKE_SOURCE_DIR}/bin/${_cfg}")
    set(CMAKE_PDB_OUTPUT_DIRECTORY_${_CFG}     "${CMAKE_SOURCE_DIR}/bin/${_cfg}")
endforeach()

# ============================================================================
# 3rdParty include dirs  (all 3rdParty dirs from CommonBuildSheet.props)
# ============================================================================

set(THIRD_PARTY "${CMAKE_SOURCE_DIR}/3rdParty")
add_library(ThirdPartyIncludes INTERFACE)
target_include_directories(ThirdPartyIncludes SYSTEM INTERFACE
    ${THIRD_PARTY}/VulkanMemoryAllocator/include
)
target_include_directories(ThirdPartyIncludes INTERFACE
    ${THIRD_PARTY}/imgui
    ${THIRD_PARTY}/ImGuiFileDialog
    ${THIRD_PARTY}/dds
    ${THIRD_PARTY}/unordered_dense/include
    ${THIRD_PARTY}/bc7enc_rdo
    ${THIRD_PARTY}/meshoptimizer/src
    ${THIRD_PARTY}/minunit
    ${THIRD_PARTY}/OffsetAllocator
    ${THIRD_PARTY}/zxc/include
    ${THIRD_PARTY}/zxc/src/lib
    ${THIRD_PARTY}/zxc/src/lib/vendors
    ${THIRD_PARTY}/x86-simd-sort/src
    ${THIRD_PARTY}/ittapi/include
    ${THIRD_PARTY}/libdeflate
    ${CMAKE_SOURCE_DIR}/3rdParty/glaze/include
)
# ============================================================================
# Compiler & linker flags  (MSVC-specific)
# ============================================================================

if(MSVC)
    # Runtime library: /MDd Debug, /MT Release+RelWithDebInfo ( static CRT: LTCG inlines CRT calls,
    # no import thunks ). Directory-scoped, so HellPack3rdParty picks up the same one as the exes.
    if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        # NOTE: clang ASan can't link the debug CRT, so Debug is /MD and _DEBUG stays undefined.
        # NOTE: ASan exes need clang_rt.asan_dynamic-x86_64.dll at runtime. vcvars does NOT put it on PATH;
        #       Engine / HellPack copy it from HT_CLANG_RT_DIR next to the exe POST_BUILD.
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:DLL>")
        set(CMAKE_LINKER_TYPE LLD)
        set(HT_CL_MP_FLAG "")
        set(HT_CL_ARCH_EXT_FLAGS /clang:-mrdseed)
        set(HT_CL_LANG_EXT_FLAGS /clang:-fenable-matrix /clang:-fmatrix-memory-layout=row-major)
        set(HT_CL_SWITCH_WARN_FLAGS -Wno-switch)
        set(HT_CL_LTO_COMPILE_FLAG -flto=thin)
        set(HT_CL_LTO_LINK_FLAG /mllvm:-enable-matrix)
        set(HT_CL_DEBUG_DEFS "")
        set(HT_CL_DEBUG_DBGINFO_FLAGS /Zi -gno-inline-line-tables)
        set(HT_CL_BITFIELD_TRAP_FLAGS /clang:-fsanitize=implicit-bitfield-conversion /clang:-fsanitize-trap=implicit-bitfield-conversion)

        # NOTE: cl's /fsanitize=address embeds the ASan runtime libs in the .obj; clang-cl only adds them when its
        #       own driver links. CMake calls lld-link directly, so pass what `clang-cl -### /MD /fsanitize=address` does.
        get_filename_component(HT_CLANG_BIN_DIR "${CMAKE_CXX_COMPILER}" DIRECTORY)
        string(REGEX MATCH "^[0-9]+" HT_CLANG_MAJOR "${CMAKE_CXX_COMPILER_VERSION}")
        set(HT_CLANG_RT_DIR "${HT_CLANG_BIN_DIR}/../lib/clang/${HT_CLANG_MAJOR}/lib/windows")
        set(HT_CL_ASAN_COMPILE_FLAGS
            /fsanitize=address
            /clang:-fsanitize-address-use-after-return=never
            -mllvm -asan-realign-stack=16
        )
        set(HT_CL_ASAN_LINK_FLAGS
            "${HT_CLANG_RT_DIR}/clang_rt.asan_dynamic-x86_64.lib"
            "/INCLUDE:__asan_seh_interceptor"
            "/WHOLEARCHIVE:${HT_CLANG_RT_DIR}/clang_rt.asan_dynamic_runtime_thunk-x86_64.lib"
        )
    else()
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:DebugDLL>")
        set(HT_CL_MP_FLAG /MP)
        set(HT_CL_ARCH_EXT_FLAGS "")
        set(HT_CL_LANG_EXT_FLAGS "")
        set(HT_CL_SWITCH_WARN_FLAGS /wd4061 /wd4062)
        set(HT_CL_LTO_COMPILE_FLAG /GL)
        set(HT_CL_LTO_LINK_FLAG /LTCG)
        set(HT_CL_DEBUG_DEFS _DEBUG)
        set(HT_CL_DEBUG_DBGINFO_FLAGS /Zi)
        set(HT_CL_BITFIELD_TRAP_FLAGS "")
        set(HT_CL_ASAN_COMPILE_FLAGS /fsanitize=address)
        set(HT_CL_ASAN_LINK_FLAGS "")
    endif()

    # No /RTC1 in Debug: frame paint + stack verify on every call, and it's incompatible with /O2.
    # Uninit reads / overruns are covered by asserts, arena poisoning and ASan.
    string(REPLACE "/RTC1" "" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
    string(REPLACE "/RTC1" "" CMAKE_C_FLAGS_DEBUG   "${CMAKE_C_FLAGS_DEBUG}")

    # --- flag sets, declared once; HellPack/CMakeLists.txt reuses them for HellPack3rdParty ---
    set(HT_CL_COMMON_FLAGS
        /W3             # Warning level 3
        ${HT_CL_MP_FLAG} # Multi-processor compilation
        /arch:AVX2      # AVX2 intrinsics
        ${HT_CL_ARCH_EXT_FLAGS}
        ${HT_CL_LANG_EXT_FLAGS}
        # NOTE: we prefer to return from switch cases instead of handling every enum value as the spec nags for
        ${HT_CL_SWITCH_WARN_FLAGS}
        /sdl-           # no SDL checks: strict /GS, warnings-as-errors bundle, ptr sentinels. Must precede /GS-
        /GS-            # no stack cookies: they land on every function with an inline_array on the stack
        /permissive-    # Conformance mode
        /Zc:__cplusplus
        /diagnostics:caret
        /GR-            # No RTTI
        /EHs-c-         # No exceptions
    )
    # ---- Optimized configs: everything MSVC has, short of unsafe ( /GL is separate: LTCG objs
    #      can't link into a non-LTCG exe, so HellPack3rdParty must not take it ) ----
    # Release and RelWithDebInfo generate IDENTICAL code — same flags, same inlining, same
    # LTCG. RelWithDebInfo only adds the symbols to step through it, so a number measured in
    # one is valid in the other. Release is the shipped build: no PDB, no debug info at all.
    # CMake already supplies /O2 (/Ob2 in Release, /Zi /Ob1 in RelWithDebInfo) and /DNDEBUG;
    # the flags below add to or override that. /Ot and /Gy come free with /O2.
    set(HT_CL_OPT_FLAGS
        /Ob3            # more aggressive inlining than /Ob2, and it overrides RelWithDebInfo's /Ob1
        /Oi             # intrinsics instead of CRT calls
        /Gw             # global data COMDATs, so the linker can drop unused ones
        /Zc:inline      # strip unreferenced COMDATs, smaller I-cache footprint
        /fp:fast        # reassociation, FMA contraction, no strict IEEE
    )
    # Debug info for optimized code: /Zo tracks locals / inlined frames through /O2. PDB-only, no codegen change.
    set(HT_CL_OPT_DBGINFO_FLAGS /Zi /Zo)

    # Debug STL ABI — must match across EVERY TU in a binary, HellPack3rdParty included.
    # _ITERATOR_DEBUG_LEVEL=1: keeps range checks, drops the level 2 iterator ownership tracking ( + its lock ).
    # _ANNOTATE_*: ASan TUs stamp their objs detect_mismatch( "annotate_string/vector", "1" ); a non-ASan
    #   TU stamps "0" -> LNK2038 ( __msvc_sanitizer_annotate_container.hpp:101 ). _ANNOTATE_* defines
    #   _INSERT_*_ANNOTATION without _ACTIVATE_*: no stamp either way, so mixed TUs link. The inserted
    #   hooks resolve through the ASan runtime that the instrumented objs bring in.
    set(HT_CL_DEBUG_ABI_DEFS _ITERATOR_DEBUG_LEVEL=1 _ANNOTATE_STRING _ANNOTATE_VECTOR _ANNOTATE_OPTIONAL)

    # --- compiler ---
    add_compile_options(
        ${HT_CL_COMMON_FLAGS}
        "$<$<CONFIG:Debug>:${HT_CL_DEBUG_DBGINFO_FLAGS}>"
        "$<$<CONFIG:Release,RelWithDebInfo>:${HT_CL_OPT_FLAGS}>"
        $<$<CONFIG:Release,RelWithDebInfo>:${HT_CL_LTO_COMPILE_FLAG}>        # whole-program optimization (pairs with /LTCG)
        "$<$<CONFIG:RelWithDebInfo>:${HT_CL_OPT_DBGINFO_FLAGS}>"
        "$<$<CONFIG:Debug,RelWithDebInfo>:${HT_CL_BITFIELD_TRAP_FLAGS}>"
    )

    add_link_options(
        $<$<CONFIG:Debug,RelWithDebInfo>:/DEBUG>       # Linker PDB — never for the shipped Release
        $<$<CONFIG:Release,RelWithDebInfo>:${HT_CL_LTO_LINK_FLAG}>
        $<$<CONFIG:Release,RelWithDebInfo>:/OPT:REF>
        $<$<CONFIG:Release,RelWithDebInfo>:/OPT:ICF>
        $<$<CONFIG:Release,RelWithDebInfo>:/INCREMENTAL:NO>   # incremental linking cannot coexist with LTCG
        $<$<CONFIG:Debug>:/INCREMENTAL:NO>                    # nor with ASan ( per-TU in Engine / HellPack )
    )
endif()

# ============================================================================
# Preprocessor defines
# ============================================================================

add_compile_definitions(
    _WIN32
    _CRT_SECURE_NO_WARNINGS
    "$<$<CONFIG:Debug>:${HT_CL_DEBUG_DEFS}>"
    $<$<CONFIG:Release>:NDEBUG>
    $<$<CONFIG:RelWithDebInfo>:NDEBUG>
)

# ============================================================================
# Include-only libs  (Lib; ThirdPartyIncludes is declared at the top)
# HtLib is NOT include-only — it declares its own target in HtLib/CMakeLists.txt
# and hands consumers its .cpps as well. Added under Subdirectories below.
# ============================================================================

add_library(Lib INTERFACE)
target_include_directories(Lib INTERFACE "${CMAKE_SOURCE_DIR}/Lib")

# Declares the HtLib target (includes + its .cpps). Must come before CommonDeps
# links it, and before link_libraries() so HtLib itself stays dependency-free.
add_subdirectory(HtLib)

# Single bundle — Engine + HellPack inherit this automatically via link_libraries() below
add_library(CommonDeps INTERFACE)
target_link_libraries(CommonDeps INTERFACE Lib HtLib ThirdPartyIncludes)
# NOTE: arena borders / poison-on-rewind in ht_mem_arena.h; scoped here rather than
#       add_compile_definitions so the /O2 3rdParty lib ( no ASan ) never sees it.
target_compile_definitions(CommonDeps INTERFACE
    $<$<CONFIG:Debug>:__HT_USE_ASAN__>
    "$<$<CONFIG:Debug>:${HT_CL_DEBUG_ABI_DEFS}>"
)

# ============================================================================
# Standalone make-style targets (no build dependency)
# ============================================================================

add_custom_target(prepare
    COMMAND cmd /c "\"${CMAKE_SOURCE_DIR}/clone_deps.bat\""
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    COMMENT "Cloning 3rdParty deps..."
    VERBATIM
)

# ============================================================================
# shaders — compile HLSL to SPIR-V via run_dxc_compile.bat  ( -> bin/SpirV/)
# ============================================================================

add_custom_target(shaders
    COMMAND cmd /c "\"${CMAKE_SOURCE_DIR}/run_dxc_compile.bat\""
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    COMMENT "Compiling HLSL shaders to bin/SpirV/..."
    VERBATIM
)

# ============================================================================
# Subdirectories
# HtLib/Tests is added before link_libraries so its test targets don't inherit
# CommonDeps — they rebuild HtLib's sources themselves under HT_TESTS.
# Engine + HellPack come after and get CommonDeps automatically.
# ============================================================================

#add_subdirectory(HtLib/Tests)

link_libraries(CommonDeps)   # everything added after this inherits CommonDeps

add_subdirectory(HellPack)
add_subdirectory(Engine)

if(MSVC)
    set_source_files_properties("${CMAKE_SOURCE_DIR}/HtLib/3rdPartyTU.cpp"
        TARGET_DIRECTORY Engine HellPack
        PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Debug>:/O2;/Ob3>"
    )
endif()