add_library(xenia-hid-portal STATIC
  ${CMAKE_CURRENT_SOURCE_DIR}/portal.h
  ${CMAKE_CURRENT_SOURCE_DIR}/portal.cc
)

if(XENIA_BUILD_UWP)  # Game Vault: a portal without the toy (figure files)
  target_sources(xenia-hid-portal PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/infinity_base.h
    ${CMAKE_CURRENT_SOURCE_DIR}/infinity_base.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/virtual_portal.h
    ${CMAKE_CURRENT_SOURCE_DIR}/virtual_portal.cc
  )
  target_link_libraries(xenia-hid-portal PUBLIC mbedtls)
endif()

if(WIN32 AND NOT XENIA_BUILD_UWP)  # no USB portal (libusb) in the Xbox app
  target_sources(xenia-hid-portal PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/hardware_portal.h
    ${CMAKE_CURRENT_SOURCE_DIR}/hardware_portal.cc
  )
  target_link_libraries(xenia-hid-portal PUBLIC libusb)
endif()
xe_target_defaults(xenia-hid-portal)
