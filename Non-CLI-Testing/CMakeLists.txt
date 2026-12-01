
# Which printer vendors' profiles to copy next to the library. SlicerJNI.cpp's
# default presets are Bambu Lab's, so BBL is required; add more for other
# printers, e.g. -DQUORUM_SLICER_VENDORS="BBL;Creality;Prusa".
set(QUORUM_SLICER_VENDORS "BBL" CACHE STRING "OrcaSlicer profile vendors to ship with QuorumSlicer")

# Only the JNI headers (jni.h, jni_md.h) are needed, not libjvm or AWT, so a
# headless JDK is fine even when FindJNI reports AWT missing.
find_package(JNI)
if(NOT JAVA_INCLUDE_PATH OR NOT JAVA_INCLUDE_PATH2)
    message(FATAL_ERROR "JNI headers not found. Set JAVA_HOME to a JDK.")
endif()

add_library(QuorumSlicer SHARED SlicerJNI.cpp)

# libslic3r brings its own include folders, compile definitions and every
# library it needs (the same way OrcaSlicer.cpp links it). OrcaSlicer's
# top-level CMakeLists already puts src/ on the include path, so
# "libslic3r/Model.hpp" resolves.
target_include_directories(QuorumSlicer PRIVATE ${JAVA_INCLUDE_PATH} ${JAVA_INCLUDE_PATH2})
target_link_libraries(QuorumSlicer PRIVATE libslic3r cereal::cereal)

# Output straight into <build folder>/QuorumSlicer/. The generator expression
# stops Visual Studio from adding a Release/ or Debug/ subfolder.
set(QUORUM_SLICER_OUT "${CMAKE_BINARY_DIR}/QuorumSlicer")
set_target_properties(QuorumSlicer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${QUORUM_SLICER_OUT}$<0:>"
    LIBRARY_OUTPUT_DIRECTORY "${QUORUM_SLICER_OUT}$<0:>"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/lib$<0:>"
    # Export only the JNIEXPORT functions from our own code.
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)

if(WIN32)
    # Match System.mapLibraryName: QuorumSlicer.dll, not libQuorumSlicer.dll (MinGW).
    set_target_properties(QuorumSlicer PROPERTIES PREFIX "")
endif()

if(MSVC)
    # SlicerJNI.cpp is UTF-8. Do NOT set MSVC_RUNTIME_LIBRARY here: it has to
    # match the runtime libslic3r and its dependencies were built with.
    target_compile_options(QuorumSlicer PRIVATE /utf-8)
    target_link_libraries(QuorumSlicer PRIVATE ws2_32 user32 Setupapi)
endif()

if(APPLE)
    # Same system libraries OrcaSlicer's own binary links on macOS.
    target_link_libraries(QuorumSlicer PRIVATE
        "-liconv -framework IOKit" "-framework CoreFoundation" "-framework AVFoundation"
        "-framework AVKit" "-framework CoreMedia" "-framework VideoToolbox" -lc++)
    # Keep libslic3r's symbols private; export only the JNI entry points.
    target_link_options(QuorumSlicer PRIVATE "LINKER:-exported_symbol,_Java_*")
    set_target_properties(QuorumSlicer PROPERTIES BUILD_RPATH "@loader_path" INSTALL_RPATH "@loader_path")
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # dladdr (used to find this library's folder) and threads.
    target_link_libraries(QuorumSlicer PRIVATE ${CMAKE_DL_LIBS})
    if(TARGET Threads::Threads)
        target_link_libraries(QuorumSlicer PRIVATE Threads::Threads)
    endif()
    # Keep libstdc++ out of the runtime dependencies so the .so runs on more
    # distros, and keep the static libraries' symbols private to this library.
    target_link_options(QuorumSlicer PRIVATE -static-libstdc++ -static-libgcc -Wl,--exclude-libs,ALL)
    set_target_properties(QuorumSlicer PROPERTIES BUILD_RPATH "$ORIGIN" INSTALL_RPATH "$ORIGIN")
endif()

# ---- Copy what the library needs at run time next to it --------------------

# OrcaSlicer's printer profiles: resources/profiles/<vendor>.json and <vendor>/
set(QUORUM_SLICER_PROFILES_SRC "${CMAKE_SOURCE_DIR}/resources/profiles")
set(QUORUM_SLICER_PROFILES_OUT "${QUORUM_SLICER_OUT}/resources/profiles")
foreach(vendor IN LISTS QUORUM_SLICER_VENDORS)
    if(NOT EXISTS "${QUORUM_SLICER_PROFILES_SRC}/${vendor}.json")
        message(FATAL_ERROR "QuorumSlicer: no OrcaSlicer profiles for vendor '${vendor}' in ${QUORUM_SLICER_PROFILES_SRC}")
    endif()
    add_custom_command(TARGET QuorumSlicer POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${QUORUM_SLICER_PROFILES_OUT}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${QUORUM_SLICER_PROFILES_SRC}/${vendor}.json" "${QUORUM_SLICER_PROFILES_OUT}/${vendor}.json"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${QUORUM_SLICER_PROFILES_SRC}/${vendor}" "${QUORUM_SLICER_PROFILES_OUT}/${vendor}"
        VERBATIM)
endforeach()

# Windows: OrcaSlicer's dependencies are static (SLIC3R_STATIC), except the
# GMP and MPFR DLLs that CGAL uses on some setups. Copy them if the
# dependency build has them. Check the result with
#     dumpbin /dependents QuorumSlicer.dll
# and copy anything else it lists that isn't a Windows system DLL.
if(WIN32)
    set(QUORUM_SLICER_DLLS "")
    foreach(prefix IN LISTS CMAKE_PREFIX_PATH)
        file(GLOB found "${prefix}/bin/libgmp*.dll" "${prefix}/bin/libmpfr*.dll"
                        "${prefix}/lib/libgmp*.dll" "${prefix}/lib/libmpfr*.dll")
        list(APPEND QUORUM_SLICER_DLLS ${found})
    endforeach()
    foreach(dll IN LISTS QUORUM_SLICER_DLLS)
        add_custom_command(TARGET QuorumSlicer POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${dll}" "${QUORUM_SLICER_OUT}"
            VERBATIM)
    endforeach()
endif()
