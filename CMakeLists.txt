cmake_minimum_required(VERSION 3.20)

project(CXDebugger VERSION 0.1.0
    DESCRIPTION "C console, GUI and TUI debugger with native and emulator backends"
    LANGUAGES C)

include(GNUInstallDirs)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_console_registers.c")
    include(CTest)
else()
    set(BUILD_TESTING OFF)
endif()
# Compile only the optional format streams used by this application.
if(NOT TARGET xxfclib::xxfclib)
    set(XXFC_ENABLE_STREAM_DATASTRUCTS OFF)
    set(XXFC_ENABLE_STREAM_IMPORT OFF)
    # xxsymbols uses the shared native symbol and export readers.
    set(XXFC_ENABLE_STREAM_EXPORT ON)
    set(XXFC_ENABLE_STREAM_RESOURCES OFF)
    set(XXFC_ENABLE_STREAM_METADATA OFF)
    set(XXFC_ENABLE_STREAM_SYMBOLS ON)
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
option(CXDEBUGGER_BUILD_GUI "Build the native debugger window" ON)
option(CXDEBUGGER_BUILD_TUI "Build the terminal debugger window" ON)
set(_cxdebugger_dep_dir "${CMAKE_CURRENT_SOURCE_DIR}/dep")
if(NOT IS_DIRECTORY "${_cxdebugger_dep_dir}")
    set(_cxdebugger_dep_dir "${CMAKE_CURRENT_SOURCE_DIR}/../_mylibs")
endif()
set(CXDEBUGGER_XXWIDGETS_SOURCE_DIR "${_cxdebugger_dep_dir}/xxwidgets"
    CACHE PATH "Path to the xxwidgets source checkout")
set(CXDEBUGGER_MACOS_SIGN_IDENTITY "" CACHE STRING "Optional macOS signing identity; '-' selects ad-hoc development signing")

foreach(_library cdisasm xxemul xxdebug xxfclib xxdebugscript)
    string(TOUPPER "${_library}" _upper)
    set(CXDEBUGGER_${_upper}_SOURCE_DIR
        "${_cxdebugger_dep_dir}/${_library}"
        CACHE PATH "Path to the ${_library} source checkout")
    if(NOT EXISTS "${CXDEBUGGER_${_upper}_SOURCE_DIR}/CMakeLists.txt")
        message(FATAL_ERROR "Set CXDEBUGGER_${_upper}_SOURCE_DIR to the ${_library} checkout")
    endif()
endforeach()

set(XXDEBUG_XXEMUL_SOURCE_DIR "${CXDEBUGGER_XXEMUL_SOURCE_DIR}" CACHE PATH "" FORCE)
set(XXDEBUG_CDISASM_SOURCE_DIR "${CXDEBUGGER_CDISASM_SOURCE_DIR}" CACHE PATH "" FORCE)
set(XXDEBUG_XXFCLIB_SOURCE_DIR "${CXDEBUGGER_XXFCLIB_SOURCE_DIR}" CACHE PATH "" FORCE)
set(XXDEBUG_BUILD_TOOLS OFF CACHE BOOL "Build CXDebugger as the frontend" FORCE)
set(XXDEBUG_BUILD_TESTS OFF CACHE BOOL "Build dependencies without tests" FORCE)
set(XXDEBUG_WITH_EMUL ON CACHE BOOL "Enable emulator debugging" FORCE)
set(XXDEBUG_WITH_NATIVE ON CACHE BOOL "Enable native debugging")
set(XXEMUL_BUILD_CLI OFF CACHE BOOL "Build CXDebugger as the frontend" FORCE)
set(XXEMUL_BUILD_VIEWER OFF CACHE BOOL "Build CXDebugger as the frontend" FORCE)
set(XXEMUL_BUILD_TESTS OFF CACHE BOOL "Build dependencies without tests" FORCE)

if(XXEMUL_ENABLE_CPM)
    enable_language(CXX)
endif()

# xxemul creates xxfclib before the frontends, scripts and symbol readers.
# Even a single-CPU debugger needs the DWARF and PE readers omitted by
# xxemul's default native_emul profile.
if(NOT DEFINED XXFC_BUILD_PROFILE)
    set(XXFC_BUILD_PROFILE full)
endif()
# The host debugger and the full xxfclib profile need x86 disassembly
# even when the guest runtime includes only non-x86 CPUs.
set(XXEMUL_CDISASM_REQUIRE_X86 ON)
if(NOT TARGET xxdebug::xxdebug)
    add_subdirectory("${CXDEBUGGER_XXDEBUG_SOURCE_DIR}"
        "${CMAKE_CURRENT_BINARY_DIR}/deps/xxdebug" EXCLUDE_FROM_ALL)
endif()
if(NOT TARGET xxdebugscript::xxdebugscript)
    add_subdirectory("${CXDEBUGGER_XXDEBUGSCRIPT_SOURCE_DIR}"
        "${CMAKE_CURRENT_BINARY_DIR}/deps/xxdebugscript" EXCLUDE_FROM_ALL)
endif()
foreach(_library cdisasm xxemul xxdebug xxfclib xxdebugscript)
    if(NOT TARGET ${_library}::${_library})
        message(FATAL_ERROR "CXDebugger requires the ${_library}::${_library} target")
    endif()
endforeach()

