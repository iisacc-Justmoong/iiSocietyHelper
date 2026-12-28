# Native clients may import the value-only interface independently of Core.
# A workspace checkout and a relocated SDK expose the same include spelling.
if(NOT TARGET iiSocietyHelper::ContainerMemory)
    add_library(iiSocietyHelper::ContainerMemory INTERFACE IMPORTED)
    if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/../src/Files/ContainerMemory.h")
        set(_memory_include "${CMAKE_CURRENT_BINARY_DIR}/iiSocietyHelperMemory")
        file(MAKE_DIRECTORY "${_memory_include}/iiSocietyHelper")
        file(GENERATE OUTPUT "${_memory_include}/iiSocietyHelper/ContainerMemory.h"
            CONTENT "#pragma once\n#include \"${CMAKE_CURRENT_LIST_DIR}/../src/Files/ContainerMemory.h\"\n")
    else()
        get_filename_component(_memory_include "${CMAKE_CURRENT_LIST_DIR}/../../../include" ABSOLUTE)
    endif()
    set_target_properties(iiSocietyHelper::ContainerMemory PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${_memory_include}" INTERFACE_COMPILE_FEATURES cxx_std_23)
    unset(_memory_include)
endif()
