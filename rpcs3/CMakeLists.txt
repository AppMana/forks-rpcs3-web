# Define GNU standard installation directories
include(GNUInstallDirs)

# Generate git-version.h at build time.
include(${CMAKE_CURRENT_SOURCE_DIR}/git-version.cmake)

# Check for a sufficient compiler and set build options
include(ConfigureCompiler)
include(CheckFunctionExists)
include(${CMAKE_SOURCE_DIR}/cmake/RecompForks.cmake)

set(CMAKE_CXX_STANDARD 23)

if(UNIX AND NOT APPLE AND NOT ANDROID AND NOT RPCS3_WEB)
    add_compile_definitions(DATADIR="${CMAKE_INSTALL_FULL_DATADIR}/rpcs3")
    # Optionally enable X11 for window management
    find_package(X11)
    if(X11_FOUND)
        add_compile_definitions(HAVE_X11)
    endif()
    find_package(Wayland)
    if(WAYLAND_FOUND)
        add_compile_definitions(HAVE_WAYLAND)
    endif()
endif()

if (NOT ANDROID AND NOT RPCS3_WEB)
    # Qt
    # finds Qt libraries and setups custom commands for MOC and UIC
    # Must be done here because generated MOC and UIC targets cant
    # be found otherwise
    include(${CMAKE_SOURCE_DIR}/3rdparty/qt6.cmake)
endif()

# subdirectories
add_subdirectory(Emu)

if (NOT ANDROID AND NOT RPCS3_WEB)
    add_subdirectory(rpcs3qt)
endif()

gen_git_version(${CMAKE_CURRENT_SOURCE_DIR})

# The shared-memory maximum is configured in exactly one place:
# web/public/rpcs3-wasm-memory.mjs. Parse it here so the core link, the
# recompilers and the JS tooling all derive from the same numbers.
file(READ "${CMAKE_SOURCE_DIR}/web/public/rpcs3-wasm-memory.mjs" _rpcs3_wasm_memory_js)
string(REGEX MATCH "WASM32_MAXIMUM_MEMORY_BYTES = ([0-9]+)" _m "${_rpcs3_wasm_memory_js}")
set(RPCS3_WASM32_MAXIMUM_MEMORY "${CMAKE_MATCH_1}")
string(REGEX MATCH "WASM64_MAXIMUM_MEMORY_BYTES = ([0-9]+)" _m "${_rpcs3_wasm_memory_js}")
set(RPCS3_WASM64_MAXIMUM_MEMORY "${CMAKE_MATCH_1}")
if(NOT RPCS3_WASM32_MAXIMUM_MEMORY OR NOT RPCS3_WASM64_MAXIMUM_MEMORY)
	message(FATAL_ERROR "Could not parse memory limits from web/public/rpcs3-wasm-memory.mjs")
endif()
add_compile_definitions(
	"RPCS3_WASM32_MAXIMUM_MEMORY=\"${RPCS3_WASM32_MAXIMUM_MEMORY}\""
	"RPCS3_WASM64_MAXIMUM_MEMORY=\"${RPCS3_WASM64_MAXIMUM_MEMORY}\"")