add_executable(CXDebugger src/main.c src/preview.c src/preview.h)
if(TARGET xxdebug_autopages)
    set_target_properties(xxdebug_autopages PROPERTIES LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
    install(TARGETS xxdebug_autopages LIBRARY DESTINATION "${CMAKE_INSTALL_BINDIR}")
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(CXDebugger PRIVATE src/bookmarks.c)
    option(CXDEBUGGER_LIBEDIT "Enable interactive CLI history and completion with libedit" ON)
    if(CXDEBUGGER_LIBEDIT)
        find_library(CXDEBUGGER_EDIT_LIBRARY NAMES edit libedit.so.2)
        if(CXDEBUGGER_EDIT_LIBRARY)
            target_sources(CXDebugger PRIVATE src/console_line.c)
            target_compile_definitions(CXDebugger PRIVATE CXDEBUGGER_LIBEDIT)
            target_link_libraries(CXDebugger PRIVATE "${CXDEBUGGER_EDIT_LIBRARY}")
            find_path(CXDEBUGGER_EDIT_INCLUDE editline/readline.h)
            if(CXDEBUGGER_EDIT_INCLUDE)
                target_include_directories(CXDebugger PRIVATE "${CXDEBUGGER_EDIT_INCLUDE}")
                target_compile_definitions(CXDebugger PRIVATE CXDEBUGGER_EDIT_HEADER)
            endif()
        endif()
    endif()
endif()
if(XXDEBUGSCRIPT_WITH_XXDEBUG)
    target_compile_definitions(CXDebugger PRIVATE CXDEBUGGER_MANAGED_SCRIPTS=1)
endif()
target_compile_features(CXDebugger PRIVATE c_std_11)
target_compile_definitions(CXDebugger PRIVATE CXDEBUGGER_VERSION="${CXDebugger_VERSION}")
target_link_libraries(CXDebugger PRIVATE
    xxdebugscript::xxdebugscript xxdebug::xxdebug cdisasm::cdisasm xxemul::xxemul xxfclib::xxfclib)
if(MSVC)
    target_compile_options(CXDebugger PRIVATE /W4 /utf-8)
    target_compile_definitions(CXDebugger PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(CXDebugger PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_definitions(CXDebugger PRIVATE _POSIX_C_SOURCE=200809L)
endif()

set(_cxdebugger_frontends CXDebugger)
# Console, GUI and TUI share the debugger adapter and trace writer.
if(NOT TARGET xxwidgets::xxwidgets)
    if(NOT EXISTS "${CXDEBUGGER_XXWIDGETS_SOURCE_DIR}/CMakeLists.txt")
        message(FATAL_ERROR "Set CXDEBUGGER_XXWIDGETS_SOURCE_DIR to the xxwidgets checkout")
    endif()
    function(cxdebugger_add_widgets)
        set(BUILD_TESTING OFF)
        set(XXWIDGETS_BUILD_TESTS OFF)
        set(XXWIDGETS_BUILD_EXAMPLES OFF)
        set(XXWIDGETS_BUILD_SETTINGS OFF)
        set(XXWIDGETS_BUILD_INSPECTORS OFF)
        set(XXWIDGETS_BUILD_DEBUGGER ON)
        set(XXWIDGETS_BUILD_EMULATOR OFF)
        set(XXWIDGETS_XXDEBUG_DIR "${CXDEBUGGER_XXDEBUG_SOURCE_DIR}")
        set(XXWIDGETS_XXFCLIB_DIR "${CXDEBUGGER_XXFCLIB_SOURCE_DIR}")
        if(NOT CXDEBUGGER_BUILD_GUI)
            get_property(_had_native_backend CACHE XXWIDGETS_NATIVE_BACKEND PROPERTY TYPE SET)
            if(_had_native_backend)
                get_property(_saved_native_backend CACHE XXWIDGETS_NATIVE_BACKEND PROPERTY VALUE)
                get_property(_saved_native_type CACHE XXWIDGETS_NATIVE_BACKEND PROPERTY TYPE)
                get_property(_saved_native_help CACHE XXWIDGETS_NATIVE_BACKEND PROPERTY HELPSTRING)
            endif()
            set(XXWIDGETS_NATIVE_BACKEND none CACHE STRING "Native backend disabled for a non-GUI dependency" FORCE)
        endif()
        add_subdirectory("${CXDEBUGGER_XXWIDGETS_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/deps/xxwidgets" EXCLUDE_FROM_ALL)
        if(NOT CXDEBUGGER_BUILD_GUI)
            if(_had_native_backend)
                set(XXWIDGETS_NATIVE_BACKEND "${_saved_native_backend}" CACHE "${_saved_native_type}" "${_saved_native_help}" FORCE)
            else()
                unset(XXWIDGETS_NATIVE_BACKEND CACHE)
            endif()
        endif()
    endfunction()
    cxdebugger_add_widgets()
endif()

if(NOT TARGET xxwidgets::debugger)
    message(FATAL_ERROR "CXDebugger requires xxwidgets::debugger for shared trace support. Enable XXWIDGETS_BUILD_DEBUGGER before the first xxwidgets add_subdirectory in the parent project.")
endif()
if(CXDEBUGGER_BUILD_GUI)
    get_target_property(_cxdebugger_widget_definitions xxwidgets COMPILE_DEFINITIONS)
    if(NOT "XXWIDGETS_HAS_NATIVE" IN_LIST _cxdebugger_widget_definitions)
        message(FATAL_ERROR "CXDebuggerGUI needs a native xxwidgets backend. Set XXWIDGETS_NATIVE_BACKEND=auto, or configure CXDEBUGGER_BUILD_GUI=OFF.")
    endif()
endif()
add_library(cxdebugger_trace STATIC src/trace_format.c src/trace_format.h
    src/trace_writer.c src/trace_writer.h)
target_link_libraries(cxdebugger_trace PUBLIC xxwidgets::debugger)
target_include_directories(cxdebugger_trace PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_features(cxdebugger_trace PUBLIC c_std_11)
if(MSVC)
    target_compile_options(cxdebugger_trace PRIVATE /W4 /utf-8)
    target_compile_definitions(cxdebugger_trace PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(cxdebugger_trace PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_definitions(cxdebugger_trace PRIVATE _POSIX_C_SOURCE=200809L)
endif()
target_link_libraries(CXDebugger PRIVATE cxdebugger_trace)

add_library(cxdebugger_console_target STATIC src/console_target.c src/console_target.h)
target_link_libraries(cxdebugger_console_target PUBLIC cxdebugger_trace)
target_compile_features(cxdebugger_console_target PUBLIC c_std_11)
if(MSVC)
    target_compile_options(cxdebugger_console_target PRIVATE /W4 /utf-8)
    target_compile_definitions(cxdebugger_console_target PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(cxdebugger_console_target PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_definitions(cxdebugger_console_target PRIVATE _POSIX_C_SOURCE=200809L)
endif()
target_link_libraries(CXDebugger PRIVATE cxdebugger_console_target)

add_library(cxdebugger_worker STATIC src/worker.c src/worker.h src/snapshot.c src/snapshot.h src/preview.c src/preview.h src/capture_previews.c)
target_link_libraries(cxdebugger_worker PUBLIC cxdebugger_trace PRIVATE cdisasm::cdisasm)
# Symbol lookup and captured caller frames are independent of GTK.
# Keep terminal-only builds possible with a minimal checkout.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(CXDEBUGGER_XXSYMBOLS_SOURCE_DIR "${_cxdebugger_dep_dir}/xxsymbols" CACHE PATH "Path to xxsymbols")
    option(CXDEBUGGER_TUI_SYMBOLS "Use available xxsymbols in Linux terminal-only builds" ON)
    set(_cx_tui_symbols OFF)
    if(CXDEBUGGER_BUILD_TUI AND CXDEBUGGER_TUI_SYMBOLS)
        if(TARGET xxsymbols::xxsymbols OR EXISTS "${CXDEBUGGER_XXSYMBOLS_SOURCE_DIR}/CMakeLists.txt")
            set(_cx_tui_symbols ON)
        elseif(NOT CXDEBUGGER_BUILD_GUI)
            message(STATUS "xxsymbols unavailable. Building the TUI without symbol and caller views.")
        endif()
    endif()
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND (CXDEBUGGER_BUILD_GUI OR _cx_tui_symbols))
    function(cxdebugger_add_symbols)
        set(XXSYMBOLS_WITH_NET OFF)
        set(XXSYMBOLS_WITH_PYTHON OFF)
        set(XXSYMBOLS_WITH_PDB OFF)
        set(XXSYMBOLS_WITH_PORTABLE_PDB OFF)
        set(XXSYMBOLS_WITH_UNWIND ON)
        set(XXSYMBOLS_WITH_DWARF ON)
        set(XXSYMBOLS_WITH_SYMTAB ON)
        add_subdirectory("${CXDEBUGGER_XXSYMBOLS_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/deps/xxsymbols" EXCLUDE_FROM_ALL)
    endfunction()
    if(NOT TARGET xxsymbols::xxsymbols)
        cxdebugger_add_symbols()
    endif()
    target_sources(cxdebugger_worker PRIVATE src/symbols.c src/contexts.c)
    # Persistence only uses GLib, including in terminal-only builds.
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(CX_STORE_GLIB QUIET IMPORTED_TARGET glib-2.0)
    endif()
    if(TARGET PkgConfig::CX_STORE_GLIB)
        target_sources(cxdebugger_worker PRIVATE src/breakpoint_store.c)
        target_link_libraries(cxdebugger_worker PRIVATE PkgConfig::CX_STORE_GLIB)
        target_compile_definitions(cxdebugger_worker PUBLIC CXDEBUGGER_STORE)
    endif()
    target_link_libraries(cxdebugger_worker PRIVATE xxsymbols::xxsymbols)
    target_compile_definitions(cxdebugger_worker PUBLIC CXDEBUGGER_SYMBOLS)
    target_link_libraries(CXDebugger PRIVATE cxdebugger_worker)
endif()
target_include_directories(cxdebugger_worker PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_features(cxdebugger_worker PUBLIC c_std_11)
if(MSVC)
    target_compile_options(cxdebugger_worker PRIVATE /W4 /utf-8)
    target_compile_definitions(cxdebugger_worker PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(cxdebugger_worker PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_definitions(cxdebugger_worker PRIVATE _POSIX_C_SOURCE=200809L)
endif()
add_library(cxdebugger_ui STATIC src/ui.c src/ui.h)
target_link_libraries(cxdebugger_ui PUBLIC cxdebugger_worker)
target_compile_features(cxdebugger_ui PUBLIC c_std_11)
target_compile_definitions(cxdebugger_ui PRIVATE CXDEBUGGER_VERSION="${CXDebugger_VERSION}")
if(MSVC)
    target_compile_options(cxdebugger_ui PRIVATE /W4 /utf-8)
    target_compile_definitions(cxdebugger_ui PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(cxdebugger_ui PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_definitions(cxdebugger_ui PRIVATE _POSIX_C_SOURCE=200809L)
endif()
if(CXDEBUGGER_BUILD_GUI)
    if(UNIX AND NOT APPLE)
        find_package(PkgConfig REQUIRED)
        pkg_check_modules(CX_COLORS_GTK REQUIRED IMPORTED_TARGET gtk+-3.0>=3.16)
        # Keep the GTK language menu and the embedded catalogs in sync.
        set(cx_catalog_data "")
        set(cx_catalog_entries "")
        macro(cx_embed_language code label)
            set(cx_catalog "${CMAKE_CURRENT_SOURCE_DIR}/po/${code}.po")
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${cx_catalog}")
            file(READ "${cx_catalog}" cx_bytes HEX)
            string(REGEX REPLACE "(..)" "0x\\1," cx_bytes "${cx_bytes}")
            string(APPEND cx_catalog_data "static const unsigned char catalog_${code}[] = { ${cx_bytes} };\n")
            string(APPEND cx_catalog_entries "    {\"${code}\", \"${label}\", catalog_${code}, sizeof(catalog_${code})},\n")
        endmacro()
        cx_embed_language(ru "Русский")
        cx_embed_language(de "Deutsch")
        cx_embed_language(es "Español")
        configure_file(src/catalog.h.in cx_catalog.h @ONLY)
        target_include_directories(cxdebugger_ui PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
        if(NOT TARGET PkgConfig::CX_STORE_GLIB)
            target_sources(cxdebugger_ui PRIVATE src/breakpoint_store.c)
        endif()
        target_sources(cxdebugger_ui PRIVATE src/disasm_colors.c src/fonts.c src/shortcuts.c src/debugger_options.c src/trace_options.c)
        target_link_libraries(cxdebugger_ui PRIVATE PkgConfig::CX_COLORS_GTK)
        target_compile_definitions(cxdebugger_ui PRIVATE CXDEBUGGER_GTK_COLORS)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            target_sources(cxdebugger_ui PRIVATE src/script_dialog.c)
            foreach(_script TraceOpcodes PEInformation ELFInformation)
                configure_file("${CXDEBUGGER_XXDEBUGSCRIPT_SOURCE_DIR}/debugscripts/Examples/${_script}.ds"
                               "scripts/${_script}.ds" COPYONLY)
            endforeach()
            target_sources(cxdebugger_ui PRIVATE src/symbol_options.c src/table_csv.c src/table_layout.c src/modules.c src/breakpoints.c src/log.c src/context_view.c src/source_view.c src/memory_map.c src/bookmarks.c src/bookmark_view.c src/hex_find.c src/state_view.c)
        endif()
    endif()
    add_executable(CXDebuggerGUI WIN32 MACOSX_BUNDLE src/gui.c)
    target_link_libraries(CXDebuggerGUI PRIVATE cxdebugger_ui)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_dependencies(CXDebuggerGUI CXDebugger)
    endif()
    if(WIN32)
        target_link_libraries(CXDebuggerGUI PRIVATE shell32)
    endif()
    set_target_properties(CXDebuggerGUI PROPERTIES
        MACOSX_BUNDLE_GUI_IDENTIFIER "org.horsicq.CXDebugger"
        MACOSX_BUNDLE_BUNDLE_NAME "CXDebugger"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${CXDebugger_VERSION}")
    list(APPEND _cxdebugger_frontends CXDebuggerGUI)
endif()
if(CXDEBUGGER_BUILD_TUI)
    add_executable(CXDebuggerTUI src/tui.c)
    target_link_libraries(CXDebuggerTUI PRIVATE cxdebugger_ui)
    list(APPEND _cxdebugger_frontends CXDebuggerTUI)
endif()
if(APPLE AND NOT CXDEBUGGER_MACOS_SIGN_IDENTITY STREQUAL "")
    find_program(CXDEBUGGER_CODESIGN codesign REQUIRED)
    foreach(_frontend IN LISTS _cxdebugger_frontends)
        if(_frontend STREQUAL "CXDebuggerGUI")
            set(_cxdebugger_sign_target "$<TARGET_BUNDLE_DIR:CXDebuggerGUI>")
        else()
            set(_cxdebugger_sign_target "$<TARGET_FILE:${_frontend}>")
        endif()
        add_custom_command(TARGET ${_frontend} POST_BUILD
            COMMAND "${CXDEBUGGER_CODESIGN}" --force --sign "${CXDEBUGGER_MACOS_SIGN_IDENTITY}"
                --entitlements "${CMAKE_CURRENT_SOURCE_DIR}/macos/debugger.entitlements" "${_cxdebugger_sign_target}"
            VERBATIM COMMENT "Signing ${_frontend} with the debugger entitlement")
    endforeach()
endif()
install(TARGETS ${_cxdebugger_frontends}
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" BUNDLE DESTINATION .)

if(BUILD_TESTING AND NOT CMAKE_CROSSCOMPILING)
    add_executable(CXDebuggerArchitectureTests "${CXDEBUGGER_XXWIDGETS_SOURCE_DIR}/tests/test_debugger_arch.c")
    target_link_libraries(CXDebuggerArchitectureTests PRIVATE xxwidgets::xxwidgets)
    add_test(NAME cxdebugger_register_architectures COMMAND CXDebuggerArchitectureTests)
    add_executable(CXDebuggerConsoleRegisterTests tests/test_console_registers.c)
    target_link_libraries(CXDebuggerConsoleRegisterTests PRIVATE cxdebugger_console_target)
    target_compile_features(CXDebuggerConsoleRegisterTests PRIVATE c_std_11)
    add_test(NAME cxdebugger_console_registers COMMAND CXDebuggerConsoleRegisterTests)
    set_tests_properties(cxdebugger_console_registers PROPERTIES TIMEOUT 15)
    add_executable(CXDebuggerSoftwareEncodingTests tests/test_software_encodings.c)
    target_link_libraries(CXDebuggerSoftwareEncodingTests PRIVATE xxdebug::xxdebug)
    target_compile_features(CXDebuggerSoftwareEncodingTests PRIVATE c_std_11)
    add_test(NAME cxdebugger_software_encodings COMMAND CXDebuggerSoftwareEncodingTests)
    set_tests_properties(cxdebugger_software_encodings PROPERTIES TIMEOUT 30 LABELS "breakpoints;backend")
    if(EXISTS "${CXDEBUGGER_XXDEBUG_SOURCE_DIR}/tests/fixtures/bin/test.com")
        add_executable(CXDebuggerBreakpointTypeTests tests/test_breakpoint_types.c)
        target_link_libraries(CXDebuggerBreakpointTypeTests PRIVATE xxdebug::xxdebug)
        target_compile_features(CXDebuggerBreakpointTypeTests PRIVATE c_std_11)
        add_test(NAME cxdebugger_breakpoint_types
            COMMAND CXDebuggerBreakpointTypeTests "${CXDEBUGGER_XXDEBUG_SOURCE_DIR}/tests/fixtures/bin/test.com")
        set_tests_properties(cxdebugger_breakpoint_types PROPERTIES TIMEOUT 30 LABELS "breakpoints;backend")
        add_executable(CXDebuggerBreakpointAccessTests tests/test_breakpoint_access.c)
        target_link_libraries(CXDebuggerBreakpointAccessTests PRIVATE xxdebug::xxdebug)
        target_compile_features(CXDebuggerBreakpointAccessTests PRIVATE c_std_11)
        add_test(NAME cxdebugger_breakpoint_access
            COMMAND CXDebuggerBreakpointAccessTests "${CXDEBUGGER_XXDEBUG_SOURCE_DIR}/tests/fixtures/bin/test.com")
        set_tests_properties(cxdebugger_breakpoint_access PROPERTIES TIMEOUT 30 LABELS "breakpoints;backend")
        add_executable(CXDebuggerBreakpointPolicyTests tests/test_breakpoint_policy.c)
        target_link_libraries(CXDebuggerBreakpointPolicyTests PRIVATE xxdebug::xxdebug)
        target_compile_features(CXDebuggerBreakpointPolicyTests PRIVATE c_std_11)
        add_test(NAME cxdebugger_breakpoint_policy
            COMMAND CXDebuggerBreakpointPolicyTests "${CXDEBUGGER_XXDEBUG_SOURCE_DIR}/tests/fixtures/bin/test.com")
        set_tests_properties(cxdebugger_breakpoint_policy PROPERTIES TIMEOUT 30 LABELS "breakpoints;backend")
    endif()
endif()

if(BUILD_TESTING AND TARGET cxdebugger_worker AND NOT CMAKE_CROSSCOMPILING)
    set(_cxdebugger_test_fixture "${CXDEBUGGER_XXDEBUG_SOURCE_DIR}/tests/fixtures/bin/test.com")
    if(EXISTS "${_cxdebugger_test_fixture}")
        add_executable(CXDebuggerProjectTests tests/test_project_launch.c)
        target_link_libraries(CXDebuggerProjectTests PRIVATE cxdebugger_worker)
        target_compile_features(CXDebuggerProjectTests PRIVATE c_std_11)
        add_test(NAME cxdebugger_project_launch
            COMMAND CXDebuggerProjectTests "${_cxdebugger_test_fixture}")
        set_tests_properties(cxdebugger_project_launch PROPERTIES TIMEOUT 30)
        add_executable(CXDebuggerWorkerBreakpointTypeTests tests/test_worker_breakpoint_types.c)
        target_link_libraries(CXDebuggerWorkerBreakpointTypeTests PRIVATE cxdebugger_worker)
        target_compile_features(CXDebuggerWorkerBreakpointTypeTests PRIVATE c_std_11)
        add_test(NAME cxdebugger_worker_breakpoint_types
            COMMAND CXDebuggerWorkerBreakpointTypeTests "${_cxdebugger_test_fixture}")
        set_tests_properties(cxdebugger_worker_breakpoint_types PROPERTIES TIMEOUT 30 LABELS "breakpoints;worker")
        add_executable(CXDebuggerWorkerBreakpointAccessTests tests/test_worker_breakpoint_access.c)
        target_link_libraries(CXDebuggerWorkerBreakpointAccessTests PRIVATE cxdebugger_worker)
        target_compile_features(CXDebuggerWorkerBreakpointAccessTests PRIVATE c_std_11)
        add_test(NAME cxdebugger_worker_breakpoint_access
            COMMAND CXDebuggerWorkerBreakpointAccessTests "${_cxdebugger_test_fixture}")
        set_tests_properties(cxdebugger_worker_breakpoint_access PROPERTIES TIMEOUT 30 LABELS "breakpoints;worker")
        add_executable(CXDebuggerWorkerBreakpointPolicyTests tests/test_worker_breakpoint_policy.c)
        target_link_libraries(CXDebuggerWorkerBreakpointPolicyTests PRIVATE cxdebugger_worker)
        target_compile_features(CXDebuggerWorkerBreakpointPolicyTests PRIVATE c_std_11)
        add_test(NAME cxdebugger_worker_breakpoint_policy
            COMMAND CXDebuggerWorkerBreakpointPolicyTests "${_cxdebugger_test_fixture}")
        set_tests_properties(cxdebugger_worker_breakpoint_policy PROPERTIES TIMEOUT 30 LABELS "breakpoints;worker")
        add_executable(CXDebuggerWorkerSoftwareEncodingTests tests/test_worker_software_encodings.c)
        target_link_libraries(CXDebuggerWorkerSoftwareEncodingTests PRIVATE cxdebugger_worker)
        target_compile_features(CXDebuggerWorkerSoftwareEncodingTests PRIVATE c_std_11)
        add_test(NAME cxdebugger_worker_software_encodings
            COMMAND CXDebuggerWorkerSoftwareEncodingTests "${_cxdebugger_test_fixture}"
                "${CXDEBUGGER_XXDEBUG_SOURCE_DIR}/tests/fixtures/bin/test_elf64")
        set_tests_properties(cxdebugger_worker_software_encodings PROPERTIES TIMEOUT 30 LABELS "breakpoints;worker")
    endif()
    unset(_cxdebugger_test_fixture)
    add_executable(CXDebuggerSnapshotTests tests/test_snapshot.c)
    target_link_libraries(CXDebuggerSnapshotTests PRIVATE cxdebugger_worker)
    add_test(NAME cxdebugger_snapshot COMMAND CXDebuggerSnapshotTests)
    set_tests_properties(cxdebugger_snapshot PROPERTIES TIMEOUT 15)
    add_executable(CXDebuggerTraceFormatTests tests/test_trace_format.c)
    target_link_libraries(CXDebuggerTraceFormatTests PRIVATE cxdebugger_worker)
    add_test(NAME cxdebugger_trace_format COMMAND CXDebuggerTraceFormatTests)
    set_tests_properties(cxdebugger_trace_format PROPERTIES TIMEOUT 15)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$" AND XXDEBUG_WITH_NATIVE)
        add_executable(CXDebuggerWorkerAttachTests tests/test_worker_attach.c)
        target_link_libraries(CXDebuggerWorkerAttachTests PRIVATE cxdebugger_worker)
        add_test(NAME cxdebugger_worker_attach COMMAND CXDebuggerWorkerAttachTests)
        set_tests_properties(cxdebugger_worker_attach PROPERTIES TIMEOUT 20)
        add_executable(CXDebuggerTraceTests tests/test_trace.c)
        target_link_libraries(CXDebuggerTraceTests PRIVATE cxdebugger_worker)
        add_test(NAME cxdebugger_trace
            COMMAND CXDebuggerTraceTests
                "${CXDEBUGGER_XXDEBUG_SOURCE_DIR}/tests/fixtures/bin/test.com"
                "${CXDEBUGGER_XXDEBUG_SOURCE_DIR}/tests/fixtures/bin/test_elf64"
                "${CXDEBUGGER_XXDEBUG_SOURCE_DIR}/tests/fixtures/bin/test_spin64")
        set_tests_properties(cxdebugger_trace PROPERTIES TIMEOUT 60)
    endif()
endif()

if(BUILD_TESTING AND CXDEBUGGER_BUILD_TUI AND UNIX AND NOT CMAKE_CROSSCOMPILING)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    set(_cxdebugger_tui_fixture "${CXDEBUGGER_XXDEBUG_SOURCE_DIR}/tests/fixtures/bin/test.com")
    if(Python3_Interpreter_FOUND AND EXISTS "${_cxdebugger_tui_fixture}")
        add_test(NAME cxdebugger_tui_smoke
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tui_smoke.py"
                $<TARGET_FILE:CXDebuggerTUI> "${_cxdebugger_tui_fixture}"
                --artifacts "${CMAKE_CURRENT_BINARY_DIR}/test-artifacts/tui-smoke")
        set_tests_properties(cxdebugger_tui_smoke PROPERTIES TIMEOUT 45)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$" AND XXDEBUG_WITH_NATIVE)
            set(_cxdebugger_elf_fixture "${CXDEBUGGER_XXDEBUG_SOURCE_DIR}/tests/fixtures/bin/test_elf64")
            if(EXISTS "${_cxdebugger_elf_fixture}")
                add_test(NAME cxdebugger_tui_elf_project
                    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tui_elf_project.py"
                        $<TARGET_FILE:CXDebuggerTUI> "${_cxdebugger_elf_fixture}"
                        --artifacts "${CMAKE_CURRENT_BINARY_DIR}/test-artifacts/tui-elf-project")
                set_tests_properties(cxdebugger_tui_elf_project PROPERTIES TIMEOUT 45)
                add_test(NAME cxdebugger_tui_trace
                    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tui_trace.py"
                        $<TARGET_FILE:CXDebuggerTUI> "${_cxdebugger_elf_fixture}"
                        --artifacts "${CMAKE_CURRENT_BINARY_DIR}/test-artifacts/tui-trace")
                set_tests_properties(cxdebugger_tui_trace PROPERTIES TIMEOUT 45)
            endif()
            unset(_cxdebugger_elf_fixture)
            set(_cxdebugger_spin_fixture "${CXDEBUGGER_XXDEBUG_SOURCE_DIR}/tests/fixtures/bin/test_spin64")
            if(EXISTS "${_cxdebugger_spin_fixture}")
                add_test(NAME cxdebugger_tui_worker
                    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tui_worker.py"
                        $<TARGET_FILE:CXDebuggerTUI> "${_cxdebugger_spin_fixture}"
                        --artifacts "${CMAKE_CURRENT_BINARY_DIR}/test-artifacts/tui-worker")
                set_tests_properties(cxdebugger_tui_worker PROPERTIES TIMEOUT 40)
            endif()
            unset(_cxdebugger_spin_fixture)
        endif()
    endif()
    unset(_cxdebugger_tui_fixture)
endif()

if(BUILD_TESTING AND UNIX AND NOT CMAKE_CROSSCOMPILING)
    add_executable(CXDebuggerBookmarkLifetimeTests tests/test_bookmark_lifetime.c)
    add_test(NAME cxdebugger_bookmark_lifetime COMMAND CXDebuggerBookmarkLifetimeTests)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    set(_cxdebugger_console_fixture "${CXDEBUGGER_XXDEBUG_SOURCE_DIR}/tests/fixtures/bin/test.com")
    set(_cxdebugger_console_elf "${CXDEBUGGER_XXDEBUG_SOURCE_DIR}/tests/fixtures/bin/test_elf64")
    if(Python3_Interpreter_FOUND AND EXISTS "${_cxdebugger_console_fixture}")
        set(_cxdebugger_console_options)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$" AND XXDEBUG_WITH_NATIVE AND EXISTS "${_cxdebugger_console_elf}")
            list(APPEND _cxdebugger_console_options --elf "${_cxdebugger_console_elf}")
        endif()
        add_test(NAME cxdebugger_console_smoke
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_console_smoke.py"
                $<TARGET_FILE:CXDebugger> "${_cxdebugger_console_fixture}" ${_cxdebugger_console_options}
                --artifacts "${CMAKE_CURRENT_BINARY_DIR}/test-artifacts/console-smoke")
        set_tests_properties(cxdebugger_console_smoke PROPERTIES TIMEOUT 90)
        add_test(NAME cxdebugger_console_commands
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_console_commands.py"
                $<TARGET_FILE:CXDebugger> "${_cxdebugger_console_fixture}" ${_cxdebugger_console_options}
                --artifacts "${CMAKE_CURRENT_BINARY_DIR}/test-artifacts/console-commands")
        set_tests_properties(cxdebugger_console_commands PROPERTIES TIMEOUT 90)
        if(_cxdebugger_console_options)
            set(_cxdebugger_breakpoint_ui_options)
            if(CXDEBUGGER_BUILD_TUI)
                list(APPEND _cxdebugger_breakpoint_ui_options --tui $<TARGET_FILE:CXDebuggerTUI>)
            endif()
            add_test(NAME cxdebugger_breakpoint_smoke
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_breakpoint_types.py"
                    $<TARGET_FILE:CXDebugger> "${_cxdebugger_console_elf}" ${_cxdebugger_breakpoint_ui_options}
                    --artifacts "${CMAKE_CURRENT_BINARY_DIR}/test-artifacts/breakpoint-types")
            set_tests_properties(cxdebugger_breakpoint_smoke PROPERTIES TIMEOUT 90 LABELS "breakpoints;smoke")
            add_test(NAME cxdebugger_breakpoint_access_smoke
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_breakpoint_access.py"
                    $<TARGET_FILE:CXDebugger> "${_cxdebugger_console_elf}" ${_cxdebugger_breakpoint_ui_options}
                    --artifacts "${CMAKE_CURRENT_BINARY_DIR}/test-artifacts/breakpoint-access")
            set_tests_properties(cxdebugger_breakpoint_access_smoke PROPERTIES TIMEOUT 90 LABELS "breakpoints;smoke")
            add_test(NAME cxdebugger_breakpoint_policy_smoke
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_breakpoint_policy.py"
                    $<TARGET_FILE:CXDebugger> "${_cxdebugger_console_elf}" ${_cxdebugger_breakpoint_ui_options}
                    --artifacts "${CMAKE_CURRENT_BINARY_DIR}/test-artifacts/breakpoint-policy")
            set_tests_properties(cxdebugger_breakpoint_policy_smoke PROPERTIES TIMEOUT 120 LABELS "breakpoints;smoke")
            add_test(NAME cxdebugger_software_encodings_smoke
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_software_encodings.py"
                    $<TARGET_FILE:CXDebugger> "${_cxdebugger_console_elf}" ${_cxdebugger_breakpoint_ui_options}
                    --artifacts "${CMAKE_CURRENT_BINARY_DIR}/test-artifacts/software-encodings")
            set_tests_properties(cxdebugger_software_encodings_smoke PROPERTIES TIMEOUT 120 LABELS "breakpoints;smoke")
            unset(_cxdebugger_breakpoint_ui_options)
            if(CXDEBUGGER_BUILD_TUI)
                add_test(NAME cxdebugger_console_trace_parity
                    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_console_trace_parity.py"
                        $<TARGET_FILE:CXDebugger> $<TARGET_FILE:CXDebuggerTUI> "${_cxdebugger_console_elf}"
                        --artifacts "${CMAKE_CURRENT_BINARY_DIR}/test-artifacts/console-tui-parity")
                set_tests_properties(cxdebugger_console_trace_parity PROPERTIES TIMEOUT 90)
            endif()
            if(CXDEBUGGER_BUILD_GUI)
                find_program(CXDEBUGGER_XVFB_RUN xvfb-run)
                find_program(CXDEBUGGER_XDOTOOL xdotool)
                if(CXDEBUGGER_XVFB_RUN AND CXDEBUGGER_XDOTOOL)
                    # Keep this private display alive between consecutive GUI launches
                    # and short-lived xdotool queries during startup.
                    set(_cx_gui_screen "-screen 0 1280x1024x24 -noreset")
                    add_test(NAME cxdebugger_breakpoint_gui_smoke
                        COMMAND "${CXDEBUGGER_XVFB_RUN}" -a -s "${_cx_gui_screen}" "${Python3_EXECUTABLE}"
                            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_breakpoint_types.py"
                            $<TARGET_FILE:CXDebugger> "${_cxdebugger_console_elf}" --gui $<TARGET_FILE:CXDebuggerGUI>
                            --artifacts "${CMAKE_CURRENT_BINARY_DIR}/test-artifacts/breakpoint-gui")
                    set_tests_properties(cxdebugger_breakpoint_gui_smoke PROPERTIES TIMEOUT 90 LABELS "breakpoints;smoke;gui")
                    add_test(NAME cxdebugger_breakpoint_access_gui_smoke
                        COMMAND "${CXDEBUGGER_XVFB_RUN}" -a -s "${_cx_gui_screen}" "${Python3_EXECUTABLE}"
                            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_breakpoint_access.py"
                            $<TARGET_FILE:CXDebugger> "${_cxdebugger_console_elf}" --gui $<TARGET_FILE:CXDebuggerGUI>
                            --artifacts "${CMAKE_CURRENT_BINARY_DIR}/test-artifacts/breakpoint-access-gui")
                    set_tests_properties(cxdebugger_breakpoint_access_gui_smoke PROPERTIES TIMEOUT 90 LABELS "breakpoints;smoke;gui")
                    add_test(NAME cxdebugger_breakpoint_policy_gui_smoke
                        COMMAND "${CXDEBUGGER_XVFB_RUN}" -a -s "${_cx_gui_screen}" "${Python3_EXECUTABLE}"
                            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_breakpoint_policy.py"
                            $<TARGET_FILE:CXDebugger> "${_cxdebugger_console_elf}" --gui $<TARGET_FILE:CXDebuggerGUI>
                            --artifacts "${CMAKE_CURRENT_BINARY_DIR}/test-artifacts/breakpoint-policy-gui")
                    set_tests_properties(cxdebugger_breakpoint_policy_gui_smoke PROPERTIES TIMEOUT 120 LABELS "breakpoints;smoke;gui")
                    add_test(NAME cxdebugger_software_encodings_gui_smoke
                        COMMAND "${CXDEBUGGER_XVFB_RUN}" -a -s "${_cx_gui_screen}" "${Python3_EXECUTABLE}"
                            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_software_encodings.py"
                            $<TARGET_FILE:CXDebugger> "${_cxdebugger_console_elf}" --gui $<TARGET_FILE:CXDebuggerGUI>
                            --artifacts "${CMAKE_CURRENT_BINARY_DIR}/test-artifacts/software-encodings-gui")
                    set_tests_properties(cxdebugger_software_encodings_gui_smoke PROPERTIES TIMEOUT 120 LABELS "breakpoints;smoke;gui")
                    add_test(NAME cxdebugger_console_gui_trace_parity
                        COMMAND "${CXDEBUGGER_XVFB_RUN}" -a -s "${_cx_gui_screen}" "${Python3_EXECUTABLE}"
                            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_console_gui_trace_parity.py"
                            $<TARGET_FILE:CXDebugger> $<TARGET_FILE:CXDebuggerGUI> "${_cxdebugger_console_elf}"
                            --artifacts "${CMAKE_CURRENT_BINARY_DIR}/test-artifacts/console-gui-parity")
                    set_tests_properties(cxdebugger_console_gui_trace_parity PROPERTIES TIMEOUT 90)
                    # Keep scripted launches out of the user's Recent Files.
                    foreach(_gui_test cxdebugger_breakpoint_gui_smoke cxdebugger_breakpoint_access_gui_smoke
                            cxdebugger_breakpoint_policy_gui_smoke cxdebugger_software_encodings_gui_smoke cxdebugger_console_gui_trace_parity)
                        file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test-config/${_gui_test}")
                        set_property(TEST ${_gui_test} APPEND PROPERTY ENVIRONMENT "XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/test-config/${_gui_test}")
                    endforeach()
                endif()
            endif()
        endif()
        unset(_cxdebugger_console_options)
    endif()
    unset(_cxdebugger_console_fixture)
    unset(_cxdebugger_console_elf)
endif()

if(BUILD_TESTING AND NOT CMAKE_CROSSCOMPILING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        file(GLOB _linux_scripts CONFIGURE_DEPENDS "${CXDEBUGGER_XXDEBUGSCRIPT_SOURCE_DIR}/debugscripts/ELF/*.ds")
        foreach(_script IN LISTS _linux_scripts)
            get_filename_component(_name "${_script}" NAME_WE)
            if(_name MATCHES "freebsd")
                continue()
            endif()
            add_test(NAME cxdebugger_ds_${_name}
                COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_linux_ds.py"
                    $<TARGET_FILE:CXDebugger> "${CXDEBUGGER_XXDEBUGSCRIPT_SOURCE_DIR}"
                    "${CXDEBUGGER_XXDEBUG_SOURCE_DIR}/tests/fixtures/bin" "${_script}")
            set_tests_properties(cxdebugger_ds_${_name} PROPERTIES TIMEOUT 210 LABELS "linux;ds" SKIP_RETURN_CODE 77)
        endforeach()
    endif()
endif()

if(BUILD_TESTING AND TARGET CXDebuggerGUI AND NOT CMAKE_CROSSCOMPILING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_program(CXDEBUGGER_XVFB_RUN xvfb-run)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND AND CXDEBUGGER_XVFB_RUN)
        pkg_check_modules(CX_GTK QUIET IMPORTED_TARGET gtk+-3.0)
        if(TARGET PkgConfig::CX_GTK)
            add_library(CXDebuggerEventFixture MODULE tests/event_fixture.c)
            add_executable(CXDebuggerGuiControls tests/test_gui_controls.c)
            add_dependencies(CXDebuggerGuiControls CXDebuggerEventFixture)
            target_compile_definitions(CXDebuggerGuiControls PRIVATE CX_EVENT_LIBRARY="$<TARGET_FILE:CXDebuggerEventFixture>")
            target_link_libraries(CXDebuggerGuiControls PRIVATE ${CMAKE_DL_LIBS})
            target_link_libraries(CXDebuggerGuiControls PRIVATE cxdebugger_ui PkgConfig::CX_GTK)
            if(XXDEBUG_WITH_NATIVE AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
                add_library(SymbolProbe MODULE tests/symbol_library.c)
                add_executable(test_watch_elf tests/watch_demo.c)
                target_link_options(test_watch_elf PRIVATE -nostartfiles -no-pie -Wl,-e,watch_entry)
                add_dependencies(CXDebuggerGuiControls test_watch_elf)
                target_compile_definitions(CXDebuggerGuiControls PRIVATE CX_WATCH_ELF="$<TARGET_FILE:test_watch_elf>")
                add_executable(test_condition_elf tests/condition_demo.c)
                target_link_options(test_condition_elf PRIVATE -nostartfiles -no-pie -Wl,-e,condition_entry)
                add_dependencies(CXDebuggerGuiControls test_condition_elf)
                target_compile_definitions(CXDebuggerGuiControls PRIVATE CX_CONDITION_ELF="$<TARGET_FILE:test_condition_elf>")
                add_executable(test_symbols_loader tests/symbol_loader.c)
                target_compile_options(SymbolProbe PRIVATE -O0 -g -gdwarf-4)
                target_compile_options(test_symbols_loader PRIVATE -O0 -g -gdwarf-4)
                target_compile_definitions(test_symbols_loader PRIVATE CX_SYMBOL_LIBRARY="$<TARGET_FILE:SymbolProbe>")
                target_link_libraries(test_symbols_loader PRIVATE ${CMAKE_DL_LIBS})
                add_dependencies(test_symbols_loader SymbolProbe)
                add_dependencies(CXDebuggerGuiControls test_symbols_loader)
                target_compile_definitions(CXDebuggerGuiControls PRIVATE CX_SYMBOL_LOADER="$<TARGET_FILE:test_symbols_loader>")
                foreach(_demo test_symbols_elf test_symbols_pie)
                    add_executable(${_demo} tests/symbol_demo.c)
                    target_compile_options(${_demo} PRIVATE -O0 -g -gdwarf-4 -fno-omit-frame-pointer)
                    target_link_options(${_demo} PRIVATE -nostartfiles -Wl,-e,symbols_entry)
                    add_dependencies(CXDebuggerGuiControls ${_demo})
                endforeach()
                target_compile_options(test_symbols_elf PRIVATE -fno-pie)
                target_link_options(test_symbols_elf PRIVATE -no-pie)
                target_compile_options(test_symbols_pie PRIVATE -fPIE)
                target_link_options(test_symbols_pie PRIVATE -pie)
                target_compile_definitions(CXDebuggerGuiControls PRIVATE
                    CX_SYMBOL_ELF="$<TARGET_FILE:test_symbols_elf>" CX_SYMBOL_PIE="$<TARGET_FILE:test_symbols_pie>"
                    CX_SYMBOL_OBJCOPY="${CMAKE_OBJCOPY}")
                set(_native_gui_cases logwatch_write logwatch_access logwatch_read logwatch_byte logwatch_word logwatch_qword
                    logwatch_cond_write logwatch_cond_access logwatch_cond_read logwatch_cond_false logwatch_cond_cancel
                    logwatch_log_write logwatch_log_access logwatch_log_read logwatch_log_multi logwatch_log_cancel
                    logwatch_manage_write logwatch_manage_read logwatch_manage_access logwatch_manage_switch logwatch_manage_off
                    logwatch_manage_pair logwatch_manage_invalid logwatch_manage_multi logwatch_manage_cancel logwatch_manage_hits
                    logwatch_multi logwatch_unaligned logwatch_disabled logwatch_key logwatch_pair logwatch_remove_before
                    journal_idle journal_live journal_search journal_copy journal_multi journal_ctrlc
                    journal_save journal_cancel journal_clear journal_exit
                    logbp_menu_hex logbp_menu_disasm logbp_menu_address logbp_menu_message logbp_menu_key logbp_menu_shift
                    logbp_menu_multi_hex logbp_menu_multi_disasm logbp_menu_multi_copy logbp_menu_event logbp_menu_exit
                    logbp_menu_none logbp_menu_upper logbp_menu_bp_hit logbp_menu_bp_hw logbp_menu_bp_event logbp_menu_bp_key
                    logbp_menu_bp_logpoint logbp_menu_bp_disabled logbp_menu_bp_mix logbp_menu_bp_two
                    logbp_menu_manage_edit logbp_menu_manage_toggle logbp_menu_manage_disabled logbp_menu_manage_hw
                    logbp_menu_manage_mixed logbp_menu_manage_second logbp_menu_manage_filter logbp_menu_manage_key
                    logbp_menu_manage_invalid logbp_menu_manage_cancel logbp_menu_manage_move
                    logbp_menu_new_cond logbp_menu_new_cond_multi logbp_menu_new_cond_event logbp_menu_new_cond_invalid
                    logbp_menu_new_cond_duplicate logbp_menu_new_cond_hw logbp_menu_new_cond_once logbp_menu_new_cond_cancel logbp_menu_new_cond_false
                    logbp_menu_new_log logbp_menu_new_log_filter logbp_menu_new_log_false logbp_menu_new_log_multi logbp_menu_new_log_event
                    logbp_menu_new_log_invalid logbp_menu_new_log_cancel logbp_all logbp_filter logbp_hw logbp_watch logbp_once logbp_count logbp_cancel logbp_clear
                    logbp_reopen logbp_open logbp_close logbp_empty logbp_badreg logbp_format logbp_read logbp_div logbp_unicode logbp_literal
                    cond_register cond_memory cond_both cond_alias cond_false cond_short cond_once cond_count
                    cond_hardware cond_watch cond_clear cond_cancel cond_badreg cond_syntax cond_overflow cond_unreadable
                    cond_divzero cond_flags cond_pointer cond_persist cond_depth cond_move
                    bplist_edit_hex bplist_edit_disasm bplist_edit_copy bplist_edit_name bplist_edit_cancel
                    bplist_edit_move bplist_edit_count bplist_edit_once bplist_edit_disabled bplist_edit_badaddr
                    bplist_edit_badcount bplist_edit_rollback bplist_edit_hardware bplist_edit_watch bplist_edit_opcode bplist_edit_hits
                    bplist_idle bplist_key bplist_view bplist_delete bplist_disable bplist_enable bplist_hits
                    bplist_repeat bplist_persist bplist_sort bplist_hardware bplist_watch bplist_once bplist_close bplist_end bplist_skip
                    modules_symbp_hit modules_symbp_once modules_symbp_change modules_symbp_keyboard
                    modules_symbp_name modules_symbp_address modules_symbp_data modules_symbp_library modules_symbp_sync
                    modules_symbols_open modules_symbols_hex modules_symbols_disasm modules_symbols_menu_hex
                    modules_symbols_menu_disasm modules_symbols_filter modules_symbols_address modules_symbols_type
                    modules_symbols_unload modules_symbols_next modules_symbols_main modules_symbols_close modules_symbols_reload
                    modules_popup_hex modules_popup_disasm modules_popup_address modules_popup_path
                    modules_popup_keyboard modules_popup_unload modules_popup_reload modules_popup_step modules_popup_manual
                    modules_popup_main modules_popup_target modules_popup_empty modules_idle modules_key modules_list modules_sort modules_filter modules_copy
                    modules_disabled modules_reload modules_unload modules_end modules_reopen modules_status
                    solib_load solib_unload solib_reload solib_disabled solib_elf solib_dwarf solib_manual solib_step solib_events
                    symopt_defaults symopt_auto symopt_elf symopt_dwarf symopt_none symopt_no_lines symopt_offsets
                    symopt_pie symopt_step symopt_reset symopt_apply symopt_cancel symopt_invalid symopt_browse symopt_manual
                    symopt_live symopt_external symopt_mismatch symopt_disable symopt_restore
                    tropt_defaults tropt_nofile tropt_count tropt_live tropt_csv tropt_index tropt_json tropt_custom
                    tropt_apply tropt_cancel tropt_reset tropt_reset_all tropt_browse tropt_select tropt_path tropt_badformat tropt_existing
                    tropt_restore tropt_malformed tropt_rollback tropt_override
                    bpopt_default bpopt_cc bpopt_f1 bpopt_cd03 bpopt_0f0b bpopt_f4 bpopt_hardware bpopt_write bpopt_rw
                    bpopt_once bpopt_count bpopt_disasm bpopt_live bpopt_restore bpopt_apply bpopt_reset bpopt_cancel bpopt_backend bpopt_invalid bpopt_live_hw bpopt_switch bpopt_malformed
                    events_defaults events_create events_exit events_threads events_load events_unload events_modules
                    events_exec events_exec_only events_fork events_fork_off events_apply events_cancel events_reset events_reset_all events_restore
                    signals_all signals_filter signals_stop signals_pass signals_ignore signals_load signals_invalid
                    signals_apply signals_cancel signals_live signals_reset signals_reset_all signals_rt signals_trap signals_fault
                    debugger_defaults debugger_apply debugger_cancel debugger_reset debugger_backend debugger_directory
                    debugger_bad_directory debugger_bad_args debugger_flags debugger_restore debugger_none debugger_loader debugger_hardware
                    debugger_active debugger_rollback debugger_cli debugger_cli_override debugger_script debugger_inherit
                    keys_all keys_hex keys_menu keys_shortcut keys_reject keys_step keys_clear keys_apply keys_cancel keys_reset keys_conflict keys_load keys_invalid keys_pane keys_layout keys_rollback keys_filter keys_new keys_copy
                    general_restore general_apply_language general_malformed general_language general_dark general_light general_reset general_apply general_cancel general_mixed
                    options_ok options_apply options_cancel options_invalid options_rollback options_defaults
                    fonts_apply fonts_cancel fonts_restore fonts_picker fonts_reset fonts_default fonts_invalid fonts_save_error fonts_step fonts_colors
                    colors_groups colors_rule colors_apply colors_cancel colors_invalid colors_reset colors_off
                    colors_restore colors_picker colors_remove colors_all recent_empty recent_open recent_cancel recent_clear recent_missing recent_order recent_failed
                    start_defaults start_folder start_bad_directory start_none start_script start_dynamic_entry start_loader start_att start_intel start_amd start_generic start_skylake start_zen4 start_hardware start_flags
                    step_elf_string step_elf_argv step_elf_comment step_elf_loop step_elf_hex step_elf_stack step_elf_registers step_elf_watch step_elf_rebase attach_child attach_dialog_child launch follow_stack_hex follow_stack_disasm follow_register_hex follow_register_disasm follow_invalid follow_invalid_disasm)
                foreach(_pane hex stack registers)
                    foreach(_mode groups rule cancel reset off apply remove invalid restore all)
                        list(APPEND _native_gui_cases colors_${_pane}_${_mode})
                    endforeach()
                endforeach()
            endif()
            foreach(_case startup emulator pid attach open open_menu project cancel ${_native_gui_cases}
                          disasm registers hex stack layout splitters resize tables disasm_hex hex_layout
                          disasm_to_hex hex_to_disasm hex_follow_selection hex_follow_empty cross_follow
                          nav_code nav_hex nav_stack nav_history nav_invalid nav_cancel nav_register nav_copy nav_slot nav_breakpoint nav_address nav_stack_back
                          disasm_copy disasm_keys register_wide register_copy stack_copy hex_base hex_modes hex_widths hex_encodings hex_readonly hex_copy hex_keys hex_headers hex_dump hex_dump_key
                          step run pass pause end breakpoint address repeat access opcode
                          trace_cancel trace_count trace_file trace_browse trace_path trace_template
                          debug_menu attach_key open_key run_key step_key break_key pause_key trace_key)
                add_test(NAME cxdebugger_gui_${_case}
                    COMMAND "${CXDEBUGGER_XVFB_RUN}" -a -s "-screen 0 1920x1600x24"
                        $<TARGET_FILE:CXDebuggerGuiControls> "${_case}"
                        "${CXDEBUGGER_XXDEBUG_SOURCE_DIR}/tests/fixtures/bin")
                set_tests_properties(cxdebugger_gui_${_case} PROPERTIES TIMEOUT 25 LABELS "gui;smoke;controls"
                    ENVIRONMENT "GDK_BACKEND=x11;GSETTINGS_BACKEND=memory;LC_ALL=C;G_DEBUG=fatal-criticals")
            endforeach()
        endif()
    endif()
endif()
