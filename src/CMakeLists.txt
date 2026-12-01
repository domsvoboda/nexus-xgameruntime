# ------------------------------------------------------------
# xgameruntime-impl
# ------------------------------------------------------------

add_library(xgameruntime-impl STATIC
        main.cpp
        ${IDL_GENERATED_FILES} )

add_dependencies(xgameruntime-impl
        xgameruntime-idl )

# System
target_sources(xgameruntime-impl PRIVATE
        System/XGame.cpp
        System/XNetworking.cpp
        System/XAccessibility.cpp
        System/XAppCapture.cpp
        System/XGameActivation.cpp
        System/XGameEvent.cpp
        System/XGameInvite.cpp
        System/XGameProtocol.cpp
        System/XGameStreaming.cpp
        System/XGameUi.cpp
        System/Ui/Popups.cpp
        Runtime/WinrtActivation.cpp
        System/GameInvite/Bridge.cpp
        System/GameInvite/Events.cpp
        System/GameInvite/Network.cpp
        System/GameInvite/Ui.cpp
        System/XGameRuntimeFeature.cpp
        System/XDisplay.cpp
        System/XError.cpp
        System/XStore.cpp
        System/XPackage.cpp
        System/XGameSave.cpp
        System/XUser.cpp
        System/User/AuthSession.cpp
        System/User/PrivateAuth.cpp
        System/User/Presence.cpp
        HttpClient.cpp
        System/XThreading.cpp
        System/XSystem.cpp
        System/PersistentStorage.cpp
        Runtime/Xml.cpp
        Runtime/Configuration.cpp
        Runtime/Shutdown.cpp )

# System/Threading (based on libHttpClient)
target_sources(xgameruntime-impl PRIVATE
        System/Threading/ThreadPool.cpp
        System/Threading/WaitTimer.cpp
        System/Threading/XAsync.cpp
        System/Threading/XTaskQueue.cpp
        System/Threading/QueueHandles.cpp )

target_link_libraries( xgameruntime-impl PRIVATE
        xgameruntime-common nexus-xml2 user32 gdi32 shell32 bcrypt advapi32 crypt32 runtimeobject ole32 winhttp wininet ws2_32 iphlpapi )

target_include_directories(xgameruntime-impl
        PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${IDL_BINARY_DIR} )

target_compile_features(xgameruntime-impl
        PUBLIC
        cxx_std_23 )

set(XGAMERUNTIME_EXPORTS xgameruntime.def)
if(MINGW AND CMAKE_SIZEOF_VOID_P EQUAL 4)
    set(XGAMERUNTIME_EXPORTS xgameruntime-x86.def)
endif()

add_library(xgameruntime SHARED
        ${XGAMERUNTIME_EXPORTS}
        ${IDL_GENERATED_FILES} )

if(WIN32)
    set_target_properties(xgameruntime PROPERTIES
            PREFIX "" )
endif()

target_link_libraries( xgameruntime PUBLIC
        xgameruntime-impl )

set_target_properties(xgameruntime PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
        LINKER_LANGUAGE CXX )

target_link_options(xgameruntime PRIVATE
        -static
        -static-libgcc
        -static-libstdc++ )

include( GNUInstallDirs )
include( ${PROJECT_SOURCE_DIR}/cmake/Builtin.cmake )

# Proton supplies its architecture-specific Wine PE directory explicitly.
install( TARGETS xgameruntime
        RUNTIME DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR} )

# Python is architecture-independent; install the helper with each Wine module.
configure_file(System/nexus-text-entry.py ${CMAKE_BINARY_DIR}/bin/nexus-text-entry.py COPYONLY)
install(FILES System/nexus-text-entry.py DESTINATION ${CMAKE_INSTALL_LIBDIR})

# A dedicated PE process owns the private stdin token and host-only environment.
add_executable(nexus-text-entry-host System/TextEntryHost.cpp)
target_compile_features(nexus-text-entry-host PRIVATE cxx_std_17)
target_link_options(nexus-text-entry-host PRIVATE -static -static-libgcc -static-libstdc++)
set_target_properties(nexus-text-entry-host PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
install(TARGETS nexus-text-entry-host RUNTIME DESTINATION ${CMAKE_INSTALL_LIBDIR})

option(NEXUS_NATIVE_TEXT_ENTRY_PROBE "Build the isolated text-entry ABI/transport probe" OFF)
if(NEXUS_NATIVE_TEXT_ENTRY_PROBE)
    add_executable(nexus_text-entry-probe ../tests/TextEntry/native-probe.cpp)
    add_dependencies(nexus_text-entry-probe xgameruntime-idl)
    target_include_directories(nexus_text-entry-probe PRIVATE "${IDL_BINARY_DIR}" "${PROJECT_SOURCE_DIR}/include")
    target_compile_features(nexus_text-entry-probe PRIVATE cxx_std_17)
    target_link_libraries(nexus_text-entry-probe PRIVATE ole32 uuid)
    target_link_options(nexus_text-entry-probe PRIVATE -static -static-libgcc -static-libstdc++)
    set_target_properties(nexus_text-entry-probe PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
endif()
