set(ML307R_DRIVER_IMPL "ml307r_driver"
    CACHE STRING "Driver implementation basename in drivers/ml307r/")
set(_ml307r_driver_source "${ML307R_DRIVER_IMPL}.c")

if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/${_ml307r_driver_source}")
  message(FATAL_ERROR "Driver source not found: ${_ml307r_driver_source}")
endif()

target_sources(app PRIVATE "${_ml307r_driver_source}")
