if(NOT TARGET_TYPE STREQUAL "STATIC_LIBRARY")
    message(FATAL_ERROR "The iOS Qt adapter must be static; actual type: ${TARGET_TYPE}")
endif()
