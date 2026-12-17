# General platform-agnostic tests (or without hard platform dependencies)
add_subdirectory(general)

# Platform specific tests
if(WIN32)
    add_subdirectory(windows)
elseif(APPLE)
    add_subdirectory(macos)
elseif(TARGET PkgConfig::DD_SYSTEMD)
    add_subdirectory(linux)
elseif(NOT UNIX)
    message(FATAL_ERROR "Unsupported platform")
endif()
