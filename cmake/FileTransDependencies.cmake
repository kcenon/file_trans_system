##################################################
# File Transfer System Dependencies
#
# This module handles finding and configuring
# all dependencies for file_trans_system.
##################################################

include(FetchContent)

function(find_file_trans_dependencies)
    ##################################################
    # Find ecosystem dependencies
    ##################################################

    # common_system (Result<T>, error handling, time utilities)
    if(BUILD_WITH_COMMON_SYSTEM)
        if(NOT COMMON_SYSTEM_INCLUDE_DIR)
            # Try to find in parent directory (unified_system structure)
            set(_common_paths
                "${CMAKE_CURRENT_SOURCE_DIR}/../common_system/include"
                "${CMAKE_SOURCE_DIR}/../common_system/include"
            )

            foreach(_path ${_common_paths})
                if(EXISTS "${_path}/kcenon/common")
                    get_filename_component(COMMON_SYSTEM_INCLUDE_DIR "${_path}" ABSOLUTE)
                    break()
                endif()
            endforeach()
        endif()

        if(COMMON_SYSTEM_INCLUDE_DIR)
            message(STATUS "Found common_system: ${COMMON_SYSTEM_INCLUDE_DIR}")
            set(COMMON_SYSTEM_INCLUDE_DIR ${COMMON_SYSTEM_INCLUDE_DIR} PARENT_SCOPE)
        else()
            message(WARNING "common_system not found - some features will be unavailable")
        endif()
    endif()

    # thread_system (typed_thread_pool for pipeline parallelism)
    if(BUILD_WITH_THREAD_SYSTEM)
        if(NOT THREAD_SYSTEM_INCLUDE_DIR)
            set(_thread_paths
                "${CMAKE_CURRENT_SOURCE_DIR}/../thread_system/include"
                "${CMAKE_SOURCE_DIR}/../thread_system/include"
            )

            foreach(_path ${_thread_paths})
                if(EXISTS "${_path}/kcenon/thread")
                    get_filename_component(THREAD_SYSTEM_INCLUDE_DIR "${_path}" ABSOLUTE)
                    break()
                endif()
            endforeach()
        endif()

        if(THREAD_SYSTEM_INCLUDE_DIR)
            message(STATUS "Found thread_system: ${THREAD_SYSTEM_INCLUDE_DIR}")
            set(THREAD_SYSTEM_INCLUDE_DIR ${THREAD_SYSTEM_INCLUDE_DIR} PARENT_SCOPE)

            # Find thread_system library
            set(_thread_lib_paths
                "${CMAKE_CURRENT_SOURCE_DIR}/../thread_system/build/lib"
                "${CMAKE_CURRENT_SOURCE_DIR}/../thread_system/build"
                "${CMAKE_SOURCE_DIR}/../thread_system/build/lib"
                "${CMAKE_SOURCE_DIR}/../thread_system/build"
            )

            find_library(THREAD_SYSTEM_LIBRARY
                NAMES ThreadSystem thread_system
                PATHS ${_thread_lib_paths}
                NO_DEFAULT_PATH
            )

            if(THREAD_SYSTEM_LIBRARY)
                message(STATUS "Found thread_system library: ${THREAD_SYSTEM_LIBRARY}")
                set(THREAD_SYSTEM_LIBRARY ${THREAD_SYSTEM_LIBRARY} PARENT_SCOPE)
            else()
                message(WARNING "thread_system library not found - linking may fail")
            endif()
        else()
            message(WARNING "thread_system not found - some features will be unavailable")
        endif()
    endif()

    # network_system (TCP/TLS transport layer) - MANDATORY DEPENDENCY
    # Prefer installed CMake package (network_system v1.0.0 kcenon::network_all)
    find_package(network_system CONFIG QUIET)
    if(TARGET kcenon::network_all)
        message(STATUS "Found network_system via CMake package (kcenon::network_all)")
        set(NETWORK_SYSTEM_TARGET kcenon::network_all PARENT_SCOPE)
        set(NETWORK_SYSTEM_FOUND TRUE PARENT_SCOPE)
    else()
    if(NOT NETWORK_SYSTEM_INCLUDE_DIR)
        set(_network_paths
            "${CMAKE_CURRENT_SOURCE_DIR}/../network_system/include"
            "${CMAKE_SOURCE_DIR}/../network_system/include"
        )

        foreach(_path ${_network_paths})
            if(EXISTS "${_path}/kcenon/network")
                get_filename_component(NETWORK_SYSTEM_INCLUDE_DIR "${_path}" ABSOLUTE)
                break()
            endif()
        endforeach()
    endif()

    if(NETWORK_SYSTEM_INCLUDE_DIR)
        message(STATUS "Found network_system: ${NETWORK_SYSTEM_INCLUDE_DIR}")
        set(NETWORK_SYSTEM_INCLUDE_DIR ${NETWORK_SYSTEM_INCLUDE_DIR} PARENT_SCOPE)

        # Find network_system library
        set(_network_lib_paths
            "${CMAKE_CURRENT_SOURCE_DIR}/../network_system/build/lib"
            "${CMAKE_CURRENT_SOURCE_DIR}/../network_system/build"
            "${CMAKE_SOURCE_DIR}/../network_system/build/lib"
            "${CMAKE_SOURCE_DIR}/../network_system/build"
        )

        find_library(NETWORK_SYSTEM_LIBRARY
            NAMES kcenon_network_all NetworkSystem network_system
            PATHS ${_network_lib_paths}
            NO_DEFAULT_PATH
        )

        if(NETWORK_SYSTEM_LIBRARY)
            message(STATUS "Found network_system library: ${NETWORK_SYSTEM_LIBRARY}")
            set(NETWORK_SYSTEM_LIBRARY ${NETWORK_SYSTEM_LIBRARY} PARENT_SCOPE)
        else()
            if(FILE_TRANS_ALLOW_MISSING_DEPS)
                message(WARNING "network_system library not found - CI mode enabled, continuing anyway")
            else()
                message(FATAL_ERROR "network_system library not found - network_system is a mandatory dependency")
            endif()
        endif()
    else()
        if(FILE_TRANS_ALLOW_MISSING_DEPS)
            message(WARNING "network_system not found - CI mode enabled, continuing anyway")
        else()
            message(FATAL_ERROR "network_system not found - network_system is a mandatory dependency for file_trans_system")
        endif()
    endif()
    endif()

    # container_system (bounded_queue for backpressure)
    if(BUILD_WITH_CONTAINER_SYSTEM)
        if(NOT CONTAINER_SYSTEM_INCLUDE_DIR)
            set(_container_paths
                "${CMAKE_CURRENT_SOURCE_DIR}/../container_system/include"
                "${CMAKE_SOURCE_DIR}/../container_system/include"
            )

            foreach(_path ${_container_paths})
                if(EXISTS "${_path}/container")
                    get_filename_component(CONTAINER_SYSTEM_INCLUDE_DIR "${_path}" ABSOLUTE)
                    break()
                endif()
            endforeach()
        endif()

        if(CONTAINER_SYSTEM_INCLUDE_DIR)
            message(STATUS "Found container_system: ${CONTAINER_SYSTEM_INCLUDE_DIR}")
            set(CONTAINER_SYSTEM_INCLUDE_DIR ${CONTAINER_SYSTEM_INCLUDE_DIR} PARENT_SCOPE)
        else()
            message(WARNING "container_system not found - some features will be unavailable")
        endif()
    endif()

    # logger_system (structured logging support)
    if(BUILD_WITH_LOGGER_SYSTEM)
        if(NOT LOGGER_SYSTEM_INCLUDE_DIR)
            set(_logger_paths
                "${CMAKE_CURRENT_SOURCE_DIR}/../logger_system/include"
                "${CMAKE_SOURCE_DIR}/../logger_system/include"
            )

            foreach(_path ${_logger_paths})
                if(EXISTS "${_path}/kcenon/logger")
                    get_filename_component(LOGGER_SYSTEM_INCLUDE_DIR "${_path}" ABSOLUTE)
                    break()
                endif()
            endforeach()
        endif()

        if(LOGGER_SYSTEM_INCLUDE_DIR)
            message(STATUS "Found logger_system: ${LOGGER_SYSTEM_INCLUDE_DIR}")
            set(LOGGER_SYSTEM_INCLUDE_DIR ${LOGGER_SYSTEM_INCLUDE_DIR} PARENT_SCOPE)

            # Find logger_system library
            set(_logger_lib_paths
                "${CMAKE_CURRENT_SOURCE_DIR}/../logger_system/build/lib"
                "${CMAKE_CURRENT_SOURCE_DIR}/../logger_system/build"
                "${CMAKE_SOURCE_DIR}/../logger_system/build/lib"
                "${CMAKE_SOURCE_DIR}/../logger_system/build"
            )

            find_library(LOGGER_SYSTEM_LIBRARY
                NAMES LoggerSystem logger_system
                PATHS ${_logger_lib_paths}
                NO_DEFAULT_PATH
            )

            if(LOGGER_SYSTEM_LIBRARY)
                message(STATUS "Found logger_system library: ${LOGGER_SYSTEM_LIBRARY}")
                set(LOGGER_SYSTEM_LIBRARY ${LOGGER_SYSTEM_LIBRARY} PARENT_SCOPE)
            else()
                message(WARNING "logger_system library not found - linking may fail")
            endif()
        else()
            message(WARNING "logger_system not found - logging features will be unavailable")
        endif()
    endif()

endfunction()
