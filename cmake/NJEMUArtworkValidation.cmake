# Validate the checked-in PSP XMB icon without image tool dependencies.
set(_icon "${CMAKE_CURRENT_LIST_DIR}/../data/artwork/cps3/icon_144_80.png")
if(NOT EXISTS "${_icon}")
    message(FATAL_ERROR "Missing XMB icon: ${_icon}")
endif()
file(READ "${_icon}" _header HEX LIMIT 26)
string(SUBSTRING "${_header}" 0 16 _signature)
string(SUBSTRING "${_header}" 32 8 _width_hex)
string(SUBSTRING "${_header}" 40 8 _height_hex)
string(SUBSTRING "${_header}" 48 2 _depth_hex)
string(SUBSTRING "${_header}" 50 2 _type_hex)
math(EXPR _width "0x${_width_hex}")
math(EXPR _height "0x${_height_hex}")
# 144x80, 8-bit RGBA
if(NOT _signature STREQUAL "89504e470d0a1a0a" OR NOT _width EQUAL 144 OR NOT _height EQUAL 80
        OR NOT _depth_hex STREQUAL "08" OR NOT _type_hex STREQUAL "06")
    message(FATAL_ERROR "XMB icon must be a 144x80 8-bit RGBA PNG: ${_icon}")
endif()
