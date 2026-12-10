add_library(updatercommon
  UI.h
  UpdaterCommon.cpp
  UpdaterCommon.h
  UpdatePqKey.h
)

target_link_libraries(updatercommon PRIVATE
  uicommon
  MbedTLS::mbedtls
  ZLIB::ZLIB
  ed25519
  mldsa
  cpp-optparse
)

if(MSVC)
  # Add precompiled header
  target_link_libraries(updatercommon PRIVATE use_pch)
endif()
