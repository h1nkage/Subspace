# The updater program for Linux. It sits beside the launcher as "Subspace-Updater" and uses the
# same Qt (UICommon/AutoUpdate.cpp UpdaterPath).
find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets)

add_executable(linuxupdater Main.cpp)

target_link_libraries(linuxupdater PRIVATE
  uicommon
  updatercommon
  Qt6::Widgets
)

set_target_properties(linuxupdater PROPERTIES OUTPUT_NAME "Subspace-Updater")