if(RPCS3_WEB)
	set(RPCS3_WEB_INITIAL_MEMORY "1073741824" CACHE STRING
		"Initial Wasm linear-memory size for the full browser runtime" FORCE)
	option(RPCS3_WEB_ALLOW_MEMORY_GROWTH
		"Allow the full browser runtime to grow its shared Wasm memory" ON)
	if(RPCS3_WEB_MEMORY64)
		set(RPCS3_WEB_MAXIMUM_MEMORY "${RPCS3_WASM64_MAXIMUM_MEMORY}" CACHE STRING
			"Maximum Wasm linear-memory size under Memory64" FORCE)
	else()
		set(RPCS3_WEB_MAXIMUM_MEMORY "${RPCS3_WASM32_MAXIMUM_MEMORY}" CACHE STRING
			"Maximum Wasm linear-memory size under Wasm32" FORCE)
	endif()
	set(RPCS3_WEB_MALLOC "mimalloc" CACHE STRING
		"Emscripten malloc implementation (dlmalloc, emmalloc, mimalloc)")
	if(RPCS3_WEB_MALLOC STREQUAL "mimalloc")
		add_compile_definitions(RPCS3_WEB_MALLOC_MIMALLOC=1)
	endif()
	# The shipped runtime is what Mobile Safari has to download and compile
	# without a code cache, so it carries no name section or assertion code.
	# The profile variant keeps function names for CPU profiles and traces.
	option(RPCS3_WEB_PROFILE
		"Keep function names, assertions, and profiling symbols in the browser runtime" OFF)
	add_executable(rpcs3_web_runtime
		${CMAKE_SOURCE_DIR}/web/host/rpcs3_web_main.cpp
		${CMAKE_SOURCE_DIR}/web/host/rpcs3_direct_hle.cpp
		${CMAKE_SOURCE_DIR}/tools/recomp/ModuleExtractor.cpp)
	set(RPCS3_STATIC_TITLE_LIB "" CACHE FILEPATH "Optional statically linked per-title PPU archive (.a)")
	set(RPCS3_STATIC_TITLE_REGISTER_CPP "" CACHE FILEPATH "Optional generated static block registration .cpp")
	set(RPCS3_STATIC_SPU_LIB "" CACHE FILEPATH "Optional statically linked per-title SPU archive (.a)")
	set(RPCS3_STATIC_SPU_REGISTER_CPP "" CACHE FILEPATH "Optional generated static SPU block registration .cpp")
	set(RPCS3_STATIC_PRX_LIBS "" CACHE STRING "Optional semicolon-separated statically linked firmware/game .sprx archives (.a)")
	set(RPCS3_STATIC_OUTPUT_NAME "rpcs3-web" CACHE STRING "Output base name for rpcs3_web_runtime")
	if(RPCS3_STATIC_PRX_LIBS)
		foreach(_prx_lib IN LISTS RPCS3_STATIC_PRX_LIBS)
			message(STATUS "Statically linking PRX archive: ${_prx_lib}")
			target_link_libraries(rpcs3_web_runtime PRIVATE "${_prx_lib}")
		endforeach()
	endif()
	if(RPCS3_STATIC_TITLE_LIB)
		message(STATUS "Statically linking per-title PPU archive: ${RPCS3_STATIC_TITLE_LIB}")
		target_compile_definitions(rpcs3_web_runtime PRIVATE RPCS3_STATIC_TITLE_LINK=1)
		target_compile_definitions(rpcs3_emu PRIVATE RPCS3_STATIC_TITLE_LINK=1)
		target_link_libraries(rpcs3_web_runtime PRIVATE "${RPCS3_STATIC_TITLE_LIB}")
		if(RPCS3_STATIC_TITLE_REGISTER_CPP)
			target_sources(rpcs3_web_runtime PRIVATE "${RPCS3_STATIC_TITLE_REGISTER_CPP}")
		endif()
	endif()
	if(RPCS3_STATIC_SPU_LIB)
		message(STATUS "Statically linking per-title SPU archive: ${RPCS3_STATIC_SPU_LIB}")
		target_compile_definitions(rpcs3_web_runtime PRIVATE RPCS3_STATIC_SPU_LINK=1)
		target_compile_definitions(rpcs3_emu PRIVATE RPCS3_STATIC_SPU_LINK=1)
		target_link_libraries(rpcs3_web_runtime PRIVATE "${RPCS3_STATIC_SPU_LIB}")
		if(RPCS3_STATIC_SPU_REGISTER_CPP)
			target_sources(rpcs3_web_runtime PRIVATE "${RPCS3_STATIC_SPU_REGISTER_CPP}")
		endif()
	endif()
	target_link_libraries(rpcs3_web_runtime PRIVATE
		rpcs3_emu
		3rdparty::fusion
		3rdparty::zlib)
	set_target_properties(rpcs3_web_runtime PROPERTIES
		OUTPUT_NAME "${RPCS3_STATIC_OUTPUT_NAME}"
		SUFFIX ".mjs")
	# webgpu.h for the host's backend selection (emdawnwebgpu port include path)
	target_compile_options(rpcs3_web_runtime PRIVATE "--use-port=emdawnwebgpu")
	target_link_options(rpcs3_web_runtime PRIVATE
		-pthread
		"-Wl,--error-limit=0"
		"-Wl,--thinlto-cache-dir=${CMAKE_BINARY_DIR}/thinlto-cache"
		"-Wl,--thinlto-jobs=all"
		"-sMODULARIZE=1"
		"-sEXPORT_ES6=1"
		"-sEXPORT_NAME=createRPCS3"
		"-sENVIRONMENT=web,worker"
		"-sWASMFS=1"
		"-sIMPORTED_MEMORY=1"
		"-sMAXIMUM_MEMORY=${RPCS3_WEB_MAXIMUM_MEMORY}"
		"-sINITIAL_MEMORY=${RPCS3_WEB_INITIAL_MEMORY}"
		"-sSTACK_SIZE=8388608"
		# Measured stack high-water marks on the homebrew fixtures are under
		# 16 KiB per RPCS3 thread; 1 MiB keeps a wide margin without the 8 MiB
		# per thread the implicit default committed. The pool is sized by the
		# host (Module.pthreadPoolSize); Emscripten grows it on demand, but only
		# while the module thread can run its event loop, so the preallocation
		# must cover the threads RPCS3 creates inside the synchronous boot call
		# (about 30 for homebrew, including the lv2 and module service threads).
		"-sDEFAULT_PTHREAD_STACK_SIZE=1048576"
		"-sPTHREAD_POOL_SIZE=(Module['pthreadPoolSize']||40)"
		"-sMALLOC=${RPCS3_WEB_MALLOC}"
		"-sALLOW_TABLE_GROWTH=1"
		"-Wl,--export=__stack_pointer"
		"SHELL:--pre-js ${CMAKE_SOURCE_DIR}/web/host/rpcs3_web_pre.js"
		"SHELL:--js-library ${CMAKE_SOURCE_DIR}/web/host/rpcs3_web_lib.js"
		"-sNO_EXIT_RUNTIME=1"
		"-sFORCE_FILESYSTEM=1"
		"-sEXPORTED_RUNTIME_METHODS=['FS','ccall','HEAPU8','HEAPU32','PThread','specialHTMLTargets','stringToNewUTF8','UTF8ToString','wasmMemory']"
		"--use-port=emdawnwebgpu"
		"-sEXPORTED_FUNCTIONS=['_main','_malloc','_free']"
		"-sWASM_BIGINT=1")
	set_property(TARGET rpcs3_web_runtime APPEND PROPERTY LINK_DEPENDS ${CMAKE_SOURCE_DIR}/web/host/rpcs3_web_pre.js)
	set_property(TARGET rpcs3_web_runtime APPEND PROPERTY LINK_DEPENDS ${CMAKE_SOURCE_DIR}/web/host/rpcs3_web_lib.js)
	option(RPCS3_WEB_RUNTIME_ASSERTIONS "Enable Emscripten runtime and WebGPU binding assertions" ON)
	# Preserve the AOT import/export ABI independently of diagnostic assertions.
	# WebGPU assertions include hot per-handle dictionary membership checks.
	# Emscripten's public exports library disables Wasm export-name minification.
	target_link_options(rpcs3_web_runtime PRIVATE "-lexports.js")
	# STACK_OVERFLOW_CHECK=0 drops the stack cookie and address-zero probes (any non-zero level keeps both): a host-side
	# store of a wall-clock seconds value lands at wasm address 0 during LBP2 (harmless: static
	# data starts at GLOBAL_BASE), and the probe aborts the runtime at the next thread exit.
	target_link_options(rpcs3_web_runtime PRIVATE "-sASSERTIONS=$<BOOL:${RPCS3_WEB_RUNTIME_ASSERTIONS}>" "-sSTACK_OVERFLOW_CHECK=0")
	if(RPCS3_WEB_JSPI)
		# Emscripten calls a pthread entry point through a promising dyncall under this setting, so a
		# guest thread's stack can suspend at an EM_ASYNC_JS call and resume where it left off.
		# Proxied work runs off the thread mailbox, and WASMFS's OPFS backend suspends inside it, so
		# that entry point has to be able to suspend too or the stack it runs on cannot.
		# An export that can reach a suspending import has to be able to suspend itself. Proxied work
		# runs off the thread mailbox, and every entry point below reaches the file system, which
		# suspends under this setting. Such an export returns a promise, so its callers await it.
		target_link_options(rpcs3_web_runtime PRIVATE "-sJSPI"
			"-sJSPI_EXPORTS=_emscripten_check_mailbox,emscripten_proxy_execute_queue,rpcs3_web_init,rpcs3_web_boot,rpcs3_web_stop,rpcs3_web_run_host_tasks")
	endif()
	option(RPCS3_WEB_LTO "Enable ThinLTO (-flto=thin) for the browser runtime" OFF)
	if(RPCS3_WEB_LTO)
		target_compile_options(rpcs3_web_runtime PRIVATE "-flto=thin")
		target_link_options(rpcs3_web_runtime PRIVATE "-Wl,--lto-O3")
	endif()
	if(NOT RPCS3_WEB_PROFILE AND NOT RPCS3_WEB_FAST_LINK)
		target_link_options(rpcs3_web_runtime PRIVATE
			"-sBINARYEN_EXTRA_PASSES=--duplicate-function-elimination,--code-folding")
	endif()
	if(RPCS3_WEB_PROFILE)
		# Preserve large single-caller dispatch loops as profiling boundaries. Binaryen
		# otherwise erases LLVM noinline seams into cpu_thread::operator().
		target_link_options(rpcs3_web_runtime PRIVATE
			"-sBINARYEN_EXTRA_PASSES=--one-caller-inline-max-function-size=0"
			"-g1"
			"--profiling-funcs")
	endif()
	if(RPCS3_WEB_ALLOW_MEMORY_GROWTH)
		target_link_options(rpcs3_web_runtime PRIVATE "-sALLOW_MEMORY_GROWTH=1")
	else()
		target_link_options(rpcs3_web_runtime PRIVATE "-sALLOW_MEMORY_GROWTH=0")
	endif()
	if(RPCS3_WEB_JSPI AND NOT RPCS3_STATIC_TITLE_LIB)
		add_custom_command(TARGET rpcs3_web_runtime POST_BUILD
			COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_SOURCE_DIR}/web/public/core/jspi"
			COMMAND ${CMAKE_COMMAND} -E copy_if_different
				"$<TARGET_FILE_DIR:rpcs3_web_runtime>/rpcs3-web.mjs"
				"$<TARGET_FILE_DIR:rpcs3_web_runtime>/rpcs3-web.wasm"
				"${CMAKE_SOURCE_DIR}/web/public/core/jspi/"
			COMMENT "Staging JSPI rpcs3-web.{mjs,wasm} into web/public/core/jspi/")
	endif()

	# Browser SPU LLVM tier: RPCS3's LLVM SPU recompiler (wasm-IR mode) with LLVM's WebAssembly
	# backend and wasm-ld as a separate compiler worker module. Needs an Emscripten build tree of
	# LLVM (WebAssembly target, no threads, compiled with -pthread for shared-memory linking) and lld.
	set(RPCS3_WEB_LLVM_DIR "" CACHE PATH
		"Emscripten build tree of LLVM (WebAssembly target) and lld for the browser SPU LLVM tier")
	if(RPCS3_WEB_LLVM_DIR)
		find_package(LLVM REQUIRED CONFIG PATHS "${RPCS3_WEB_LLVM_DIR}/lib/cmake/llvm" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
		find_package(LLD REQUIRED CONFIG PATHS "${RPCS3_WEB_LLVM_DIR}/lib/cmake/lld" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
		set(PS3RECOMP_GHIDRA_HOME "${CMAKE_SOURCE_DIR}/3rdparty/ghidra")
		set(PS3RECOMP_GHIDRA_CPP_DIR "${PS3RECOMP_GHIDRA_HOME}/Ghidra/Features/Decompiler/src/decompile/cpp")
		set(PS3RECOMP_GHIDRA_NAMES
			xml marshal space float address pcoderaw translate opcodes globalcontext
			capability architecture options graph cover block cast typeop database cpool
			comment stringmanage modelrules fspec action loadimage grammar varnode op type
			variable varmap jumptable emulate emulateutil flow userop expression multiprecision
			funcdata funcdata_block funcdata_op funcdata_varnode unionresolve pcodeinject
			heritage prefersplit rangeutil ruleaction subflow blockaction merge double
			transform constseq bitfield coreaction condexe override dynamic crc32 prettyprint
			printlanguage printc printjava memstate opbehavior paramid signature
			sleigh pcodeparse pcodecompile sleighbase slghsymbol
			slghpatexpress slghpattern semantics context slaformat compression filemanage
			callgraph ifacedecomp ifaceterm inject_sleigh interface
			libdecomp loadimage_xml raw_arch rulecompile sleigh_arch testfunction unify xml_arch)
		set(PS3RECOMP_GHIDRA_SRCS)
		foreach(gname IN LISTS PS3RECOMP_GHIDRA_NAMES)
			list(APPEND PS3RECOMP_GHIDRA_SRCS "${PS3RECOMP_GHIDRA_CPP_DIR}/${gname}.cc")
		endforeach()
		add_library(rpcs3_web_ghidra STATIC ${PS3RECOMP_GHIDRA_SRCS})
		target_include_directories(rpcs3_web_ghidra SYSTEM PUBLIC "${PS3RECOMP_GHIDRA_CPP_DIR}")
		target_compile_options(rpcs3_web_ghidra PRIVATE -O2 -w -pthread -fexceptions)
		target_link_libraries(rpcs3_web_ghidra PUBLIC 3rdparty::zlib)

		# One compiler module hosts both runtime tiers and the whole-module static recompiler:
		add_executable(rpcs3_web_spu_llvm
			${CMAKE_SOURCE_DIR}/web/host/rpcs3_spu_llvm_main.cpp
			${CMAKE_SOURCE_DIR}/web/host/rpcs3_ppu_llvm_main.cpp
			${CMAKE_SOURCE_DIR}/tools/recomp/ModuleExtractor.cpp
			${CMAKE_SOURCE_DIR}/tools/recomp/GhidraCppLifter.cpp
			${CMAKE_SOURCE_DIR}/tools/recomp/ModuleLifter.cpp
			${CMAKE_SOURCE_DIR}/tools/recomp/ModuleCompiler.cpp
			${CMAKE_SOURCE_DIR}/rpcs3/Emu/Cell/SPULLVMRecompiler.cpp
			${CMAKE_SOURCE_DIR}/rpcs3/Emu/Cell/PPUTranslator.cpp
			${CMAKE_SOURCE_DIR}/rpcs3/Emu/CPU/CPUTranslator.cpp
			${CMAKE_SOURCE_DIR}/Utilities/JITWeb.cpp)
		set_source_files_properties(
			${CMAKE_SOURCE_DIR}/rpcs3/Emu/Cell/PPUTranslator.cpp
			${CMAKE_SOURCE_DIR}/tools/recomp/ModuleLifter.cpp
			${CMAKE_SOURCE_DIR}/tools/recomp/ModuleCompiler.cpp
			PROPERTIES
			COMPILE_FLAGS -fno-rtti
			SKIP_PRECOMPILE_HEADERS ON)
		set_source_files_properties(
			${CMAKE_SOURCE_DIR}/tools/recomp/GhidraCppLifter.cpp
			PROPERTIES
			COMPILE_FLAGS "-fexceptions -Wno-old-style-cast"
			SKIP_PRECOMPILE_HEADERS ON)
		# Compiler-rt's builtins, embedded so wasm-ld can resolve what the WebAssembly backend lowers
		# to a library call inside the browser, exactly as the offline bundles resolve it
		# (web/scripts/compile-ppu-ir-to-wasm.mjs links the same archive).
		if(RPCS3_WEB_MEMORY64)
			set(RPCS3_WEB_SYSROOT_ARCH "wasm64-emscripten")
		else()
			set(RPCS3_WEB_SYSROOT_ARCH "wasm32-emscripten")
		endif()
		find_file(RPCS3_WEB_BUILTINS_ARCHIVE
			NAMES libclang_rt.builtins-mt.a libclang_rt.builtins.a
			PATHS "$ENV{EMSDK}/upstream/emscripten/cache/sysroot/lib/${RPCS3_WEB_SYSROOT_ARCH}"
				"$ENV{HOME}/.cache/emsdk-6.0.8/upstream/emscripten/cache/sysroot/lib/${RPCS3_WEB_SYSROOT_ARCH}"
			NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
		if(NOT RPCS3_WEB_BUILTINS_ARCHIVE)
			message(FATAL_ERROR "compiler-rt builtins for ${RPCS3_WEB_SYSROOT_ARCH} were not found; set EMSDK")
		endif()
		target_compile_definitions(rpcs3_web_spu_llvm PRIVATE LLVM_AVAILABLE)
		target_include_directories(rpcs3_web_spu_llvm SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS} ${LLD_INCLUDE_DIRS})
		target_compile_options(rpcs3_web_spu_llvm PRIVATE "--use-port=emdawnwebgpu" -msimd128 -msse4.1)
		target_link_libraries(rpcs3_web_spu_llvm PRIVATE
			rpcs3_emu
			rpcs3_web_ghidra
			3rdparty::fusion
			3rdparty::zlib
			lldWasm
			lldCommon
			LLVMIRReader
			LLVMWebAssemblyCodeGen
			LLVMWebAssemblyAsmParser
			LLVMWebAssemblyDesc
			LLVMWebAssemblyInfo
			LLVMPasses
			LLVMCodeGen
			LLVMTarget
			LLVMMC
			LLVMCore
			LLVMSupport)
		set_target_properties(rpcs3_web_spu_llvm PROPERTIES
			OUTPUT_NAME "rpcs3-spu-llvm"
			SUFFIX ".mjs")
		set(PS3RECOMP_PPC_LANG_DIR "${PS3RECOMP_GHIDRA_HOME}/Ghidra/Processors/PowerPC/data/languages")
		target_link_options(rpcs3_web_spu_llvm PRIVATE
			-pthread
			"-Wl,--error-limit=0"
			"-sMODULARIZE=1"
			"-sEXPORT_ES6=1"
			"-sEXPORT_NAME=createRPCS3SpuLlvm"
			"-sENVIRONMENT=worker"
			"-sDISABLE_EXCEPTION_CATCHING=0"
			# Whole-module static recompilation lifts commercial EBOOT.BINs (~25 MB -> ~500k blocks)
			# in-memory on 1 worker before sharding across the pool; 2 GiB gives ample headroom.
			"-sMAXIMUM_MEMORY=${RPCS3_WEB_MAXIMUM_MEMORY}"
			"-sINITIAL_MEMORY=268435456"
			"-sALLOW_MEMORY_GROWTH=1"
			"-sSTACK_SIZE=16777216"
			"-sDEFAULT_PTHREAD_STACK_SIZE=1048576"
			"-sPTHREAD_POOL_SIZE=0"
			"-sNO_EXIT_RUNTIME=1"
			"-sFORCE_FILESYSTEM=1"
			"-sEXPORTED_RUNTIME_METHODS=['ccall','HEAPU8','UTF8ToString','wasmMemory']"
			"--use-port=emdawnwebgpu"
			"-sEXPORTED_FUNCTIONS=['_main','_malloc','_free']"
			"-sASSERTIONS=1"
			"-sSTACK_OVERFLOW_CHECK=0"
			"SHELL:--embed-file ${RPCS3_WEB_BUILTINS_ARCHIVE}@/lib/libclang_rt.builtins.a"
			"SHELL:--embed-file ${PS3RECOMP_PPC_LANG_DIR}/ppc.ldefs@/ghidra/Ghidra/Processors/PowerPC/data/languages/ppc.ldefs"
			"SHELL:--embed-file ${PS3RECOMP_PPC_LANG_DIR}/ppc_64_be.sla@/ghidra/Ghidra/Processors/PowerPC/data/languages/ppc_64_be.sla"
			"SHELL:--embed-file ${PS3RECOMP_PPC_LANG_DIR}/ppc_64.pspec@/ghidra/Ghidra/Processors/PowerPC/data/languages/ppc_64.pspec"
			"SHELL:--embed-file ${PS3RECOMP_PPC_LANG_DIR}/ppc_64_32.cspec@/ghidra/Ghidra/Processors/PowerPC/data/languages/ppc_64_32.cspec"
			"SHELL:--js-library ${CMAKE_SOURCE_DIR}/web/host/rpcs3_web_lib.js"
			"-sWASM_BIGINT=1")
	endif()

	# Compile the original low-dependency RPCS3 GoogleTest sources to Wasm.  The
	# project already carries this GoogleTest copy through yaml-cpp, which keeps
	# the browser lane offline and pinned to the same dependency as native builds.
	set(RPCS3_WEB_GTEST_ROOT
		"${CMAKE_SOURCE_DIR}/3rdparty/yaml-cpp/yaml-cpp/test/googletest-1.13.0/googletest")
	add_library(rpcs3_web_gtest STATIC
		"${RPCS3_WEB_GTEST_ROOT}/src/gtest-all.cc")
	target_include_directories(rpcs3_web_gtest
		PUBLIC "${RPCS3_WEB_GTEST_ROOT}/include"
		PRIVATE "${RPCS3_WEB_GTEST_ROOT}")

	add_executable(rpcs3_web_unit_tests
		${CMAKE_SOURCE_DIR}/web/host/rpcs3_web_unit_main.cpp
		${CMAKE_SOURCE_DIR}/Utilities/StrFmt.cpp
		Emu/RSX/Program/Assembler/FPASM.cpp
		Emu/RSX/Program/Assembler/FPOpcodes.cpp
		Emu/RSX/Program/Assembler/FPToCFG.cpp
		Emu/RSX/Program/Assembler/Passes/FP/RegisterAnnotationPass.cpp
		Emu/RSX/Program/Assembler/Passes/FP/RegisterDependencyPass.cpp
		tests/test_bit_set.cpp
		tests/test_address_range.cpp
		tests/test_fmt.cpp
		tests/test_pair.cpp
		tests/test_function_range_merge.cpp
		tests/test_ppu_codegen_policy.cpp
		tests/test_rsx_cfg.cpp
		tests/test_rsx_fp_asm.cpp
		tests/test_tuple.cpp
		tests/test_simple_array.cpp
		tests/test_spurs_event_flag.cpp
		tests/test_types_util.cpp
		tests/test_spu_web_dispatch.cpp)
	target_link_libraries(rpcs3_web_unit_tests PRIVATE rpcs3_web_gtest)
	target_include_directories(rpcs3_web_unit_tests PRIVATE
		${CMAKE_SOURCE_DIR}
		${CMAKE_CURRENT_SOURCE_DIR})
	# GoogleTest intentionally accepts differently signed operands. RPCS3's
	# global -Werror policy would otherwise reject its comparison helper before
	# the tests can execute in the browser.
	target_compile_options(rpcs3_web_unit_tests PRIVATE
		-msimd128
		-msse4.1
		-Wno-error=sign-compare)
	set_target_properties(rpcs3_web_unit_tests PROPERTIES
		OUTPUT_NAME "rpcs3-web-units"
		SUFFIX ".mjs")
	target_link_options(rpcs3_web_unit_tests PRIVATE
		"-sMODULARIZE=1"
		"-sEXPORT_ES6=1"
		"-sEXPORT_NAME=createRPCS3Units"
		"-sENVIRONMENT=web,worker"
		"-sALLOW_MEMORY_GROWTH=1"
		"-sINITIAL_MEMORY=33554432"
		"-sMAXIMUM_MEMORY=536870912"
		# Dispatch-cache tests intentionally construct the full 256-slot table on
		# the stack so their layout matches the persistent browser ABI.
		"-sSTACK_SIZE=4194304"
		"-sNO_EXIT_RUNTIME=1"
		"-sASSERTIONS=1"
		"-sSTACK_OVERFLOW_CHECK=0"
		"-sWASM_BIGINT=1")
	if(RPCS3_WEB_JSPI)
		add_custom_command(TARGET rpcs3_web_unit_tests POST_BUILD
			COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_SOURCE_DIR}/web/public/core"
			COMMAND ${CMAKE_COMMAND} -E copy_if_different
				"$<TARGET_FILE_DIR:rpcs3_web_unit_tests>/rpcs3-web-units.mjs"
				"$<TARGET_FILE_DIR:rpcs3_web_unit_tests>/rpcs3-web-units.wasm"
				"${CMAKE_SOURCE_DIR}/web/public/core/"
			COMMENT "Staging Wasm unit tests from the JSPI build")
	endif()

	# Correctness iterations: link at -O1 (seconds of wasm-opt instead of a minute per module). The
	# shipped and measured builds stay at the Release level.
	option(RPCS3_WEB_FAST_LINK "Link the browser modules at -O1 for iteration; never for measurements" OFF)
	if(RPCS3_WEB_FAST_LINK)
		foreach(fast_target rpcs3_web_runtime rpcs3_web_unit_tests rpcs3_web_spu_llvm)
			if(TARGET ${fast_target})
				target_link_options(${fast_target} PRIVATE -O1)
			endif()
		endforeach()
	endif()
    return()
endif()

if (NOT ANDROID)
    # Build rpcs3_lib
    add_library(rpcs3_lib STATIC)

    if(WIN32)
        target_compile_definitions(rpcs3_lib PRIVATE UNICODE _UNICODE)
    endif()

    set_target_properties(rpcs3_lib
        PROPERTIES
            AUTOMOC ON
            AUTOUIC ON)

    target_link_libraries(rpcs3_lib
        PUBLIC
            3rdparty::stblib
            3rdparty::libevdev
            rpcs3_emu
        PRIVATE
            rpcs3_ui
            3rdparty::discordRPC
            3rdparty::qt6
            3rdparty::hidapi
            3rdparty::libusb
            3rdparty::wolfssl
            3rdparty::libcurl
            3rdparty::zlib
            3rdparty::opencv
            3rdparty::fusion)

    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        #on some Linux distros shm_unlink and similar functions are in librt only
        target_link_libraries(rpcs3_lib PRIVATE rt)
    elseif(NOT WIN32 AND NOT CMAKE_CXX_FLAGS MATCHES "LIBICONV_PLUG")
        #it seems like glibc includes the iconv functions we use but other libc
        #implementations like the one on OSX don't seem implement them
        target_link_libraries(rpcs3_lib PRIVATE iconv)
    endif()

    # Unix display manager
    if(X11_FOUND)
        target_link_libraries(rpcs3_lib PRIVATE X11::X11 xkbcommon-x11 xkbcommon)
    elseif(USE_VULKAN AND UNIX AND NOT WAYLAND_FOUND AND NOT APPLE AND NOT ANDROID)
        # Wayland has been checked in 3rdparty/CMakeLists.txt already.
        message(FATAL_ERROR "RPCS3 requires either X11 or Wayland (or both) for Vulkan.")
    endif()

    if(WIN32)
        target_link_libraries(rpcs3_lib PRIVATE ws2_32 Iphlpapi Winmm Psapi gdi32 setupapi)
    else()
        target_link_libraries(rpcs3_lib PRIVATE ${CMAKE_DL_LIBS})
    endif()

    if(USE_PRECOMPILED_HEADERS)
        target_precompile_headers(rpcs3_lib PRIVATE stdafx.h)
    endif()

    # Build rpcs3 executable
    add_executable(rpcs3 WIN32 MACOSX_BUNDLE)
    if(WIN32)
        target_sources(rpcs3 PRIVATE rpcs3.rc)
        target_compile_definitions(rpcs3 PRIVATE UNICODE _UNICODE)
    elseif(APPLE)
        target_sources(rpcs3 PRIVATE rpcs3.icns update_helper.sh)
        set_source_files_properties(update_helper.sh PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
        set_target_properties(rpcs3
            PROPERTIES
                MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/rpcs3.plist.in")
    endif()

    target_sources(rpcs3
        PRIVATE
            main.cpp
    )

    target_link_libraries(rpcs3
        PRIVATE
            rpcs3_lib
    )

    if(USE_PRECOMPILED_HEADERS)
        target_precompile_headers(rpcs3 PRIVATE stdafx.h)
    endif()

    # Copy icons to executable directory
    if(APPLE)
        qt_finalize_target(rpcs3)
        add_custom_command(TARGET rpcs3 POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/rpcs3.icns $<TARGET_FILE_DIR:rpcs3>/../Resources/rpcs3.icns
            COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/bin/Icons $<TARGET_FILE_DIR:rpcs3>/../Resources/Icons
            COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/bin/GuiConfigs $<TARGET_FILE_DIR:rpcs3>/../Resources/GuiConfigs
            COMMAND "${MACDEPLOYQT_EXECUTABLE}" "${PROJECT_BINARY_DIR}/bin/rpcs3.app" "$<$<CONFIG:Debug,RelWithDebInfo>:-no-strip>")
    elseif(UNIX)
        add_custom_command(TARGET rpcs3 POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/bin/Icons $<TARGET_FILE_DIR:rpcs3>/Icons
            COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/bin/GuiConfigs $<TARGET_FILE_DIR:rpcs3>/GuiConfigs)
    elseif(WIN32)
        add_custom_command(TARGET rpcs3 POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/bin/Icons $<TARGET_FILE_DIR:rpcs3>/Icons
            COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/bin/GuiConfigs $<TARGET_FILE_DIR:rpcs3>/GuiConfigs
            COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/bin/test $<TARGET_FILE_DIR:rpcs3>/test
            COMMAND "${WINDEPLOYQT_EXECUTABLE}" --no-compiler-runtime --no-opengl-sw --no-patchqt
                --no-system-d3d-compiler --no-system-dxc-compiler --no-quick-import
                --plugindir "$<IF:$<CXX_COMPILER_ID:MSVC>,$<TARGET_FILE_DIR:rpcs3>/plugins,$<TARGET_FILE_DIR:rpcs3>/share/qt6/plugins>"
                --translationdir "$<IF:$<CXX_COMPILER_ID:MSVC>,$<TARGET_FILE_DIR:rpcs3>/translations,$<TARGET_FILE_DIR:rpcs3>/share/qt6/translations>"
                --verbose 0 "$<TARGET_FILE:rpcs3>")
    endif()

    # Unix installation
    if(UNIX AND NOT APPLE)
        # Install the binary
        install(TARGETS rpcs3 RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
        # Install the application icon and menu item
        install(FILES rpcs3.svg
            DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/icons/hicolor/scalable/apps)
        install(FILES rpcs3.png
            DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/icons/hicolor/48x48/apps)
        install(FILES rpcs3.desktop
            DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/applications)
        install(FILES rpcs3.metainfo.xml
            DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/metainfo)
        # Install other files
        install(DIRECTORY ../bin/Icons
            DESTINATION ${CMAKE_INSTALL_DATADIR}/rpcs3)
        install(DIRECTORY ../bin/GuiConfigs
            DESTINATION ${CMAKE_INSTALL_DATADIR}/rpcs3)
        install(DIRECTORY ../bin/test
            DESTINATION ${CMAKE_INSTALL_DATADIR}/rpcs3)
    endif()

    # Standalone decomposed PS3 -> IR / Ghidra C++ -> Wasm + HLE static recompiler CLI
    set(PS3RECOMP_GHIDRA_HOME "${CMAKE_SOURCE_DIR}/3rdparty/ghidra")
    set(PS3RECOMP_GHIDRA_CPP_DIR "${PS3RECOMP_GHIDRA_HOME}/Ghidra/Features/Decompiler/src/decompile/cpp")
    if(EXISTS "${PS3RECOMP_GHIDRA_CPP_DIR}/libdecomp.cc")
        set(PS3RECOMP_GHIDRA_NAMES
            xml marshal space float address pcoderaw translate opcodes globalcontext
            capability architecture options graph cover block cast typeop database cpool
            comment stringmanage modelrules fspec action loadimage grammar varnode op type
            variable varmap jumptable emulate emulateutil flow userop expression multiprecision
            funcdata funcdata_block funcdata_op funcdata_varnode unionresolve pcodeinject
            heritage prefersplit rangeutil ruleaction subflow blockaction merge double
            transform constseq bitfield coreaction condexe override dynamic crc32 prettyprint
            printlanguage printc printjava memstate opbehavior paramid signature
            sleigh pcodeparse pcodecompile sleighbase slghsymbol
            slghpatexpress slghpattern semantics context slaformat compression filemanage
            callgraph ifacedecomp ifaceterm inject_sleigh interface
            libdecomp loadimage_xml raw_arch rulecompile sleigh_arch testfunction unify xml_arch)
        set(PS3RECOMP_GHIDRA_SRCS)
        foreach(gname IN LISTS PS3RECOMP_GHIDRA_NAMES)
            list(APPEND PS3RECOMP_GHIDRA_SRCS "${PS3RECOMP_GHIDRA_CPP_DIR}/${gname}.cc")
        endforeach()
        add_library(ps3recomp_ghidra STATIC ${PS3RECOMP_GHIDRA_SRCS})
        target_include_directories(ps3recomp_ghidra SYSTEM PUBLIC "${PS3RECOMP_GHIDRA_CPP_DIR}")
        target_compile_options(ps3recomp_ghidra PRIVATE -O2 -w -fexceptions)

        add_executable(ps3recomp
            ${CMAKE_SOURCE_DIR}/tools/recomp/ps3recomp_main.cpp
            ${CMAKE_SOURCE_DIR}/tools/recomp/ModuleExtractor.cpp
            ${CMAKE_SOURCE_DIR}/tools/recomp/GhidraCppLifter.cpp
            ${CMAKE_SOURCE_DIR}/tools/recomp/ModuleLifter.cpp
            ${CMAKE_SOURCE_DIR}/tools/recomp/ModuleCompiler.cpp)
        set_source_files_properties(
            ${CMAKE_SOURCE_DIR}/tools/recomp/ModuleLifter.cpp
            ${CMAKE_SOURCE_DIR}/tools/recomp/ModuleCompiler.cpp
            PROPERTIES
            COMPILE_FLAGS -fno-rtti
            SKIP_PRECOMPILE_HEADERS ON)
        set_source_files_properties(
            ${CMAKE_SOURCE_DIR}/tools/recomp/GhidraCppLifter.cpp
            PROPERTIES
            COMPILE_FLAGS -fexceptions
            SKIP_PRECOMPILE_HEADERS ON)
        target_compile_definitions(ps3recomp PRIVATE
            LLVM_AVAILABLE
            PS3RECOMP_DEFAULT_GHIDRA_HOME="${PS3RECOMP_GHIDRA_HOME}")
        target_include_directories(ps3recomp PRIVATE
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_CURRENT_SOURCE_DIR}
            ${CMAKE_SOURCE_DIR}/tools/recomp
            "${PS3RECOMP_GHIDRA_CPP_DIR}")
        if(TARGET 3rdparty_llvm)
            target_link_libraries(ps3recomp PRIVATE 3rdparty_llvm)
        endif()
        target_link_libraries(ps3recomp PRIVATE
            rpcs3_lib
            rpcs3_emu
            ps3recomp_ghidra
            3rdparty::wolfssl
            3rdparty::zlib
            3rdparty::fusion
            ${CMAKE_DL_LIBS}
            pthread
            rt)
        set_target_properties(ps3recomp PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    endif()
endif()

# Unit tests
if(BUILD_RPCS3_TESTS)
    find_package(GTest REQUIRED)

    message(STATUS "Building unit tests...")

    add_executable(rpcs3_test)

    target_sources(rpcs3_test
        PRIVATE
            tests/test.cpp
            tests/test_bit_set.cpp
            tests/test_fmt.cpp
            tests/test_pair.cpp
            tests/test_ppu_codegen_policy.cpp
            tests/test_tuple.cpp
            tests/test_simple_array.cpp
            tests/test_address_range.cpp
            tests/test_sys_fs.cpp
            tests/test_rsx_cfg.cpp
            tests/test_rsx_fp_asm.cpp
            tests/test_dmux_pamf.cpp
            tests/test_spu_analyser.cpp
            tests/test_spurs_event_flag.cpp
            tests/test_types_util.cpp
            tests/test_spu_web_dispatch.cpp
    )

    target_link_libraries(rpcs3_test
        PRIVATE
            rpcs3_lib
            rpcs3_emu
            GTest::gtest
            GTest::gmock
    )

    target_include_directories(rpcs3_test
        PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}
            ${CMAKE_CURRENT_SOURCE_DIR}/..
    )

    include(GoogleTest)
    gtest_discover_tests(rpcs3_test)

    if(RUN_RPCS3_TESTS)
        add_custom_target(run_tests
            ALL
            COMMAND ${CMAKE_CTEST_COMMAND} -j -VV --output-on-failure
            DEPENDS rpcs3_test
     )
    endif()
endif()
